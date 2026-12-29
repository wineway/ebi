"""Check immutable record updates at a private call boundary on Linux x86-64."""

import ctypes as c
import json
import os
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_cpu_dispatch import disassemble
from llvm_entry_contracts import frames
from llvm_host import check
from record_reuse_machine import trace_tables
from record_reuse_table import table_source
from variant_local import command, function_ir


SRC = Path(__file__).resolve().parent / "record_reuse"
WORD, ROW = "ebi_4_word_", "ebi_5_lanes_"
LIVE, PROBE, WEAVE = "ebi_4_live_", "ebi_6_probes_", "ebi_5_weave_"
TRAY = "{ i16, i16, i32, i32 }"
BLOCK, LANES = "{ i64, i64, i64, i64, i64, i64 }", "{ i8, i32, i16 }"
MODES = {"O0": ("-O0",), "O2": ("-O2",), "O3": ("-O3",), "direct": ("-O3", "--no-inline")}


def baseline(root):
    """Exercise the same C++ oracle and public ABI across all optimization settings."""
    root.mkdir(parents=True, exist_ok=True)
    command(CXX, "-std=c++20", "-O2", "-c", SRC / "verify.cpp", "-o", root / "host.o")
    reference = {}
    for mode, flags in MODES.items():
        out = root / mode
        objects = []
        for module in ("word", "live", "lanes"):
            runtime = command(EBI, "build", SRC / f"{module}.ebi", *flags, "--opt-report",
                              "--emit-llvm", "--dump-runtime", "-o", out).stdout
            abi = json.loads((out / f"{module}.abi.json").read_text())
            public = [entry for entry in abi["entries"] if entry["visibility"] == "external"]
            interface = (runtime, public, abi["status"], abi["error_atoms"], abi["atoms"],
                         abi["calling_convention"])
            check(reference.setdefault(module, interface) == interface, (module, mode))
            check(not abi["resource_context"] and not abi["runtime_imports"], module)
            obj = out / f"{module}.o"
            _, exports = disassemble(OBJDUMP, obj)
            check(exports == {entry["symbol"] for entry in public}, (module, exports))
            objects.append(obj)
        executable = out / "verify"
        command(CXX, root / "host.o", *objects, "-o", executable)
        result = command(executable).stdout.strip()
        check(result.startswith("PASS "), result)
        print(out.name, result)


def slots(body, layout):
    return set(re.findall(r"(%[-\w.]+) = alloca " + re.escape(layout) + ",", body))


def calls(body, target):
    """Pointer operands in call order, independent of SSA numbering and calling convention."""
    args = re.findall(r"\bcall\b[^@\n]*@" + re.escape(target) + r"\(([^\n]*)\)", body)
    return [re.findall(r"\bptr [^,%]*?(%[-\w.]+)", arg) for arg in args]


def check_block(ir, reuse):
    # Check the actual addresses handed to both functions. Dead stores and
    # earlier reads can hide an invalid alias even if both answers are correct.
    for name in ("latest", "both"):
        body = function_ir(ir, WORD + name + "_2")
        [[old]] = calls(body, WORD + "init_1")
        value = calls(body, WORD + "set_last_2")
        local = calls(body, WORD + "set_last_2.local")
        allocated = slots(body, BLOCK)
        if reuse and name == "latest":
            check(local == [[old]] and not value and allocated == {old}, body)
        else:
            [[dest, source]] = value
            check(not local and source == old and old != dest and allocated == {old, dest}, body)
        check(body.count("call ") == 2 and "memcpy" not in body, body)
    if reuse:
        swap = function_ir(ir, WORD + "swapped_2")
        [[old]] = calls(swap, WORD + "init_1")
        [[slot]] = calls(swap, WORD + "exchange_1.local")
        check(old != slot and slots(swap, BLOCK) == {old, slot} and swap.count("call ") == 2, swap)


def check_lanes(ir):
    def entry(name):
        return function_ir(ir, ROW + name + "_2")

    # A copied scalar can outlive its source. In chained/2, two updates
    # surround a call that reads the new version from the reused address.
    for name, helper, count in (("saved", "replace_2", 1), ("chained", "replace_2", 2),
                                ("checked", "fragile_3", 1), ("kept", "replace_2", 1),
                                ("shadow", "rekey_2", 1)):
        body = entry(name)
        [[old]] = calls(body, ROW + "seed_1")
        check(calls(body, ROW + helper + ".local") == [[old]] * count, body)
        if name == "kept":
            [[dest, source]] = calls(body, ROW + helper)
            check(dest != old == source and slots(body, LANES) == {old, dest}, body)
            [pair] = calls(body, ROW + "pair_2")
            check(pair[1:] == [old, dest], body)
        else:
            check(not calls(body, ROW + helper) and slots(body, LANES) == {old}, body)
        if name in ("saved", "chained"):
            [read] = calls(body, ROW + "read_1")
            check(read[1:] == [old], body)

    # A local function named element/2 reads a different field from the intrinsic.
    rekey = function_ir(ir, ROW + "rekey_2.local")
    check(len(calls(rekey, ROW + "element_2")) == 1 and "store i32 " in rekey, rekey)

    for name in ("alias_old", "branch", "joined", "reversed", "pending", "captured", "caught",
                 "cleanup", "delivered", "from_host", "repeated", "rescued"):
        body = entry(name)
        repeated = name == "repeated"
        helper = {"rescued": "fragile_3", "repeated": "combine_3"}.get(name, "replace_2")
        [[dest, *inputs]] = calls(body, ROW + helper)
        allocated = slots(body, LANES)
        check(".local(" not in body and dest in allocated and dest not in inputs, body)
        if name == "from_host":
            check(len(inputs) == 1 and inputs[0] not in allocated, body)
        else:
            [old] = calls(body, ROW + "seed_1")[0]
            check(old in allocated and inputs == [old] * (2 if repeated else 1), body)


def accesses(ir, name, expected):
    """Follow the optimized private pointer to each read or write in byte offsets."""
    body = function_ir(ir, name + ".local")
    signature = body.splitlines()[0]
    check(signature.startswith("define internal ") and signature.count("ptr ") == 1, body)
    slot = re.search(r"\(ptr [^%]*(%[-\w.]+)", signature)[1]
    offsets = {slot: 0}
    found = []
    for line in body.splitlines():
        if field := re.search(r"(%[-\w.]+) = getelementptr .*i8, ptr (%[-\w.]+), i64 (\d+)", line):
            offsets[field[1]] = offsets[field[2]] + int(field[3])
        if op := re.search(r"(load|store) i(\d+)[^,]*, ptr (%[-\w.]+)", line):
            found.append((op[1], int(op[2]), offsets[op[3]]))
    check(sorted(found) == sorted(expected), (body, found))
    check(len(found) == body.count("load ") + body.count("store ") and "call " not in body, body)
    check(body.rfind("load ") < body.index("store "), body)


def table_path(body, prefix, source, expected_local):
    """Trace each logical version from its immediately preceding producer."""
    [[seed, *inputs]] = calls(body, prefix + source)
    check(not inputs or inputs[0] not in slots(body, BLOCK), body)
    versions = [seed]
    modes = []
    for line in body.splitlines():
        if "@" + prefix + "put_3" not in line:
            continue
        local = ".local(" in line
        [args] = calls(line, prefix + "put_3" + (".local" if local else ""))
        dest = args[0]
        check(args == ([versions[-1]] if local else [dest, versions[-1]]), line)
        check(local or dest not in versions, line)
        versions.append(dest)
        modes.append(local)
    check(tuple(modes) == expected_local and slots(body, BLOCK) == set(versions), body)
    return versions[1:]


def check_live(ir, reuse, raw=True):
    for name in ("latest", "saved", "both", "alias_old"):
        body = function_ir(ir, LIVE + name + "_2")
        keep = name in ("both", "alias_old")
        versions = table_path(body, LIVE, "empty_0", (reuse, reuse and not keep))
        reads = calls(body, LIVE + "value_1")
        expected = versions[-1:] if name == "latest" else versions
        check(len(reads) == len(expected), body)
        if raw:
            check([r[1] for r in reads] == expected, body)
        check((body.index("@" + LIVE + "value_1") < body.rindex("@" + LIVE + "put_3"))
              == (name == "saved"), body)


def check_writer(ir, update, helper, layout, expected):
    """Match the actual selected boolean and both destinations of each branch."""
    parent = function_ir(ir, update)
    match = re.search(r"(%[\w.]+) = notail call i32 @(" + re.escape(helper)
                      + r"\.local\.\d+)\(ptr (%[\w.]+), .*i1 (%[\w.]+)\)\n  ret i32 \1\n", parent)
    check(match, parent)
    _, name, slot, choice = match.groups()
    check("(ptr " + slot + "," in parent.splitlines()[0]
          and parent.count("br i1 " + choice + ",") == 1, parent)
    writer = function_ir(ir, name)
    signature = writer.splitlines()[0]
    check(signature.startswith("define internal i32 ") and "call " not in writer, writer)
    slot, flag = re.search(r"\(ptr (%[\w.]+), .*i1 (%[\w.]+)\)", signature).groups()
    fields = dict(re.findall(r"(%[\w.]+) = getelementptr .*" + re.escape(layout)
                             + r", ptr " + slot + r", i32 0, i32 (\d+)", writer))
    branches = re.findall(r"br i1 " + flag + r", label %([\w.]+), label %([\w.]+)", writer)

    def stores(label):
        block = writer.split("\n" + label + ":", 1)[1].split("\n\n", 1)[0]
        check("ret i32 0" in block and "br " not in block and "load " not in block, block)
        targets = re.findall(r"store i\d+ [^,]+, ptr (%[\w.]+)", block)
        return sorted(int(fields[target]) for target in targets)

    found = [(stores(yes), stores(no)) for yes, no in branches]
    check(sorted(found) == sorted(expected), (name, found))
    check(writer.count("store ") == sum(len(a) + len(b) for a, b in found), writer)


def no_table_copy(ir, root, layout):
    # Reject a full record temporary or bulk transfer in any reachable helper.
    seen, todo = set(), [root]
    while todo:
        fn = todo.pop()
        if fn not in seen:
            seen.add(fn)
            body = function_ir(ir, fn)
            check(not slots(body, layout) and "llvm.mem" not in body, body)
            todo.extend(re.findall(r"\bcall [^@\n]*@(ebi_[\w.]+)\(", body))


def table_ir(directory):
    for prefix, module in ((LIVE, "live"), (PROBE, "probes"), (WEAVE, "weave")):
        ir = (directory / (module + ".before.ll")).read_text()
        after = (directory / (module + ".ll")).read_text()
        woven = module == "weave"
        update = prefix + ("update_3.local" if woven else "put_3.local")
        layout = TRAY if woven else BLOCK
        helper = prefix + ("write_3" if woven else "replace_group_3")
        expected = ([([1, 2], [2]), ([0, 3], [3])] if woven
                    else [([2], [0, 1, 2]), ([5], [3, 4, 5])])
        check_writer(ir, update, helper, layout, expected)
        for text in (ir, after):
            no_table_copy(text, update, layout)
        if prefix == LIVE:
            check_live(after, True, False)
        elif prefix == PROBE:
            borrowed = function_ir(ir, PROBE + "borrowed_3")
            check(".local(" not in borrowed and len(calls(borrowed, PROBE + "put_3")) == 1,
                  borrowed)
            # The nested tuple returned by snapshot lacks fixed-storage
            # evidence. In recover, a failed second call returns its old input.
            for entry, expected in (("step_3", (True,)), ("ordered_4", (True,)),
                                    ("chain_5", (True, True)), ("retain_3", (False,)),
                                    ("recover_5", (True, False)), ("snapshot_5", (False, False))):
                table_path(function_ir(ir, PROBE + entry), PROBE, "init_1", expected)
        else:
            body = function_ir(ir, WEAVE + "woven_2")
            [[seed]] = calls(body, WEAVE + "seed_1")
            check(calls(body, update) == [[seed]] and slots(body, TRAY) == {seed}, body)
            for name, target in (("selector", "redirect"), ("index", "project"),
                                 ("version", "revise"), ("late", "checked")):
                body = function_ir(ir, WEAVE + name + "_2")
                [[seed]] = calls(body, WEAVE + "seed_1")
                [[dest, base]] = calls(body, WEAVE + target + "_3")
                check(".local(" not in body and dest != base == seed
                      and slots(body, TRAY) == {dest, seed}, body)


def inspect_ir(root):
    for module in ("word", "lanes", "live"):
        ir = (root / f"O0/{module}.before.ll").read_text()
        report = json.loads((root / f"O0/{module}.opt.json").read_text())
        check(".local(" not in ir and "record_reuse" not in report, module)
    check_block((root / "O0/word.before.ll").read_text(), False)
    check_live((root / "O0/live.before.ll").read_text(), False)

    # The private call must be selected before LLVM can inline it. The final
    # object may omit any private body that has no remaining calls.
    for mode in ("O2", "O3", "direct"):
        out = root / mode
        check_block((out / "word.before.ll").read_text(), True)
        check_lanes((out / "lanes.before.ll").read_text())
        check_live((out / "live.before.ll").read_text(), True)
        for module, prefix, entries in (
                ("word", WORD, ("latest", "swapped")),
                ("live", LIVE, ("latest", "saved", "both", "alias_old")),
                ("lanes", ROW, ("saved", "chained", "checked", "kept", "shadow"))):
            report = json.loads((out / f"{module}.opt.json").read_text())
            names = sorted(row["symbol"] for row in report["record_reuse"])
            check(names == sorted(prefix + key + "_2" for key in entries), (mode, module, names))

    direct = root / "direct"
    before, after = [(direct / path).read_text() for path in ("word.before.ll", "word.ll")]
    check_block(after, True)
    for helper in ("exchange_1", "set_last_2"):
        # Only the optimizer may infer properties of the new pointer.
        signature = function_ir(before, WORD + helper + ".local").splitlines()[0]
        check(not re.search(r"readonly|writeonly|noalias|initializes", signature), signature)
    accesses(after, WORD + "set_last_2", [("store", 64, 40)])
    accesses(after, WORD + "exchange_1",
             [(op, 64, offset) for op in ("load", "store") for offset in (0, 40)])

    raw = (direct / "lanes.before.ll").read_text()
    update = function_ir(raw, ROW + "fragile_3.local")
    # Both possible exceptions precede publication. Once the first write
    # occurs the only possible continuation in this helper is a success.
    prefix, commit = update.split("  store ", 1)
    divisor_check, late_check = prefix.split("udiv ")
    check("ret i32 1" in divisor_check and "ret i32 2" in late_check, update)
    check("ret i32 0" in commit and not re.search(r"\b(br|call|switch)\b", commit), update)
    lanes = (direct / "lanes.ll").read_text()
    accesses(lanes, ROW + "replace_2", [("store", 32, 4)])
    accesses(lanes, ROW + "fragile_3", [("store", 32, 4), ("store", 16, 8)])


def stack_arguments(code):
    """Track RSP-relative addresses up to the two direct x86 calls."""
    regs = {"rsp": 0}
    arguments = []
    for _, op, args in code:
        dest, _, src = args.partition(", ")
        if op == "call":
            arguments.append((re.search(r"<([^>]+)>", args)[1], regs["rdi"], regs.get("rsi")))
            regs = {r: value for r, value in regs.items()
                    if r in ("rsp", "rbp", "rbx", "r12", "r13", "r14", "r15")}
        elif op == "push":
            regs["rsp"] -= 8
        elif op == "sub" and dest == "rsp":
            regs["rsp"] -= int(src, 0)
        elif op == "mov" and src in regs:
            regs[dest] = regs[src]
        elif op == "lea" and (disp := re.fullmatch(r"\[rsp(?: \+ (0x[0-9a-f]+|\d+))?\]", src)):
            regs[dest] = regs["rsp"] + int(disp[1] or "0", 0)
        elif op not in ("cmp", "test"):
            regs.pop(dest, None)
    return arguments


def machine_accesses(body):
    """The private helper receives the working address in the first SysV argument."""
    accesses = []
    for _, op, args in body:
        check(op not in ("call", "push", "pop"), body)
        if "[" not in args:
            continue
        destination, source = args.split(", ")
        store = "[" in destination
        operand = destination if store else source
        match = re.fullmatch(r"qword ptr \[rdi(?: \+ (0x[0-9a-f]+|\d+))?\]", operand)
        check(op == "mov" and match, body)
        accesses.append(("store" if store else "load", int(match[1] or "0", 0)))
    return accesses


def check_machine(obj):
    code, _ = disassemble(OBJDUMP, obj)
    sizes = frames(OBJDUMP, obj)
    table = command(OBJDUMP, "-t", obj).stdout
    bounds = {}
    for name in ("latest", "both"):
        caller = WORD + name + "_2"
        pc = re.search(rf"^([0-9a-f]+)\s+g\s+F\s+\.text\s+\w+\s+{caller}$", table, re.M)
        frame = bounds[name] = sizes[int(pc[1], 16)]
        (init, old, _), (update, out, source) = stack_arguments(code[caller])
        check(init == WORD + "init_1" and -frame <= old <= -48 and -frame <= out <= -48,
              (code[caller], frame))
        if name == "latest":
            check(update == WORD + "set_last_2.local" and old == out, code[caller])
        else:
            check(update == WORD + "set_last_2" and old == source and abs(old - out) >= 48,
                  code[caller])
    check(bounds["latest"] < bounds["both"], bounds)
    report = json.loads(obj.with_suffix(".opt.json").read_text())["record_reuse"]
    reported = {item["symbol"]: item["frame_bytes"] for item in report}
    check(reported[WORD + "latest_2"] == bounds["latest"], (reported, bounds))
    update = machine_accesses(code[WORD + "set_last_2.local"])
    check(update == [("store", 40)], update)
    swap = machine_accesses(code[WORD + "exchange_1.local"])
    check(sorted(swap[:2]) == [("load", 0), ("load", 40)]
          and sorted(swap[2:]) == [("store", 0), ("store", 40)], swap)
    print("word ELF frame sizes in bytes", bounds)


def long_chain(root):
    # X aliases the 20th result, but only both/2 needs it after the next update.
    # Alternating values leave X.f = A and Y.f = B for the same host oracle.
    source = root / "chain" / "word.ebi"
    source.parent.mkdir()
    step = "    T := set_last(T,B),\n    T := set_last(T,A),\n"
    half = step * 10
    chain = "    T = init(A),\n" + half + "    X = T,\n" + half + "    Y = set_last(T,B),"
    template = (SRC / "word.ebi").read_text()
    start = "    X = init(A),\n    Y = set_last(X,B),"
    check(template.count(start) == 2, "expected the common prefix of latest/2 and both/2")
    source.write_text(template.replace(start, chain))
    out = source.parent / "out"
    command(EBI, "build", source, *MODES["direct"], "--emit-llvm", "-o", out)
    helper = WORD + "set_last_2"
    for suffix in ("before.ll", "ll"):
        ir = (out / f"word.{suffix}").read_text()
        latest = function_ir(ir, WORD + "latest_2")
        [[seed]] = calls(latest, WORD + "init_1")
        check(slots(latest, BLOCK) == {seed} and not calls(latest, helper)
              and calls(latest, helper + ".local") == [[seed]] * 41, (suffix, "latest"))
        both = function_ir(ir, WORD + "both_2")
        [[old]] = calls(both, WORD + "init_1")
        [[new, base]] = calls(both, helper)
        first, second = both.split("@" + helper + "(")
        check(old == base != new and slots(both, BLOCK) == {old, new}
              and calls(first, helper + ".local") == [[old]] * 20
              and calls(second, helper + ".local") == [[new]] * 20, (suffix, "both"))

    command(CXX, root / "host.o", out / "word.o", root / "direct/live.o", root / "direct/lanes.o",
            "-o", out / "verify")
    check(command(out / "verify").stdout.startswith("PASS "), "long chain")


def suspension(root):
    # Yielding before init is legal. Even though the subsequent update has
    # the same uses as latest/2, the continuation requires a runtime context.
    source = root / "suspending" / "word.ebi"
    source.parent.mkdir()
    text = (SRC / "word.ebi").read_text().replace("-check({latest/2, [pure]}).", "")
    wait = "    erlang:yield(),\n"
    out = root / "yield"
    args = (EBI, "build", source, *MODES["direct"], "--emit-llvm", "--opt-report", "-o", out)
    source.write_text(text.replace("    X = init(A),", wait + "    X = init(A),", 1))
    runtime = os.environ.get("EBI_TEST_RUNTIME", "1") == "1"
    unsupported = "native resources require EBI_ENABLE_RUNTIME=ON"
    if runtime:
        command(*args)
        abi = json.loads((out / "word.abi.json").read_text())
        check(abi["resource_context"] and "ebi_rt_v1_yield_frame" in abi["runtime_imports"], abi)
        ir = (out / "word.before.ll").read_text()
        check(".local(" not in ir and "record_reuse" not in json.loads(
            (out / "word.opt.json").read_text()), ir)
        [resume] = re.findall(r"^define .*@(ebi_4_word_latest_2\.yield\.\d+)\(", ir, re.M)
        body = function_ir(ir, resume)
        [[old, context]] = calls(body, WORD + "init_1")
        [[dest, other, base]] = calls(body, WORD + "set_last_2")
        check(old == base != dest and context == other and slots(body, BLOCK) == {old, dest}, body)
    else:
        command(*args, rejection=unsupported)

    # Moving the yield between init and the update retains a borrowed address.
    source.write_text(text.replace("    Y = set_last(X,B),", wait + "    Y = set_last(X,B),", 1))
    command(*args, rejection="cannot retain a borrowed raw address across erlang:yield/0"
            if runtime else unsupported)


def boundary(root):
    # Cross a checked interface carrying an actual record, with no source
    # alongside the client. The provider's ordinary ABI needs distinct pointers.
    lib = root / "lib"
    lib.mkdir()
    word = lib / "word.ebi"
    word.write_text((SRC / "word.ebi").read_text() + """
-export_ebi([init/1, set_last/2, read/1]).
-spec read(#block{}) -> u16().
read(X) -> X#block.f band 255.
""")
    header = """-module(viewer).
-export([run/2]).
-spec run(u8(),u8()) -> u16().
"""
    viewer = root / "viewer.ebi"
    viewer.write_text(header + "run(A,B) -> word:read(word:set_last(word:init(A),B)).\n")
    command(EBI, "check", word, "--emit-interface", "-o", root / "package")
    out = root / "import"
    command(EBI, "build", viewer, root / "package/word.ebii", *MODES["direct"],
            "--emit-llvm", "-o", out)
    entry = "ebi_6_viewer_run_2"
    check_block((out / "word.before.ll").read_text(), False)
    body = function_ir((out / "viewer.before.ll").read_text(), entry)
    [[old]] = calls(body, WORD + "init_1")
    [[dest, source]] = calls(body, WORD + "set_last_2")
    check(old == source != dest and slots(body, BLOCK) == {old, dest}, body)
    check(calls(body, WORD + "read_1")[0][1:] == [dest], body)

    def exercise(directory, pattern):
        image = directory / "linked.so"
        objects = sorted(directory.glob(pattern))
        command(CXX, "-shared", "-nostdlib", "-Wl,--no-undefined", *objects, "-o", image)
        exports = disassemble(OBJDUMP, image)[1]
        expected = {entry, WORD + "latest_2", WORD + "both_2", WORD + "swapped_2"}
        check(exports == expected, exports)
        fn = getattr(c.CDLL(str(image)), entry)
        fn.argtypes = [c.POINTER(c.c_uint16), c.c_uint8, c.c_uint8]
        for a, b in ((0, 255), (37, 19), (255, 0)):
            result = c.c_uint16(0xdead)
            check(fn(c.byref(result), a, b) == 0 and result.value == b, (image, a, b))

    exercise(out, "*.o")
    # LTO imports scalar public entries, never a pointer to a local update body.
    viewer.write_text(header + "run(A,B) -> word:latest(A,B).\n")
    for mode in ("thin", "full"):
        out = root / mode
        command(EBI, "build", viewer, SRC / "word.ebi", *MODES["direct"], "--lto", mode, "-o", out)
        exercise(out, "*.lto.obj")


if __name__ == "__main__":
    EBI, CXX, OBJDUMP = sys.argv[1:]
    with TemporaryDirectory() as tmp:
        directory = Path(tmp)
        baseline(directory)
        inspect_ir(directory)
        check_machine(directory / "direct/word.o")
        long_chain(directory)
        suspension(directory)
        boundary(directory)

        direct = directory / "direct"
        for source in (table_source(directory), SRC / "weave.ebi"):
            command(EBI, "build", source, *MODES["direct"], "--emit-llvm", "--opt-report",
                    "-o", direct)
        table_ir(direct)
        trace_tables(CXX, OBJDUMP, direct, SRC / "trace.cpp")
