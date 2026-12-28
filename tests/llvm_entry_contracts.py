"""C06. Check fixed host contracts against the actual ELF and a separately built caller."""

import ctypes
from graphlib import TopologicalSorter
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from llvm_host import check


DATA = Path(__file__).resolve().with_suffix("")
BENCH = DATA.parents[1] / "benchmarks" / "ebi"
CAPABILITY = "E_TARGET_CAPABILITY"
OPTION = "E_LLVM_OPTION"
BUDGET = "--no-gc-budget"
MAX = (1 << 64) - 1
REPORTS = ("--emit-llvm", "--allocation-report")
ORDER = {"ebi_5_order_value_1": {"native", "zero_alloc"}}
ENTRIES = {
    "ebi_7_entries_choose_3": {"native"},
    "ebi_7_entries_scale_2": {"zero_alloc"},
    "ebi_7_entries_smaller_2": {"no_alloc", "zero_alloc"},
    "ebi_7_entries_price_1": {"native", "no_alloc", "zero_alloc", "no_gc"},
    "ebi_7_entries_flip_1": {"no_gc"},
}


def run(*args, error=None):
    proc = subprocess.run(args, text=True, capture_output=True, timeout=90,
                          env={**os.environ, "DEBUGINFOD_URLS": ""})
    check(proc.returncode == int(error is not None) and (not error or error in proc.stderr)
          and not re.search("Sanitizer|runtime error:|internal error", proc.stderr),
          (args, proc.returncode, proc.stdout[-500:], proc.stderr[-1400:]))
    return proc.stderr if error else proc.stdout


def snapshot(path):
    return {p.name: p.read_bytes() for p in path.iterdir()}


def reject(ebi, action, dest, *args, error=CAPABILITY):
    previous = snapshot(dest)
    detail = run(ebi, action, "-o", dest, *args, error=error)
    check(snapshot(dest) == previous, ("published after failure", args))
    return detail


def frames(objdump, obj):
    # Pair stack records to entry addresses via relocations, never by assuming
    # the symbol table and the stack-size section use the same order.
    dump = run(objdump, "-rs", obj)
    records = dump.split("Contents of section .stack_sizes:\n", 1)[1].split("Contents of", 1)[0]
    data = bytes.fromhex("".join(line.split(None, 1)[1].split("  ", 1)[0]
                                 for line in records.splitlines() if line.strip()))
    table = dump.split("RELOCATION RECORDS FOR [.stack_sizes]:", 1)[1].split("Contents of", 1)[0]
    relocs = re.findall(r"^([0-9a-f]+)\s+R_X86_64_64\s+\.text(?:\+0x([0-9a-f]+))?$", table, re.M)
    sizes = {}
    cursor = 0
    for offset, target in relocs:
        check(int(offset, 16) == cursor and data[cursor:cursor + 8] == bytes(8), (obj, offset))
        cursor += 8
        frame = shift = 0
        while True:
            part = data[cursor]
            cursor += 1
            frame |= (part & 127) << shift
            if not part & 128:
                break
            shift += 7
        address = int(target or "0", 16)
        check(address not in sizes, (obj, address))
        sizes[address] = frame
    check(cursor == len(data), (obj, relocs))
    return sizes


def decoded(objdump, obj, names):
    # Count every instruction within each ELF symbol's size, including error
    # branches. A backward edge can still be acyclic after block placement.
    dump = run(objdump, "-dt", "--x86-asm-syntax=intel", obj)
    sizes = frames(objdump, obj)
    pattern = r"^ *([0-9a-f]+):((?: [0-9a-f]{2})+)[ \t]+(\S+)[ \t]*(.*)$"
    instructions = {int(addr, 16): (len(bytes.fromhex(raw)), op, args)
                    for addr, raw, op, args in re.findall(pattern, dump, re.M)}
    symbols = re.findall(r"^([0-9a-f]+)\s+g\s+F\s+\.text\s+([0-9a-f]+)\s+(\S+)$", dump, re.M)
    evidence = {}
    for start, size, name in symbols:
        if name not in names:
            continue
        pc = address = int(start, 16)
        end = pc + int(size, 16)
        graph = {}
        while pc < end:
            length, op, args = instructions[pc]
            check(not op.startswith(("call", "loop")) and op not in ("<unknown>", "syscall"),
                  (name, pc, op))
            next_pc = pc + length
            edges = graph[pc] = []
            if op.startswith("j"):
                target = re.match(r"0x([0-9a-f]+)\b", args)
                check(target, (name, pc, args))
                edges.append(int(target[1], 16))
            if op not in ("ret", "jmp"):
                edges.append(next_pc)
            pc = next_pc
        check(pc == end and graph and all(dst in graph for row in graph.values() for dst in row),
              (name, graph))
        TopologicalSorter(graph).prepare()
        evidence[name] = (sizes[address], len(graph))
    check(evidence.keys() == names.keys(), (obj, evidence))
    return evidence


def audit(objdump, dest, module, claims, budget):
    abi = json.loads((dest / f"{module}.abi.json").read_text())
    allocations = json.loads((dest / f"{module}.allocation.json").read_text())
    rows = abi["entry_contracts"]
    check(rows == allocations["entry_contracts"] and len(rows) == len(claims), rows)
    check(not abi["resource_context"] and not abi["features"] and abi["cpu"] == "x86-64", module)
    entries = {e["symbol"]: e for e in abi["entries"] if e["visibility"] == "external"}
    check({r["symbol"] for r in rows} == claims.keys() <= entries.keys(), rows)
    if module == "order":
        record, = entries["ebi_5_order_value_1"]["parameters"]
        check(record["tag"] == "order" and record["offsets"] == [0, 8, 16, 20, 22]
              and record["bytes"] == record["stride"] == 24 and record["alignment"] == 8, record)
        check(entries["ebi_5_order_value_1"]["payload"]["bytes"] == 16, entries)
    if module == "entries":
        record, = entries["ebi_7_entries_price_1"]["parameters"]
        check(record["offsets"] == [0, 4, 8, 12] and record["fields"][-1]["domain"] == "1", record)
        check("ebi_7_entries_ordinary_1" in entries, entries)
    machine = decoded(objdump, dest / f"{module}.o", claims)
    for row in rows:
        name = row["symbol"]
        wanted = claims[name]
        check(sorted(row["requirements"]) == sorted(wanted), row)
        check(row["function"] == entries[name]["function"] and row["evidence"], row)
        check((row["frame_bytes"], row["instruction_bound"]) == machine[name], row)
        check(row["instruction_budget"] == (budget if "no_gc" in wanted else None), row)
        check(row.get("gc_heap_words") == (0 if "zero_alloc" in wanted else None), row)
        check(row.get("native_allocations") == (0 if "no_alloc" in wanted else None), row)
    for suffix in ("before.ll", "ll"):
        ir = (dest / f"{module}.{suffix}").read_text()
        attrs = dict(re.findall(r"^attributes #(\d+) = \{ (.*) \}$", ir, re.M))
        for name in claims:
            body = re.search(rf"^define [^\n]* @{name}\([^\n]* #(\d+) \{{\n(.*?)^\}}", ir,
                             re.M | re.S)
            check(body and "noredzone" in attrs[body[1]].split(), (module, suffix, name))
            check(not re.search(r"\b(?:call|invoke)\b(?!.*@llvm\.)", body[2]), (name, body[2]))
    return machine


def spellings(work):
    text = (BENCH / "bench_order.ebi").read_text().replace("bench_order", "order")
    for name, directives in (("check", "-check({value/1, [native, zero_alloc]})."),
                             ("legacy", "-native([value/1]).\n-zero_alloc([value/1]).")):
        folder = work / name
        folder.mkdir(exist_ok=True)
        order = folder / "order.ebi"
        order.write_text(text.replace("-spec value", directives + "\n-spec value"))
        yield order


def negatives(ebi, work, dest, order):
    entries = DATA / "entries.ebi"
    missing = reject(ebi, "build", dest, entries)
    check("no_gc" in missing and BUDGET in missing, missing)
    reject(ebi, "build", dest, order, BUDGET, "500", error=OPTION)
    reject(ebi, "check", dest, order, BUDGET, "500", error=BUDGET + " requires build")
    reject(ebi, "build", dest, entries, BUDGET, error="missing value for " + BUDGET)
    reject(ebi, "build", dest, entries, BUDGET, "500", BUDGET, "501",
           error="duplicate option " + BUDGET)
    for number in ("0", "-1", "+1024", "0x400", "1e4", "1200 ", str(MAX + 1)):
        reject(ebi, "build", dest, entries, BUDGET, number, error=OPTION)
    reject(ebi, "build", dest, order, "--cpu", "native")
    reject(ebi, "build", dest, order, BENCH / "bench_sum.ebi", "--cpu", "dispatch")
    if os.environ.get("EBI_TEST_RUNTIME") == "1":
        reject(ebi, "build", dest, order, DATA.parent / "llvm_inputs" / "owned.ebi")

    def invalid(arity, requirement, body, *options, contextual=False):
        src = work / "reject.ebi"
        header = f"-module(reject).\n-export([f/{arity}]).\n"
        # Each ordinary version must be translatable. Only the additional
        # guarantee should fail, even if inlining could erase the source call.
        src.write_text(header + body + "\n")
        plain = work / "plain"
        run(ebi, "build", src, "-O3", *options, "-o", plain)
        check("entry_contracts" not in json.loads((plain / "reject.abi.json").read_text()), body)
        src.write_text(header + f"-check({{f/{arity}, [{requirement}]}}).\n{body}\n")
        if requirement == "no_gc":
            options = (*options, BUDGET, str(MAX))
        # A context would disqualify order itself before the tested entry.
        batch = (src,) if contextual else (order, src)
        error = reject(ebi, "build", dest, *batch, "-O3", *options)
        check(f"reject:f/{arity}" in error, error)

    invalid(1, "no_gc", "-spec f(u8()) -> u8().\nf(0) -> 0;\nf(X) -> f(X).")
    invalid(1, "zero_alloc", "-spec f(integer()) -> integer().\nf(X) -> X.")
    invalid(1, "native", "-spec f(slice(u8())) -> u8().\nf(_) -> 0.")
    invalid(1, "native", "-spec f(u8()) -> {u8(), u8()}.\nf(X) -> {X, X}.")
    invalid(1, "native", """
-record(quote, {units :: u16()}).
-layout(quote, c).
-spec f(borrow(#quote{})) -> u16().
f(#quote{units = X}) -> X.
""")
    # A separate host export is outside the private helper graph.
    invalid(1, "no_alloc", """
-export([hidden/1]).
-spec f(u16()) -> u16().
f(X) -> hidden(X).
-spec hidden(u16()) -> u16().
hidden(X) -> X.
""")
    invalid(0, "native", """
-include("ext.hrl").
-spec f() -> boolean().
f() -> ext:pos() =:= 0.
""", "-I", DATA.parent / "repair" / "cases", "--host-integer", "ext:pos/0")
    if os.environ.get("EBI_TEST_RUNTIME") == "1":
        invalid(1, "no_alloc", """
-spec f(u8()) -> u8().
f(0) -> 0;
f(X) -> {ok, B} = ebi_mem:alloc(1), ok = ebi_mem:free(B), X.
""", contextual=True)


def division(ebi, cxx, objdump, work, previous):
    # Even a source-level leaf can acquire a compiler helper during codegen.
    # Check whether the target lowered udiv i65 directly at this level.
    source = work / "quotient.ebi"
    plain = """-module(quotient).
-export([quotient/2]).
-spec quotient(u64(), u64()) -> u64().
quotient(X, Y) -> X div Y.
"""
    checked = plain.replace("-spec", "-no_alloc([quotient/2]).\n-spec")
    for level in ("-O0", "-O2"):
        dest = work / f"division{level}"
        source.write_text(plain)
        run(ebi, "build", source, level, "-o", dest)
        obj = dest / "quotient.o"
        machine = run(objdump, "-dr", obj)
        source.write_text(checked)
        if re.search(r"\bcallq?\b", machine):
            error = reject(ebi, "build", previous, source, level)
            check("quotient:quotient/2" in error, error)
            for helper in re.findall(r"R_X86_64_PLT32\s+(__\w+)", machine):
                check(helper in error, error)
            continue
        run(ebi, "build", source, level, *REPORTS, "-o", dest)
        audit(objdump, dest, "quotient", {"ebi_8_quotient_quotient_2": {"no_alloc", "zero_alloc"}},
              None)
        image = work / f"division{level}.so"
        run(cxx, "-shared", "-nostdlib", "-Wl,--no-undefined", obj, "-o", image)
        invoke = ctypes.CDLL(str(image)).ebi_8_quotient_quotient_2
        word = ctypes.c_uint64
        invoke.argtypes = [ctypes.POINTER(word), word, word]
        out = word(99)
        check(invoke(ctypes.byref(out), MAX, 0) == 1 and out.value == 99, level)
        check(invoke(ctypes.byref(out), MAX, 3) == 0 and out.value == MAX // 3, level)


def main(ebi, cxx, objdump, work):
    work.mkdir(exist_ok=True, parents=True)
    host = work / "driver.o"
    run(cxx, "-std=c++20", "-O2", "-fno-fast-math", "-ffp-contract=off", "-march=x86-64",
        "-fno-lto", "-c", DATA / "driver.cpp", "-o", host)
    check_order, legacy_order = spellings(work)
    entries = DATA / "entries.ebi"
    for i in range(4):
        level = f"-O{i}"
        budget = MAX
        for source in (check_order, legacy_order):
            dest = source.parent / level[1:]
            run(ebi, "build", source, entries, level, *REPORTS, BUDGET, str(budget), "-o", dest)
            order = audit(objdump, dest, "order", ORDER, None)
            members = audit(objdump, dest, "entries", ENTRIES, budget)
            binary = source.parent / f"host{level}"
            run(cxx, host, dest / "order.o", dest / "entries.o", "-o", binary)
            run(binary)
            if source == check_order:
                expected = order, members
                budget = max(bound for name, (_, bound) in members.items()
                             if "no_gc" in ENTRIES[name])
            else:
                check((order, members) == expected, (level, expected, order, members))
                error = reject(ebi, "build", dest, source, entries, level, *REPORTS,
                               BUDGET, str(budget - 1))
                check("no_gc" in error and str(budget) in error, error)
        print(f"{level} verified six fixed entries, both spellings and budget {budget}", flush=True)
    negatives(ebi, work, dest, check_order)
    division(ebi, cxx, objdump, work, dest)


if __name__ == "__main__":
    compiler, host, tools, directory = sys.argv[1:]
    main(compiler, host, tools, Path(directory).absolute())
