"""C06. Reconstruct private call costs from ELF and exercise the public ABI."""

from collections import Counter
import ctypes as c
from graphlib import TopologicalSorter
import json
from pathlib import Path
import re
import sys

from llvm_cpu_dispatch import disassemble
from llvm_entry_contracts import BUDGET, MAX, OPTION, REPORTS, frames, reject, run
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
INVOICE, SINGLE, LOCAL = ("ebi_7_invoice_" + name for name in ("bill_3", "single_2", "unit_2"))
PEER, QUOTIENT = "ebi_8_supplier_unit_2", "ebi_8_supplier_quotient_2"
PEER_CLAIMS = {INVOICE: {"native", "no_gc", "no_alloc", "zero_alloc"}, SINGLE: {"native"}}
PEER_EDGES = {INVOICE: [LOCAL, PEER, PEER], SINGLE: [PEER], LOCAL: [], PEER: [QUOTIENT],
              QUOTIENT: []}
OBJECTS = {
    "routes": (CLAIMS, EDGES, {ORDINARY}),
    "invoice": (PEER_CLAIMS, PEER_EDGES, set()),
    "supplier": ({PEER: {"no_gc"}}, {PEER: [QUOTIENT], QUOTIENT: []}, set()),
}


def machine(objdump, obj, expected, roots, neighbors, tail):
    code, public = disassemble(objdump, obj)
    check(public == roots | neighbors, public)
    sizes = frames(objdump, obj)
    symbols = re.findall(r"^([0-9a-f]+)\s+[gl]\s+F\s+\.text\s+[0-9a-f]+\s+(\S+)$",
                         run(objdump, "-t", obj), re.M)
    starts = {name: int(pc, 16) for pc, name in symbols}
    targets = {pc: name for name, pc in starts.items() if name not in public}
    check(code.keys() == expected.keys() | neighbors, code.keys())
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
                    # LLVM can fold a condition and a tail jump into one
                    # conditional branch to a private entry. Its fallthrough
                    # remains in this body and the helper is still charged.
                    check(dst in targets, (name, op, args))
                    calls.append(targets[dst])
                    if op.startswith("j"):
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
    return bodies, Counter(jumps)


def audit(objdump, dest, budget, level, no_inline, module):
    claims, source_edges, neighbors = OBJECTS[module]
    inline = level > 0 and not no_inline
    expected = {name: [] for name in claims} if inline else source_edges
    bodies, jumps = machine(objdump, dest / f"{module}.o", expected, claims.keys(), neighbors,
                            REFUSE in claims and level == 3 and no_inline)
    bounds, reachable = {}, {}
    calls = {name: body["calls"] for name, body in bodies.items()}
    for name in TopologicalSorter(calls).static_order():
        reachable[name] = {name}.union(*(reachable[c] for c in calls[name]))
        bounds[name] = bodies[name]["instructions"] + sum(bounds[c] for c in calls[name])
    abi = json.loads((dest / f"{module}.abi.json").read_text())
    rows = abi["entry_contracts"]
    allocation = json.loads((dest / f"{module}.allocation.json").read_text())
    check(rows == allocation["entry_contracts"], rows)
    check(len(rows) == len(claims) and {r["symbol"] for r in rows} == claims.keys(), rows)
    check(abi["variant_options"]["inline"] != no_inline and abi["optimization"] == level, abi)
    for row in rows:
        name = row["symbol"]
        expected = {s: bodies[s] for s in reachable[name]}
        measured = row["machine_bodies"]
        check(len(measured) == len(expected) and {b["symbol"]: b for b in measured} == expected,
              (row, expected))
        check(set(row["requirements"]) == claims[name] and row["evidence"], row)
        check(row["frame_bytes"] == bodies[name]["frame_bytes"] and
              row["instruction_bound"] == bounds[name], (row, bounds))
        check(row["instruction_budget"] == (budget if "no_gc" in claims[name] else None), row)
        check(row.get("gc_heap_words") == (0 if "zero_alloc" in claims[name] else None), row)
        check(row.get("native_allocations") == (0 if "no_alloc" in claims[name] else None), row)

    for suffix, expected in (("before.ll", source_edges), ("ll", calls)):
        ir = (dest / f"{module}.{suffix}").read_text()
        attrs = dict(re.findall(r"^attributes #(\d+) = \{ (.*) \}$", ir, re.M))
        for name, callees in expected.items():
            match = re.search(rf"^define ([^\n]*)@{name}\([^\n]+#(\d+) \{{\n(.*?)^\}}", ir,
                              re.M | re.S)
            check(match and "noredzone" in attrs[match[2]].split(), (name, suffix))
            check(("internal" in match[1]) == (name not in claims), (name, match[1]))
            targets = re.findall(r"\bcall\b[^\n@]*@(ebi_\w+)\(", match[3])
            check(Counter(targets) == Counter(callees), (name, targets, callees))
            if suffix == "ll":
                required = re.findall(r"\bmusttail call\b[^\n@]*@(ebi_\w+)\(", match[3])
                for target, count in Counter(required).items():
                    check(jumps[name, target] >= count, (name, target, count, jumps))
    return max(bounds[name] for name in claims if "no_gc" in claims[name])


def link(cxx, image, *objects):
    run(cxx, "-fno-lto", "-shared", "-nostdlib", "-Wl,--no-undefined", *objects, "-o", image)
    lib = c.CDLL(str(image))

    def entry(name, result, *types):
        fn = getattr(lib, name)
        fn.argtypes, fn.restype = (c.POINTER(result), *types), c.c_uint32

        def invoke(status, expected, *args):
            slot = result(97)
            actual = fn(c.byref(slot), *args)
            check(actual == status and slot.value == (97 if status else expected),
                  (name, args, actual, slot.value))
            check(fn(None, *args) == 2, (name, "null output"))
        return invoke

    return lib, entry


def exercise(cxx, dest, image):
    _, entry = link(cxx, image, dest / "routes.o")
    u8, u16, u32, u64, real = c.c_uint8, c.c_uint16, c.c_uint32, c.c_uint64, c.c_float

    class Order(c.Structure):
        _fields_ = [("units", u16), ("capacity", u16)]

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


def substitute(ebi, work):
    folder = work / "substitute"
    folder.mkdir(exist_ok=True)
    src = folder / "supplier.ebi"
    src.write_text("""-module(supplier).
-export([unit/2]).
-spec unit(u16(), u16()) -> u16().
unit(_, _) -> 65535.
""")
    run(ebi, "build", src, "-o", folder)
    return folder / "supplier.o"


def exercise_peer(cxx, dest, replacement):
    # The supplier's own public symbol receives no claim from its private copy.
    for suffix in ("abi", "allocation"):
        report = json.loads((dest / f"supplier.{suffix}.json").read_text())
        check("entry_contracts" not in report, report)
    u16 = c.c_uint16
    for objects in ((), (replacement,)):
        image = dest.with_suffix(".substitute.so" if objects else ".so")
        lib, entry = link(cxx, image, dest / "invoice.o", *objects)
        check(hasattr(lib, PEER) == bool(objects), image)
        if objects:
            entry(PEER, u16, u16, u16)(0, 65535, 17, 0)
        bill = entry(INVOICE, c.c_uint32, u16, u16, u16)
        single = entry(SINGLE, u16, u16, u16)
        for a, b, d in ((17, 53, 4), (2, 1, 65535), (65535, 65535, 1)):
            bill(0, d // a + a // d + b // d, a, b, d)
            single(0, a // d, a, d)
        bill(1, None, 0, 2, 1)
        bill(1, None, 2, 3, 0)
        single(1, None, 17, 0)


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
    # A same-named private helper cannot justify a checked peer or mask a
    # cycle. An ordinary export of the caller is public even on a return edge.
    peer = sig + "f(X) -> supplier:hidden(X).\n"
    supplier = "-module(supplier).\n-export([hidden/1]).\n-spec hidden(u16()) -> u16().\n"
    invalid("checked-import", sig + "f(X) -> supplier:hidden(hidden(X)).\n" + hidden,
            "-module(supplier).\n-export_ebi([hidden/1]).\n" + hidden)
    invalid("peer-cycle", peer, supplier + "hidden(X) -> risk:f(X).\n")
    invalid("peer-public", "-export([hidden/1]).\n" + peer + hidden,
            supplier + "hidden(X) -> risk:hidden(X).\n")
    invalid("peer-indirect", peer, supplier + "hidden(X) -> F = fun id/1, F(X).\n"
            "-spec id(u16()) -> u16().\nid(X) -> X.\n")
    invalid("peer-wide", peer, supplier.replace("hidden(u16())", "hidden(integer())")
            + "hidden(_) -> 0.\n")
    invalid("peer-external", peer, supplier + '-include("ext.hrl").\nhidden(X) -> ext:pos(), X.\n',
            ("-O3", "-I", SOURCE.parent.parent / "repair" / "cases", "--host-integer", "ext:pos/0"))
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


def verify(ebi, objdump, dest, files, level, no_inline, *owners):
    args = [*files, f"-O{level}", *REPORTS]
    if no_inline:
        args.append("--no-inline")

    def build(budget):
        run(ebi, "build", *args, BUDGET, str(budget), "-o", dest)
        return max(audit(objdump, dest, budget, level, no_inline, owner) for owner in owners)

    bound = build(MAX)
    check(build(bound) == bound, dest)
    error = reject(ebi, "build", dest, *args, BUDGET, str(bound - 1))
    check("no_gc" in error and str(bound) in error, error)
    print(dest.name, "verified helper graph and instruction budget", bound, flush=True)


def main(ebi, cxx, objdump, work):
    work.mkdir(exist_ok=True, parents=True)
    replacement = substitute(ebi, work)
    # The owner of the requested contract deliberately comes second.
    files = (SOURCE.with_name("supplier.ebi"), SOURCE.with_name("invoice.ebi"))
    for level in range(4):
        for no_inline in (False, True):
            name = f"O{level}" + ("-calls" if no_inline else "")
            dest = work / name
            verify(ebi, objdump, dest, (SOURCE,), level, no_inline, "routes")
            exercise(cxx, dest, work / f"{name}.so")
            dest = work / f"peer-{name}"
            verify(ebi, objdump, dest, files, level, no_inline, "invoice")
            exercise_peer(cxx, dest, replacement)
    for flags in (("--lto", "thin"), ("--lto", "full"), ("--profile-generate",)):
        reject(ebi, "build", dest, *files, "-O3", *flags, error=OPTION)
    # A separate request for the supplier's real host entry includes its
    # boundary checks. Audit both objects independently in the reverse order.
    supplier = work / "supplier.ebi"
    invoice = work / "invoice.ebi"
    supplier.write_text(files[0].read_text().replace("-spec unit", "-no_gc([unit/2]).\n-spec unit"))
    invoice.write_text(files[1].read_text())
    verify(ebi, objdump, work / "both", (invoice, supplier), 3, True, "invoice", "supplier")
    negatives(ebi, work)
    division(ebi, cxx, objdump, work)
    print("verified ineligible helpers, budget overflow and native division")


if __name__ == "__main__":
    compiler, host, tools, directory = sys.argv[1:]
    main(compiler, host, tools, Path(directory).absolute())
