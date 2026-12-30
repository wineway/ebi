"""Check the chosen native access, its guard and the independently replayed artifacts."""

import json
import os
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from conditional_markers import verify as verify_markers
from llvm_entry_contracts import run, snapshot
from llvm_host import check
from record_reuse_machine import decode, linked
from variant_local import function_ir


SRC = Path(__file__).with_name("conditional_memory")
READS = {"sample_2": (4, 1, 4), "reverse_2": (2, 5, 2), "first_2": (8, 0, 11)}
VALUE = r"(%[-\w.]+)"
INPUT = bytes((i * 37 + 11) & 255 for i in range(1, 129))
EMPTY = bytes([0xa5] * 40)


def structure(folder, active, direct):
    ir = (folder / "samples.ll").read_text()
    original = (folder / "samples.before.ll").read_text()
    for name, (width, left, right) in READS.items():
        symbol = "ebi_7_samples_" + name
        body = function_ir(ir, symbol)
        load = f" = load i{8 * width}, ptr "
        check(function_ir(original, symbol).count(load) == 2, symbol)
        check(body.count(load) == (1 if active else 2), body)
        if active:
            [choice] = re.findall(VALUE + r" = trunc nuw i8 %0 to i1", body)
            [offset] = re.findall(VALUE + rf" = select i1 {choice}, i64 {left * width}, "
                                  rf"i64 {right * width}\b", body)
            [address] = re.findall(VALUE + rf" = getelementptr i8, ptr %1, i64 {offset}\b", body)
            check(load + address + ", align 1" in body and f"br i1 {choice}," not in body, body)
            check(f"phi i{width * 8} " in body, body)
    late = "ebi_4_late_read_2"
    before = function_ir((folder / "late.before.ll").read_text(), late)
    after = function_ir((folder / "late.ll").read_text(), late)
    for name in ("early", "recent"):
        target = f"@ebi_4_late_{name}_1("
        check(before.count(target) == 1, before)
        if active:
            check(after.count(target) == int(direct), after)
    if active and not direct:
        check(after.count("load i32,") == 1 and "i64 4, i64 16" in after, after)
    # Different per-arm bounds and a checked division cannot be merged.
    if active:
        ratio = function_ir(ir, "ebi_7_samples_ratio_3")
        check(ratio.count("load i32,") == 2 and "udiv i32" in ratio, ratio)

    if direct and active:
        ir = (folder / "press.ll").read_text()
        [name] = re.findall(r"^define .*?@(ebi_5_press_commit_3\.local\.\d+)\(", ir, re.M)
        body = function_ir(ir, name)
        [choice] = re.findall(VALUE + r" = trunc nuw i8 %\d+ to i1", body)
        offsets = {v: (int(a), int(b)) for v, a, b in re.findall(
            VALUE + rf" = select i1 {choice}, i64 (\d+), i64 (\d+)", body)}
        # One index selects the channel. Each field retains its own width,
        # displacement and alignment, including the gap for the untouched id.
        [base] = offsets
        check(offsets[base] == (0, 8), body)
        for index, step in re.findall(VALUE + rf" = add i64 {re.escape(base)}, (\d+)", body):
            offsets[index] = tuple(pos + int(step) for pos in offsets[base])
        addresses = {p: offsets[i] for p, i in re.findall(
            VALUE + r" = getelementptr inbounds nuw i8, ptr %slot, i64 " + VALUE, body)}
        writes = [(int(width), addresses[p]) for width, p in re.findall(
            r"store i(\d+) %[-\w.]+, ptr " + VALUE + r", align 1", body)]
        check(writes == [(16, (0, 8)), (32, (4, 12)), (64, (16, 24))] and
              "br i1" not in body and body.count("store ") == 3, body)


def reads(frame, base, status, output, paths, direct):
    late = frame.name == "ebi_4_late_read_2"
    name = "sample_2" if late else frame.name.removeprefix("ebi_7_samples_")
    flag, a, n, b, m = (frame.regs[k] for k in ("rsi", "rdx", "rcx", "r8", "r9"))
    want, value, address, width = 0, None, None, 4
    if name in READS:
        width, left, right = READS[name]
        if flag > 1 or n >= (1 << 63) // width or (not a and n):
            want = 2
        elif n <= max(left, right):
            value = 0 if name == "first_2" else 1 - flag
        else:
            address = (left if flag else right) * width
    else:
        check(name in ("paired_3", "ratio_3", "finish_4"), name)
        ptr, count = (b, m) if name == "paired_3" and not flag else (a, n)
        index = 1 if flag else 4
        if count <= index:
            want = 3
        elif name != "paired_3" and flag and b == 0:
            want = 1
        else:
            address = ptr - base + index * width
        if name == "finish_4" and not m:
            want = 2  # The cleanup exception overrides the original result.
    observed = [(off, size) for _, off, size in frame.touches(base, len(INPUT), False)]
    if address is None:
        check(not observed, (name, want, observed))
    else:
        expected = [(address, width)]
        check(observed == expected or (want and not observed), (name, observed, expected))
        value = int.from_bytes(INPUT[address:address + width], "little")
        if name in ("ratio_3", "finish_4") and flag:
            value //= b
        if name in READS and not (late and direct):
            # The two outcomes execute the very same linked load.
            pcs = [pc for _, pc, _, store, at, _ in frame.events if not store and at == base + address]
            key = "late" if late else name
            check(len(pcs) == 1 and paths.setdefault(key, pcs) == pcs, (name, pcs))
    result = EMPTY if want else value.to_bytes(width, "little") + EMPTY[width:]
    check(status == want and output == result, (name, flag, n, b, m, status, output, result))
    check(frame.extent(frame.regs["rdi"], 40) == list(range(0 if want else width)), name)


def descendants(frame):
    for child in frame.children:
        yield child
        yield from descendants(child)


def writes(frame, status, output, direct, paths):
    number, key, total = (frame.regs[k] for k in ("rsi", "rcx", "r8"))
    codes = [number] if frame.name.endswith("_run_4") else [n & 3 for n in range(number, 0, -1)]
    expected = bytearray(INPUT[:32] + EMPTY[32:])
    for code in codes:
        left = code & 1
        k, t, count = (key, total, code) if code & 2 else (key ^ 65535, total ^ 255, code ^ 255)
        start = 0 if left else 8
        for pos, width, value in ((start, 2, k), (start + 4, 4, count), (start + 16, 8, t)):
            expected[pos:pos + width] = value.to_bytes(width, "little")
    # Native padding has no value. Neither the id nor any other field can
    # be skipped when publishing the complete success result.
    check(status == 0 and all(a == b for i, (a, b) in enumerate(zip(output, expected, strict=True))
                              if i not in (3, 11)), (codes, status, output, expected))
    if direct:
        commits = [f for f in descendants(frame) if "_commit_3.local." in f.name]
        for commit, code in zip(commits, codes, strict=True):
            slot = commit.regs["rdi"]
            start = 0 if code & 1 else 8
            observed = [(off, size) for _, off, size in commit.touches(slot, 32)]
            check(observed == [(start, 2), (start + 4, 4), (start + 16, 8)] and
                  not commit.touches(slot, 32, False), (commit.name, code, observed))
            pcs = [pc for _, pc, _, write, _, _ in commit.events if write]
            check(len(pcs) == 3 and paths.setdefault("press", pcs) == pcs, (code, pcs))


def execute(folder, cxx, objdump, host, direct):
    objects = [folder / name for name in ("samples.o", "press.o", "late.o")]
    image = folder / "trace"
    run(cxx, "-no-pie", host, *objects, "-o", image)
    code = linked(objdump, image, objects)
    header, *blocks = run(image).split("case ")
    check(not header and len(blocks) == 104, (header, len(blocks)))
    paths = {}
    for i, block in enumerate(blocks):
        frame, status, words = decode(code, block, words=5)
        if i == 0:
            base = frame.regs["rdx"]
        check(not frame.touches(base, len(INPUT)), "modified input")
        output = b"".join(word.to_bytes(8, "little") for word in words)
        if frame.name.startswith(("ebi_7_samples_", "ebi_4_late_")):
            reads(frame, base, status, output, paths, direct)
        else:
            writes(frame, status, output, direct, paths)
    check(set(paths) == (set(READS) | ({"press"} if direct else {"late"})), paths)


def replay(root, probe):
    modes = ("--verify-only", "--verify-batch")
    for stem, before, after in (("samples", "at(A, 4)", "at(A, 3)"),
                                ("press", "left :: u16(), left_id :: u8()",
                                 "left_id :: u8(), left :: u16()")):
        source = root / (stem + ".ebi")
        data = (SRC / source.name).read_text()
        source.write_text(data)
        folder = root / ("replay-" + stem)
        direct = ["--no-inline"] if stem == "press" else []
        run(probe, source, folder, "-O3", *direct)
        baseline = snapshot(folder)

        def verify(modes, flags, reject):
            previous = snapshot(folder)
            for mode in modes:
                run(probe, source, folder, "-O3", mode, *flags,
                    error="E_LLVM_ARTIFACT:" if reject else None)
                check(snapshot(folder) == previous, (stem, mode, "modified submission"))

        verify(modes, direct, False)
        verify(modes, [] if direct else ["--no-inline"], True)
        source.write_text(data.replace("ebi:unpredictable(", "("))
        verify(modes, direct, True)
        source.write_text(data.replace(before, after))
        verify(modes, direct, True)
        other = root / ("other-" + stem)
        run(probe, source, other, "-O3", *direct)
        source.write_text(data)
        for suffix in ("o", "ll", "before.ll", "opt.json"):
            target = folder / f"{stem}.{suffix}"
            stale = (other / target.name).read_bytes()
            if suffix == "opt.json":
                stale += b" "
            check(stale != baseline[target.name], target)
            target.write_bytes(stale)
            verify(modes if suffix == "o" else modes[1:], direct, True)
            target.write_bytes(baseline[target.name])
        verify(modes, direct, False)
        run(probe, source, folder, "-O3", *direct)
        check(snapshot(folder) == baseline, (stem, "nondeterministic rebuild"))


def modes(ebi, cxx, dis, profdata, runtime, root):
    # Link the ordinary and whole-program outputs independently. Never
    # substitute one path's IR or profile for the other path's evidence.
    caller, reader = root / "reader.o", root / "reader"
    run(cxx, "-std=c++20", "-O2", "-fno-lto", "-c", SRC / "reader.cpp", "-o", caller)
    symbol = "ebi_7_samples_sample_2"

    def built(name, *options, source=SRC / "samples.ebi"):
        folder = root / name
        args = [ebi, "build", *options, source, "-O3", "--emit-llvm", "-o", folder]
        run(*args)
        if "--lto" in args or "--profile-generate" in args or "--profile-use" in args:
            before = snapshot(folder)
            run(*args, "--verify-only")
            check(snapshot(folder) == before, name)
        return folder, function_ir((folder / "samples.ll").read_text(), symbol)

    def selected(body):
        check(body.count("load i32,") == 1 and "i64 4, i64 16" in body, body)

    def evaluate(*objects):
        run(cxx, "-fno-lto", caller, *objects, "-o", reader)
        run(reader)

    for kind in ("thin", "full"):
        inputs = SRC.parent / "llvm_lto"
        folder, body = built(kind, inputs / "shop.ebi", inputs / "rates.ebi",
                             SRC / "stereo.ebi", "--lto", kind)
        selected(body)
        prelink = run(dis, folder / "samples.lto.bc", "-o", "-")
        selected(function_ir(prelink, symbol))
        stereo = run(dis, folder / "stereo.lto.bc", "-o", "-")
        channel = function_ir(stereo, "ebi_6_stereo_read_6")
        selected(channel)
        check("xor i8 " in channel, channel)
        evaluate(folder / "samples.o")
        evaluate(*sorted(folder.glob("*.lto.obj")))

    folder, body = built("dispatch", SRC.parents[1] / "benchmarks/ebi/bench_sum.ebi",
                         "--cpu", "dispatch", "--cpu-limit", "baseline")
    selected(body)
    check("cpu_dispatch" in json.loads((folder / "bench_sum.abi.json").read_text()), folder)
    evaluate(folder / "samples.o", folder / "bench_sum.o")

    # An independent slice entry in the same module remains eligible.
    fixed = root / "samples.ebi"
    fixed.write_text((SRC / fixed.name).read_text().replace("-export([", "-export([flip/1, ")
                     .replace("\n\n%% Both", """
-no_gc([flip/1]).
-spec flip(boolean()) -> boolean().
flip(false) -> true;
flip(true) -> false.

%% Both"""))
    folder, body = built("fixed", "--no-gc-budget", "5000", source=fixed)
    selected(body)
    [entry] = json.loads((folder / "samples.abi.json").read_text())["entry_contracts"]
    limit = entry["instruction_bound"]
    previous = snapshot(folder)
    run(ebi, "build", fixed, "-O3", "--emit-llvm", "-o", folder,
        "--no-gc-budget", str(limit - 1), error="E_TARGET_CAPABILITY")
    check(snapshot(folder) == previous, "failed budget changed publication")
    evaluate(folder / "samples.o")

    if os.environ.get("EBI_TEST_RUNTIME") == "1":
        folder, body = built("stack", SRC.parents[1] / "benchmarks/native/stack/calls.ebi")
        abi = json.loads((folder / "samples.abi.json").read_text())
        check(abi["resource_context"] and body.count("load i32,") == 2, body)

    folder, body = built("training", "--profile-generate")
    check("atomicrmw" in body and body.count("load i32,") == 2, body)
    if runtime:
        raw, profile = root / "counts.profraw", root / "counts.profdata"
        run(cxx, "-fno-lto", caller, folder / "samples.o", "-Wl,-u,__llvm_profile_runtime",
            runtime, "-o", reader)
        run("env", f"LLVM_PROFILE_FILE={raw}", reader, "train")
        run(profdata, "merge", "--num-threads=1", raw, "-o", profile)
        folder, body = built("profiled", "--profile-use", profile)
        selected(body)
        before = (folder / "samples.before.ll").read_text()
        marked = [line for line in function_ir(before, symbol).splitlines()
                  if "!ebi.unpredictable" in line]
        [weights] = [re.search(r"!prof !(\d+)", line)[1] for line in marked]
        pattern = rf'^!{weights} = !\{{!"branch_weights", i32 (\d+), i32 (\d+)\}}'
        [counts] = re.findall(pattern, before, re.M)
        check(tuple(map(int, counts)) == (1754, 1), counts)
        evaluate(folder / "samples.o")


def main(ebi, cxx, objdump, probe, dis, profdata, runtime, root):
    host = root / "trace.o"
    run(cxx, "-std=c++20", "-O2", "-c", SRC / "trace.cpp", "-o", host)
    for level in range(4):
        for direct in (False, True):
            flags = [f"-O{level}"] + (["--no-inline"] if direct else [])
            folder = root / f"o{level}-{int(direct)}"
            for module in ("samples", "press", "late"):
                run(ebi, "build", SRC / f"{module}.ebi", *flags, "--emit-llvm", "-o", folder)
            structure(folder, level >= 2, direct)
            if level >= 2:
                execute(folder, cxx, objdump, host, direct)
    replay(root, probe)
    modes(ebi, cxx, dis, profdata, runtime, root)
    verify_markers(ebi, cxx, objdump, root / "language")


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        main(*sys.argv[1:], Path(tmp))
