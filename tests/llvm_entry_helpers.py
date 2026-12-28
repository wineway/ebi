"""C06. Reconstruct private call costs from ELF and exercise the public ABI."""

from collections import Counter
import ctypes as c
from graphlib import TopologicalSorter
import json
from pathlib import Path
import re
import sys

from llvm_cpu_dispatch import disassemble
from llvm_entry_contracts import BUDGET, MAX, REPORTS, frames, reject, run
from llvm_host import check


SOURCE = Path(__file__).resolve().with_suffix("") / "routes.ebi"
BILL, GATE, PACKED, AREA, REFUSE, ORDINARY, LEFT, RIGHT, CHOOSE, UNIT, SCALE, ERRORS = (
    "ebi_6_routes_" + name for name in (
        "bill_3", "gate_3", "packed_1", "area_2", "refuse_1", "ordinary_1",
        "left_2", "right_2", "choose_3", "unit_2", "scale_2", "errors_1"))
CLAIMS = {BILL: {"no_gc", "native", "no_alloc", "zero_alloc"}, GATE: {"no_gc"},
          PACKED: {"native"}, AREA: {"zero_alloc"}, REFUSE: {"no_gc"}}
EDGES = {BILL: [LEFT, RIGHT, UNIT, UNIT], GATE: [CHOOSE], CHOOSE: [LEFT, RIGHT],
         LEFT: [UNIT], RIGHT: [UNIT], PACKED: [UNIT], AREA: [SCALE], REFUSE: [ERRORS],
         UNIT: [], SCALE: [], ERRORS: []}


def machine(objdump, obj, inline, tail):
    code, public = disassemble(objdump, obj)
    check(public == CLAIMS.keys() | {ORDINARY}, public)
    sizes = frames(objdump, obj)
    symbols = re.findall(r"^([0-9a-f]+)\s+[gl]\s+F\s+\.text\s+[0-9a-f]+\s+(\S+)$",
                         run(objdump, "-t", obj), re.M)
    starts = {name: int(pc, 16) for pc, name in symbols}
    targets = {pc: name for name, pc in starts.items() if name not in public}
    expected = {name: [] for name in CLAIMS} if inline else EDGES
    check(code.keys() == expected.keys() | {ORDINARY}, code.keys())
    jumps, bodies = [], {}
    for name, callees in expected.items():
        graph, calls = {}, []
        pc = start = starts[name]
        end = start + sum(len(raw) for raw, _, _ in code[name])
        for raw, op, args in code[name]:
            edges = graph[pc] = []
            check(op not in ("<unknown>", "syscall") and not op.startswith("loop"), (name, op))
            if op == "call" or op.startswith("j"):
                direct = re.match(r"0x([0-9a-f]+)\b", args)
                check(direct, (name, op, args))
                dst = int(direct[1], 16)
                if op.startswith("j") and start <= dst < end:
                    edges.append(dst)
                else:
                    check(op in ("call", "jmp") and dst in targets, (name, op, args))
                    calls.append(targets[dst])
                    if op == "jmp":
                        jumps.append((name, targets[dst]))
            pc += len(raw)
            if op not in ("ret", "jmp"):
                edges.append(pc)
        check(all(dst in graph for row in graph.values() for dst in row), name)
        TopologicalSorter(graph).prepare()
        # Layout may reorder mutually exclusive blocks. The report must match
        # physical instruction order, including repeated calls to one helper.
        check(Counter(calls) == Counter(callees), (name, calls, callees))
        bodies[name] = {"symbol": name, "instructions": len(graph),
                        "frame_bytes": sizes[start], "calls": calls}
    if tail:
        check((REFUSE, ERRORS) in jumps, jumps)
    return bodies


def audit(objdump, dest, budget, level, no_inline):
    inline = level > 0 and not no_inline
    bodies = machine(objdump, dest / "routes.o", inline, level == 3 and no_inline)
    bounds, reachable = {}, {}
    calls = {name: body["calls"] for name, body in bodies.items()}
    for name in TopologicalSorter(calls).static_order():
        reachable[name] = {name}.union(*(reachable[c] for c in calls[name]))
        bounds[name] = bodies[name]["instructions"] + sum(bounds[c] for c in calls[name])
    abi = json.loads((dest / "routes.abi.json").read_text())
    rows = abi["entry_contracts"]
    allocation = json.loads((dest / "routes.allocation.json").read_text())
    check(rows == allocation["entry_contracts"], rows)
    check(len(rows) == len(CLAIMS) and {r["symbol"] for r in rows} == CLAIMS.keys(), rows)
    check(abi["variant_options"]["inline"] != no_inline and abi["optimization"] == level, abi)
    for row in rows:
        name = row["symbol"]
        expected = {s: bodies[s] for s in reachable[name]}
        measured = row["machine_bodies"]
        check(len(measured) == len(expected) and {b["symbol"]: b for b in measured} == expected,
              (row, expected))
        check(set(row["requirements"]) == CLAIMS[name] and row["evidence"], row)
        check(row["frame_bytes"] == bodies[name]["frame_bytes"] and
              row["instruction_bound"] == bounds[name], (row, bounds))
        check(row["instruction_budget"] == (budget if "no_gc" in CLAIMS[name] else None), row)
        check(row.get("gc_heap_words") == (0 if "zero_alloc" in CLAIMS[name] else None), row)
        check(row.get("native_allocations") == (0 if "no_alloc" in CLAIMS[name] else None), row)

    for suffix, expected in (("before.ll", EDGES), ("ll", calls)):
        ir = (dest / f"routes.{suffix}").read_text()
        attrs = dict(re.findall(r"^attributes #(\d+) = \{ (.*) \}$", ir, re.M))
        for name, callees in expected.items():
            match = re.search(rf"^define ([^\n]*)@{name}\([^\n]+#(\d+) \{{\n(.*?)^\}}", ir,
                              re.M | re.S)
            check(match and "noredzone" in attrs[match[2]].split(), (name, suffix))
            check(("internal" in match[1]) == (name not in CLAIMS), (name, match[1]))
            targets = re.findall(r"\bcall\b[^\n@]*@(ebi_\w+)\(", match[3])
            check(Counter(targets) == Counter(callees), (name, targets, callees))
    return max(bounds[name] for name in CLAIMS if "no_gc" in CLAIMS[name])


def exercise(cxx, dest, image):
    run(cxx, "-fno-lto", "-shared", "-nostdlib", "-Wl,--no-undefined", dest / "routes.o",
        "-o", image)
    lib = c.CDLL(str(image))
    u8, u16, u32, u64, real = c.c_uint8, c.c_uint16, c.c_uint32, c.c_uint64, c.c_float

    class Order(c.Structure):
        _fields_ = [("units", u16), ("capacity", u16)]

    def entry(name, result, *types):
        fn = getattr(lib, name)
        fn.argtypes, fn.restype = (c.POINTER(result), *types), u32

        def invoke(status, expected, *args):
            slot = result(97)
            actual = fn(c.byref(slot), *args)
            check(actual == status and slot.value == (97 if status else expected),
                  (name, args, actual, slot.value))
            check(fn(None, *args) == 2, (name, "null output"))
        return invoke

    bill = entry(BILL, u64, u16, u16, u16)
    for a, b, d in ((17, 53, 4), (65535, 1, 1), (1, 65535, 65535)):
        bill(0, a // d + 1 + 3 * (b // d) + a // b + b // a, a, b, d)
    for args in ((0, 2, 1), (2, 0, 1), (2, 3, 0)):
        bill(1, None, *args)
    gate = entry(GATE, u32, u8, u16, u16)
    for flag in (0, 1):
        gate(0, 10 if flag else 27, flag, 37, 4)
        gate(1, None, flag, 37, 0)
    gate(2, None, 2, 37, 0)
    packed = entry(PACKED, u16, c.POINTER(Order))
    packed(0, 7, Order(71, 10))
    packed(1, None, Order(1, 0))
    packed(2, None, None)
    area = entry(AREA, real, real, real)
    area(0, -9.375, 1.25, -7.5)
    area(6, None, float("inf"), 1)
    area(1, None, 2**100, 2**100)
    refuse = entry(REFUSE, u16, u8)
    refuse(1, None, 0)
    refuse(2, None, 1)
    entry(ORDINARY, u16, u16)(0, 0, 11)


def negatives(ebi, work):
    def invalid(name, body, supplier=None, flags=("-O3",)):
        folder = work / name
        folder.mkdir(exist_ok=True)
        dest = folder / "out"
        source = folder / "risk.ebi"
        header = "-module(risk).\n-export([f/1]).\n"
        files = [source]
        if supplier:
            other = folder / "supplier.ebi"
            other.write_text(supplier)
            files.append(other)
        # Even an optimizer that eliminates the entire call must leave the
        # eligibility decision to the original checked graph.
        source.write_text(header + body)
        run(ebi, "build", *files, *flags, "-o", dest)
        check("entry_contracts" not in json.loads((dest / "risk.abi.json").read_text()), name)
        source.write_text(header + "-no_gc([f/1]).\n" + body)
        error = reject(ebi, "build", dest, *files, *flags, BUDGET, str(MAX))
        check("no_gc" in error and "risk:f/1" in error, error)
        return error

    sig = "-spec f(u16()) -> u16().\n"
    hidden = "-spec hidden(u16()) -> u16().\nhidden(X) -> X.\n"
    direct = sig + "f(X) -> hidden(X).\n"
    invalid("public", "-export([hidden/1]).\n" + direct + hidden)
    invalid("checked", "-export_ebi([hidden/1]).\n" + direct + hidden)
    # Both targets have the same name, arity, signature and implementation.
    invalid("import", sig + "f(X) -> supplier:hidden(hidden(X)).\n" + hidden,
            "-module(supplier).\n-export([hidden/1]).\n" + hidden)
    invalid("indirect", sig + "f(X) -> F = fun hidden/1, F(X).\n" + hidden)
    invalid("recursive", direct + """-spec hidden(u16()) -> u16().
hidden(0) -> 0;
hidden(X) -> onward(X - 1).
-spec onward(u16()) -> u16().
onward(X) -> hidden(X).
""")
    invalid("wide", """-spec f(u16()) -> boolean().
f(X) -> helper(X).
-spec helper(u16()) -> boolean().
helper(X) -> hidden(X) > 0.
-spec hidden(u16()) -> integer().
hidden(X) -> X.
""")
    invalid("record", """-record(pair, {x :: u16()}).
-layout(pair, native).
-spec f(borrow(#pair{})) -> u16().
f(Pair) -> hidden(Pair).
-spec hidden(borrow(#pair{})) -> u16().
hidden(#pair{x = X}) -> X.
""")
    invalid("tuple", sig + """f(X) -> element(1, hidden(X)).
-spec hidden(u16()) -> {u16(), u16()}.
hidden(X) -> {X, X}.
""")
    # Linear object size, but one invocation reaches the last helper 2^64 times.
    graph = sig + "f(X) -> p0(X).\n"
    for i in range(64):
        graph += f"-spec p{i}(u16()) -> u16().\np{i}(X) -> p{i+1}(p{i+1}(X)).\n"
    graph += "-spec p64(u16()) -> u16().\np64(X) -> X.\n"
    error = invalid("overflow", graph, flags=("-O0", "--no-inline"))
    check("instruction bound exceeds u64" in error, error)


def division(ebi, cxx, objdump, work):
    # A private scalar helper may itself need an implicit machine import.
    source = work / "ratio.ebi"
    header = "-module(ratio).\n-export([f/2]).\n"
    body = """-spec f(u64(), u64()) -> u64().
f(X, Y) -> hidden(X, Y).
-spec hidden(u64(), u64()) -> u64().
hidden(X, Y) -> X div Y.
"""
    for level in ("-O0", "-O3"):
        dest = work / f"division{level}"
        args = (source, level, "--no-inline")
        source.write_text(header + body)
        run(ebi, "build", *args, "-o", dest)
        obj = dest / "ratio.o"
        dump = run(objdump, "-dr", obj)
        imports = re.findall(r"R_X86_64_PLT32\s+(__\w+)", dump)
        source.write_text(header + "-native([f/2]).\n" + body)
        if imports:
            error = reject(ebi, "build", dest, *args)
            check("ratio:f/2" in error and all(s in error for s in imports), error)
            continue
        run(ebi, "build", *args, "-o", dest)
        image = dest.with_suffix(".so")
        run(cxx, "-shared", "-nostdlib", "-Wl,--no-undefined", obj, "-o", image)
        fn = c.CDLL(str(image)).ebi_5_ratio_f_2
        fn.argtypes = (c.POINTER(c.c_uint64), c.c_uint64, c.c_uint64)
        result = c.c_uint64(31)
        check(fn(c.byref(result), MAX, 0) == 1 and result.value == 31, level)
        check(fn(c.byref(result), MAX, 3) == 0 and result.value == MAX // 3, level)


def main(ebi, cxx, objdump, work):
    work.mkdir(exist_ok=True, parents=True)
    for level in range(4):
        for no_inline in (False, True):
            name = f"O{level}" + ("-calls" if no_inline else "")
            dest = work / name
            args = [SOURCE, f"-O{level}", *REPORTS]
            if no_inline:
                args.append("--no-inline")
            run(ebi, "build", *args, BUDGET, str(MAX), "-o", dest)
            bound = audit(objdump, dest, MAX, level, no_inline)
            run(ebi, "build", *args, BUDGET, str(bound), "-o", dest)
            check(audit(objdump, dest, bound, level, no_inline) == bound, name)
            error = reject(ebi, "build", dest, *args, BUDGET, str(bound - 1))
            check("no_gc" in error and str(bound) in error, error)
            exercise(cxx, dest, work / f"{name}.so")
            print(name, "verified helper graph and instruction budget", bound, flush=True)
    negatives(ebi, work)
    division(ebi, cxx, objdump, work)
    print("verified ineligible helpers, budget overflow and native division")


if __name__ == "__main__":
    compiler, host, tools, directory = sys.argv[1:]
    main(compiler, host, tools, Path(directory).absolute())
