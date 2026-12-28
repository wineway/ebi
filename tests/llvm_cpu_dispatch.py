"""C10. Verify x86-64 reduction dispatch in linked code and a baseline C++ host."""

import json
import os
from dataclasses import dataclass
from pathlib import Path
import re
import subprocess
import sys

from llvm_host import check


DATA = Path(__file__).resolve().with_suffix("")
BENCH = DATA.parents[1] / "benchmarks" / "ebi"
# The entry module deliberately has no eligible reduction.
SOURCES = (BENCH / "bench_f32.ebi", BENCH / "bench_sum.ebi", DATA / "ledger.ebi")
TIERS = ("baseline", "avx2", "avx512")
KERNELS = {
    "bench_f32": {},
    "bench_sum": {"ebi_9_bench_sum_accumulate_3": 4294967297},
    "ledger": {"ebi_6_ledger_walk_3": 4294967297, "ebi_6_ledger_count_3": 257},
}
FLAGS = ("--emit-llvm", "--emit-asm", "--opt-report")
DISPATCH = ("--cpu", "dispatch")
OPTION = "E_LLVM_OPTION"


@dataclass
class Object:
    directory: Path
    abi: dict
    limit: int


def run(*args, error=None):
    proc = subprocess.run(args, text=True, capture_output=True, timeout=90,
                          env={**os.environ, "DEBUGINFOD_URLS": ""})
    check(proc.returncode == int(error is not None) and (not error or error in proc.stderr)
          and "Sanitizer" not in proc.stderr and "runtime error:" not in proc.stderr,
          (args, proc.returncode, proc.stdout[-500:], proc.stderr[-1500:]))
    return proc.stdout


def snapshot(directory):
    return {file.name: file.read_bytes() for file in directory.iterdir()}


def selector(module):
    return f"ebi_cpu_v1_{len(module)}_{module}"


def bodies(directory, module):
    ir = (directory / f"{module}.before.ll").read_text()
    return dict(re.findall(r"^define [^\n@]+@([^(]+)\([^\n]*\{\n(.*?)^\}", ir, re.M | re.S))


def routing(directory, original, module, dispatch):
    # Check that the public query observes the actual switch input. A correct
    # query next to a wrapper hardwired to the fallback must fail this test.
    ir = bodies(directory, module)
    ordinary = bodies(original, module)
    probe = re.search(r"(%\w+) = call i32 @([\w.]+)\(\)\s+ret i32 \1", ir[selector(module)])
    check(probe, module)
    for kernel in dispatch["kernels"]:
        name = kernel["symbol"]
        entry = ir[name]
        length = "%2" if name == "ebi_6_ledger_walk_3" else "%1"
        guard = re.search(r"^entry:\s+(%\w+) = icmp ult i64 (%\w+), 64\s+"
                          r"br i1 \1, label %baseline, label %dispatch", entry)
        check(guard and guard[2] == length and f"@{probe[2]}(" not in entry, (name, entry))
        short, long = entry.split("\ndispatch:", 1)
        check(f"call i32 @{kernel['baseline']}(" in short and
              f"call i32 @{name}.dispatch(" in long, (name, entry))
        wrapper = ir[name + ".dispatch"]
        choice = re.search(r"(%\w+) = call i32 @([\w.]+)\(\)\s+switch i32 \1, label %(\w+)",
                           wrapper)
        check(choice and choice[2] == probe[2] and wrapper.count(f"@{probe[2]}(") == 1,
              (name, wrapper))
        labels = {0: choice[3]}
        for i, label in re.findall(r"i32 (\d+), label %(\w+)", wrapper):
            labels[int(i)] = label
        check(set(labels) == set(range(TIERS.index(dispatch["limit"]) + 1)), labels)
        for tier, label in labels.items():
            target = kernel[TIERS[tier]]
            block = wrapper.split("\n" + label + ":", 1)[1].split("\n\n", 1)[0]
            check(f"call i32 @{target}(" in block, (name, label, target))
            # Every variant starts with the same pre-optimization body,
            # including the original checked path and all its exits.
            check(ir[target] == ordinary[name], (directory, target))


def reports(directory, module, level, limit, native, ordinary):
    abi = json.loads((directory / f"{module}.abi.json").read_text())
    opt = json.loads((directory / f"{module}.opt.json").read_text())
    check(abi["optimization"] == opt["optimization"] == level, directory)
    check(abi["cpu"] == opt["cpu"] and abi["features"] == opt["features"], directory)
    if native:
        check(abi["features"] and abi["cpu"], abi["cpu"])
    else:
        check(abi["cpu"] == "x86-64" and abi["features"] == "", abi["cpu"])
    check(abi["object_bytes"] == (directory / f"{module}.o").stat().st_size, directory)
    check(abi["loop_versions"] == opt["loop_versions"], module)
    proofs = {item["symbol"]: item["length_limit"] for item in abi["loop_versions"]
              if item["applied"] and item["fallback"] == "original checked operations"}
    check(proofs == KERNELS[module], (module, proofs))
    if ordinary:
        for field in ("entries", "status", "atoms", "loop_versions", "resource_context",
                      "calling_convention"):
            check(abi[field] == ordinary.abi[field], (directory, module, field))
    if not proofs or limit < 0:
        check("cpu_dispatch" not in abi and "cpu_dispatch" not in opt, module)
    else:
        dispatch = abi["cpu_dispatch"]
        check(dispatch == opt["cpu_dispatch"] and dispatch["limit"] == TIERS[limit], dispatch)
        check(dispatch["selector"] == selector(module), dispatch)
        check(dispatch["minimum_length"] == 64, dispatch)
        check(len(dispatch["kernels"]) == len(proofs), dispatch)
        check({kernel["symbol"] for kernel in dispatch["kernels"]} == set(proofs), dispatch)
        for kernel in dispatch["kernels"]:
            for tier, name in enumerate(TIERS):
                if tier <= limit:
                    check(kernel[name] == kernel["symbol"] + "." + name, kernel)
                else:
                    check(name not in kernel, kernel)
        routing(directory, ordinary.directory, module, dispatch)
    # Check both the mixed module and the separate floating-point module.
    if module in ("ledger", "bench_f32"):
        ir = (directory / f"{module}.ll").read_text()
        for op in ("fmul", "fadd"):
            lines = [line for line in ir.splitlines() if f" = {op} " in line]
            check(lines and all(f" = {op} float " in line for line in lines), (module, lines))
    return Object(directory, abi, limit if proofs else -1)


def disassemble(objdump, image):
    dump = run(objdump, "-dt", "--x86-asm-syntax=intel", image)
    image.with_suffix(".asm").write_text(dump)
    check("file format elf64-x86-64" in dump, image)
    # Use ELF function ranges so branch operands and alignment padding cannot
    # be mistaken for instructions in the destination function.
    symbols = re.findall(r"^([0-9a-f]+)\s+(\w+)\s+F\s+\.text\s+([0-9a-f]+)\s+(\S+)$", dump, re.M)
    pattern = r"^ *([0-9a-f]+):((?: [0-9a-f]{2})+)[ \t]+(\S+)[ \t]*(.*)$"
    instructions = {int(addr, 16): (bytes.fromhex(raw), op, args)
                    for addr, raw, op, args in re.findall(pattern, dump, re.M)}
    code, public = {}, set()
    for address, binding, size, name in symbols:
        cursor = int(address, 16)
        end = cursor + int(size, 16)
        # Different modules can each have a local detector of the same name.
        body = code.setdefault(name, [])
        if binding == "g":
            public.add(name)
        while cursor < end:
            check(cursor in instructions, (image, name, hex(cursor)))
            ins = instructions[cursor]
            body.append(ins)
            cursor += len(ins[0])
        check(int(size, 16) and cursor == end, (name, size))
    return code, public


def linked(objdump, image, modules, native, *, training=False):
    code, public = disassemble(objdump, image)
    expected = {item["symbol"] for obj in modules.values() for item in obj.abi["entries"]
                if item["visibility"] == "external"}
    variants = {}
    for module, obj in modules.items():
        if "cpu_dispatch" in obj.abi:
            expected.add(selector(module))
            for kernel in obj.abi["cpu_dispatch"]["kernels"]:
                for tier in TIERS:
                    if tier in kernel:
                        variants[kernel[tier]] = tier
    check(expected == public, (image, expected ^ public))
    actual = {name for name in code if name.rsplit(".", 1)[-1] in TIERS}
    check(actual == variants.keys(), (image, actual ^ variants.keys()))
    reached = set()
    for name, body in code.items():
        tier = variants.get(name, "baseline")
        for raw, op, args in body:
            check(op != "<unknown>" and not op.startswith(("vfm", "vfnm")), (name, op))
            if native:
                continue
            if name not in variants and op.startswith(("call", "j")):
                reached.update(re.findall(r"<([^>]+)>", args))
            if tier == "baseline":
                check(raw[0] not in (0xc4, 0xc5, 0x62) and not op.startswith("v")
                      and op not in ("popcnt", "tzcnt", "lzcnt", "pshufb", "pmovzxdq"),
                      (name, op, args))
            if tier != "avx512":
                # EVEX can also encode operations on XMM or YMM.
                check(raw[0] != 0x62 and "zmm" not in args, (name, op, args))
        # AVX-512F does not require packed 16-bit arithmetic on ZMM.
        # Atomic training counters can inhibit vectorization. Require the
        # full-width additions in the kernels built for actual evaluation.
        if not training and tier != "baseline" and "_count_3." not in name:
            width = "ymm" if tier == "avx2" else "zmm"
            check(any(op == "vpaddq" and width in args for _, op, args in body), (image, name))
    check(variants.keys() <= reached, (image, variants.keys() - reached))
    ops = {op for body in code.values() for _, op, args in body}
    check(all(op in ops or "v" + op in ops for op in ("mulss", "addss")), image)
    if "avx2" in variants.values():
        check({"cpuid", "xgetbv"} <= ops, image)


def reject(ebi, work, dest):
    old = snapshot(dest)

    def invalid(*flags, sources=SOURCES, error=OPTION, action="build"):
        run(ebi, action, *sources, "-o", dest, *flags, error=error)
        check(snapshot(dest) == old, ("changed output after rejected build", flags))

    invalid("--cpu-limit", "baseline")
    invalid("--cpu", "native", "--cpu-limit", "avx2")
    invalid("--cpu", "avx512")
    invalid(*DISPATCH, "--cpu-limit", "native")
    invalid(*DISPATCH, "--cpu-limit", error="missing value for --cpu-limit")
    invalid(*DISPATCH, "--cpu", "native", error="duplicate option --cpu")
    invalid(*DISPATCH, "--cpu-limit", "baseline", "--cpu-limit", "avx2",
            error="duplicate option --cpu-limit")
    invalid(*DISPATCH, action="check", error="--cpu requires build")
    invalid("--cpu-limit", "avx2", action="check", error="--cpu-limit requires build")
    invalid(*DISPATCH, "--link-runtime", dest / "ledger.o", error="E_LINK_UNSUPPORTED")
    invalid(*DISPATCH, "--standalone", "--link-runtime", dest / "ledger.o",
            error="E_LINK_UNSUPPORTED")
    invalid(*DISPATCH, "-O2", "-O3")
    for flag in ("-O0", "-O1", "--no-loop-versioning"):
        invalid(*DISPATCH, flag)
    if os.environ.get("EBI_TEST_RUNTIME") == "1":
        invalid(*DISPATCH, sources=(*SOURCES, DATA.parent / "llvm_inputs" / "owned.ebi"))
    invalid(*DISPATCH, sources=(SOURCES[0],))
    template = SOURCES[1].read_text()
    for text in (template.replace("I + 1", "I + 2"),
                 template.replace("u32", "u8").replace("u64", "u8")):
        source = work / "ineligible.ebi"
        source.write_text(text.replace("bench_sum", source.stem))
        invalid(*DISPATCH, sources=(source,))


def main(ebi, cxx, objdump, work):
    work.mkdir(parents=True, exist_ok=True)
    driver = work / "driver.o"
    run(cxx, "-std=c++20", "-O2", "-fno-fast-math", "-ffp-contract=off", "-march=x86-64",
        "-fno-lto", "-pthread", "-c", DATA / "driver.cpp", "-o", driver)
    ordinary = {}
    results = {}

    def exercise(name, modules, native=False):
        out = work / name
        out.mkdir(exist_ok=True)
        image = out / "kernels.so"
        # Exclude startup files so every instruction in the shared object
        # belongs to the generated batch. The same host also calls old objects.
        run(cxx, "-shared", "-nostdlib", "-Wl,--no-undefined", "-Wl,-z,now",
            *(obj.directory / f"{mod}.o" for mod, obj in modules.items()), "-o", image)
        linked(objdump, image, modules, native)
        binary = out / "host"
        run(cxx, "-pthread", driver, image, "-o", binary)
        args = [str(modules[mod].limit) for mod in ("bench_sum", "ledger")]
        answer = run(binary, *args, str(modules["ledger"].abi["atoms"]["overflow"])).strip()
        check(re.fullmatch(r"available=[012] bench_sum=(-1|[012]) ledger=(-1|[012])", answer),
              (binary, answer))
        results[name] = {k: None if v == "-1" else int(v)
                         for k, v in (pair.split("=") for pair in answer.split())}
        print(name, answer, flush=True)

    def build(name, level, *flags, limit=-1, native=False):
        path = work / name / "objects"
        path.parent.mkdir(exist_ok=True)
        run(ebi, "build", *SOURCES, *FLAGS, *flags, "-o", path)
        modules = {mod: reports(path, mod, level, limit, native, ordinary.get(mod))
                   for mod in KERNELS}
        exercise(name, modules, native)
        return modules

    default = build("default", 2)
    ordinary.update(default)
    explicit = build("explicit", 2, "--backend", "llvm", "-O2")
    check(snapshot(default["ledger"].directory) == snapshot(explicit["ledger"].directory),
          "changed default")
    build("native", 3, "--cpu", "native", "-O3", native=True)
    for level in (2, 3):
        name = f"O{level}"
        options = DISPATCH if level == 2 else ("-O3", *DISPATCH)
        automatic = build(name, level, *options, limit=2)
        caps = [build(f"{name}-{tier}", level, "--cpu-limit", tier, f"-O{level}", *DISPATCH,
                      limit=i)
                for i, tier in enumerate(TIERS)]
        original = snapshot(automatic["ledger"].directory)
        check(original == snapshot(caps[2]["ledger"].directory), name)
        for batch in caps:
            fp = batch["bench_f32"].directory / "bench_f32.o"
            check(fp.read_bytes() == original[fp.name], fp)
        if level == 2:
            fp = default["bench_f32"].directory / "bench_f32.o"
            check(fp.read_bytes() == original[fp.name], fp)
            reject(ebi, work, automatic["ledger"].directory)
            # Republish ordinary objects into a dispatch directory, then
            # restore it. Neither transition can retain stale sidecars.
            dest = automatic["ledger"].directory
            run(ebi, "build", *SOURCES, *FLAGS, "-o", dest)
            check(snapshot(dest) == snapshot(default["ledger"].directory), "baseline rollback")
            run(ebi, "build", *SOURCES, *FLAGS, *DISPATCH, "-o", dest)
            check(snapshot(dest) == original, "dispatch restore")
        # Independent modules must keep their own cache even when linked into
        # one image with a different ceiling or an ordinary baseline object.
        exercise(name + "-mixed", {**automatic, "bench_sum": caps[0]["bench_sum"]})
        exercise(name + "-legacy", {**default, "bench_sum": caps[1]["bench_sum"]})
    build("no-inline", 3, *DISPATCH, "-O3", "--no-inline", limit=2)
    (work / "results.json").write_text(json.dumps(results, indent=2) + "\n")


if __name__ == "__main__":
    compiler, host, tools, directory = sys.argv[1:]
    main(compiler, host, tools, Path(directory).absolute())
