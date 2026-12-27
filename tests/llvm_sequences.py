#!/usr/bin/env python3
"""C08. Compare staged and fused numeric sequences using native callbacks."""

from collections import Counter
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check


HERE = Path(__file__).resolve().parent / "placement"
MODULES = ("sequences", "sequences_errors", "sequences_trace")
WRAP = ("-Wl,--wrap=ebi_rt_v1_send_atom",)


def function(ir, symbol):
    pattern = rf"^define [^\n]+@{re.escape(symbol)}\([^\n]*\{{\n(.*?)^\}}"
    body, = re.findall(pattern, ir, re.MULTILINE | re.DOTALL)
    return body


def audit_stages(symbol, before, rows, dump):
    # Match reported locations and result identities against the actual
    # erased expressions, including the two producers of a fused reduction.
    calls = re.findall(r"call ebi_(?:array|vector):(map|filter|sum|fill|from_tuple) :: "
                       r".*? value=(\d+) .*? (\S+\.ebi:\d+:\d+)$", dump, re.MULTILINE)
    sites = {name: (int(value), loc) for name, value, loc in calls}
    check(len(sites) == len(calls), (symbol, calls))
    scratch = []
    expected_heads = []
    for row in rows:
        name = row["operation"]
        size = row["scratch_bytes"]
        if name == "map-filter-sum":
            check(sites.pop("map")[1] == row["map_source"]
                  and sites.pop("filter")[1] == row["filter_source"], row)
            name = "sum"
            expected_heads.append("fused")
        elif name != "from_tuple":
            expected_heads.append(name)
        check(sites.pop(name) == (row["value_id"], row["source"]), row)
        if name == "sum":
            check(size == 0, row)
        else:
            scratch.append((name, row["capacity"], size))
    check(not sites, (symbol, sites))

    body = function(before, symbol)
    # The mailbox ABI wraps the implementation in a process entry guard.
    if "@" + symbol + ".owned(" in body:
        body = function(before, symbol + ".owned")
    heads = re.findall(r"^sequence\.(\w+)\.head\d*:", body, re.MULTILINE)
    check(heads == expected_heads, (symbol, heads, expected_heads))
    actual = []
    for name, length, element in re.findall(
            r"%sequence\.(\w+)\.data\d* = alloca \[(\d+) x (i\d+|float|double)\]", body):
        stride = (int(element[1:]) // 8 if element.startswith("i")
                  else {"float": 4, "double": 8}[element])
        actual.append((name, int(length), int(length) * stride))
    check(Counter(actual) == Counter(scratch), (symbol, actual, scratch))
    return body


def square_chain(name, symbol, rows, body, optimized, capacity, fusion):
    operations = [r["operation"] for r in rows]
    check(all(r["capacity"] == capacity for r in rows), rows)
    if fusion:
        check(operations == ["map-filter-sum"], rows)
        # One input address, one loop entry and one back edge. Scalar
        # callback result slots may remain when inlining is disabled.
        check(len(re.findall(r"getelementptr(?: inbounds)? i8, ptr", body)) == 1
              and body.count("label %sequence.fused.head") == 2
              and re.search(r"add i64 %index, 1\b", body), (name, body))
        for text in (body, function(optimized, symbol)):
            check(not re.search(r"alloca \[|@malloc\(|@ebi_rt_v1_\w*alloc\(", text), name)
    else:
        check(operations == ["map", "filter", "sum"]
              and [r["scratch_bytes"] for r in rows] == [capacity * 2, capacity * 2, 0], rows)


def audit(batch, module, dump, level, flags):
    abi = json.loads((batch / f"{module}.abi.json").read_bytes())
    fusion = "--no-sequence-fusion" not in flags
    check(abi["sequence_fusion"] == fusion and abi["optimization"] == level
          and abi["variant_options"]["inline"] == ("--no-inline" not in flags), batch)
    check(abi["resource_context"] == (module == "sequences_trace"), module)
    before = (batch / f"{module}.before.ll").read_text()
    optimized = (batch / f"{module}.ll").read_text()
    functions = {e["symbol"]: e["function"] for e in abi["entries"]}
    loops = abi["sequence_loops"]
    check(loops and all(row["function"] in functions for row in loops), loops)
    for symbol, qualified in functions.items():
        name = qualified.split(":")[1]
        rows = [r for r in loops if r["function"] == symbol]
        source = dump.split("  function " + qualified + " ")[1].split("\n  function ")[0]
        body = audit_stages(symbol, before, rows, source)
        operations = [r["operation"] for r in rows]
        if qualified == "sequences_trace:reserved/1":
            check(operations == (["map-filter-sum"] if fusion else ["map", "filter", "sum"])
                  and "@ebi_rt_v1_alloc(" in body and "@ebi_rt_v1_drop(" in body, qualified)
        elif not fusion or module != "sequences" or name == "shared/1":
            check("map-filter-sum" not in operations, (qualified, rows))
        if module == "sequences":
            sizes = {"selected/1": 4, "bounded/1": 4096, "single/1": 1, "empty/1": 0}
            if name in sizes:
                square_chain(name, symbol, rows, body, optimized, sizes[name], fusion)
            if name == "bounded/1" and "--no-inline" in flags:
                machine = function(optimized, symbol)
                for callback in ("square", "above_nine"):
                    pattern = rf"\bcall\b.*@ebi_9_sequences_{callback}_1\("
                    check(re.search(pattern, machine), callback)
            if name == "shared/1":
                check(operations == ["map", "filter", "sum"], rows)
            if name in ("copy63/2", "copy64/2"):
                length = 63 if name == "copy63/2" else 64
                check(operations == ["map"] and rows[0]["capacity"] == length
                      and rows[0]["scratch_bytes"] == length, rows)
            if name == "rounded/1":
                check("fadd float" in body and "fadd double" not in body, body)
    errors = abi["error_atoms"]
    names = {"map_second", "filter_first"}
    if module == "sequences_errors":
        names.add("bounds")
    if module != "sequences":
        check(set(errors) == names and len(set(errors.values())) == len(names)
              and all(-(1 << 31) <= n < 0 for n in errors.values()), errors)
    if module == "sequences_trace":
        check("ebi_rt_v1_send_atom" in abi["runtime_imports"] and not abi["receives"], module)
    if module == "sequences":
        # The self-contained ELF must not acquire an undefined libc symbol
        # during instruction selection for a large copy or fill.
        obj = (batch / f"{module}.o").read_bytes()
        check(not abi["runtime_imports"] and b"memcpy\0" not in obj and b"memset\0" not in obj,
              batch)
    return abi


def run(host, driver, out, batches, reports, error=None):
    numeric, errors, trace = reports
    args = (numeric["atoms"]["bounds"], errors["error_atoms"]["map_second"],
            errors["error_atoms"]["filter_first"], errors["error_atoms"]["bounds"],
            errors["atoms"]["bounds"], trace["error_atoms"]["map_second"],
            trace["error_atoms"]["filter_first"])
    check(args[0] > 0 and args[4] > 0, args)
    exe = out / "native"
    objects = [batch / f"{name}.o" for batch, name in zip(batches, MODULES)]
    host.link(exe, driver, *objects, flags=WRAP)
    return host.run(exe, *map(str, args), error=error)


def controls(host, root, driver, batches, reports):
    # Only one module changes per control. Keep the same native observers
    # and the other two original objects.
    for i, old, new, error in (
        (0, "X > 9", "X >= 9", "wrong result slot"),
        (1, "X =:= 2", "X =:= 3", "wrong entry status"),
        (2, "self() ! test", "self() ! visit", "wrong callback order"),
    ):
        name = MODULES[i]
        out = root / f"control-{i}"
        out.mkdir()
        source = out / f"{name}.ebi"
        original = (HERE / source.name).read_text()
        check(original.count(old) == 1, old)
        source.write_text(original.replace(old, new))
        host.run(host.ebi, "build", source, "-O3", "-o", out / "batch")
        objects, changed = batches.copy(), reports.copy()
        objects[i] = out / "batch"
        changed[i] = json.loads((objects[i] / f"{name}.abi.json").read_bytes())
        run(host, driver, out, objects, changed, error)
    print("PASS detected changed predicate, exception order and callback messages")


def reject_scratch(host, root):
    for name, signature, body, error in (
        ("dynamic", "array(N,u8())", "ebi_vector:length(ebi_array:filter(fun(_) -> true end, X))",
         "a numeric sequence requires a fixed capacity"),
        ("oversized", "u8()", "A = ebi_array:fill(32769, X), ebi_array:length(A)",
         "numeric sequence temporaries exceed 32768 bytes"),
    ):
        source = root / f"{name}.ebi"
        source.write_text(f"-module({name}).\n-export([run/1]).\n"
                          f"-spec run({signature}) -> usize().\nrun(X) -> {body}.\n")
        host.run(host.ebi, "check", source)
        out = root / name
        message = host.run(host.ebi, "build", source, "-O3", "-o", out, error=error)
        check("E_LLVM_UNSUPPORTED" in message and not (out / f"{name}.o").exists(), message)
    print("PASS rejected unbounded and oversized temporaries before publication")


def check_lifetimes(host, root):
    for name, kind, body, error in (
        ("keep", "array", "M = ebi_array:map(fun(X) -> X end,A), "
         "_ = ebi_array:get(M,0), run(A,N-1)", None),
        ("reuse", "array", "M = ebi_array:map(fun(X) -> X end,A), run(M,N-1)",
         "a numeric sequence temporary cannot outlive a tail transfer"),
        ("subrange", "slice", "M = ebi_array:fill(4,ebi_slice:get(A,0)), "
         "S = ebi_slice:sub(M,0,4), run(S,N-1)",
         "a numeric sequence temporary cannot outlive a tail transfer"),
        ("suspended", "array", "M = ebi_array:map(fun(X) -> X end,A), erlang:yield(), "
         "ebi_array:get(M,0)", "cannot retain a borrowed raw address across erlang:yield/0"),
    ):
        source = root / f"{name}.ebi"
        source.write_text(f"-module({name}).\n-export([run/2]).\n"
                          f"-spec run({kind}(4,u8()),u32()) -> u8().\n"
                          f"run(A,0) -> ebi_{kind}:get(A,0);\nrun(A,N) -> {body}.\n")
        host.run(host.ebi, "check", source)
        out = root / name
        message = host.run(host.ebi, "build", source, "-O2", "-o", out, error=error)
        if error:
            check("E_LLVM_UNSUPPORTED" in message and not out.exists(), message)
        else:
            report = json.loads((out / f"{name}.abi.json").read_bytes())
            check(any(row["operation"] == "tail loop" for row in report["operations"]), report)
    print("PASS caller input can recur while a local stage and its subviews cannot escape")


def execute(host, root):
    reject_scratch(host, root)
    check_lifetimes(host, root)
    driver = root / "driver.o"
    host.compile(HERE / "sequences.cpp", driver)
    reference = None
    for level in range(4):
        modes = [(), ("--no-sequence-fusion",)]
        if level == 3:
            modes += [("--no-inline",), ("--no-inline", "--no-sequence-fusion")]
        for flags in modes:
            mode = f"O{level}" + "".join(flags)
            out = root / mode
            batches, reports = [], []
            for name in MODULES:
                batch = out / name
                dump = host.run(host.ebi, "build", HERE / f"{name}.ebi", f"-O{level}", *flags,
                                "--emit-llvm", "--dump-runtime", "-o", batch)
                batches.append(batch)
                reports.append(audit(batch, name, dump, level, flags))
            trace = run(host, driver, out, batches, reports)
            check(trace.startswith("numeric 90932 88954656\n") and
                  trace.endswith("effects 90963 20\n"), (mode, trace))
            check(reference is None or trace == reference, (mode, trace))
            reference = trace
            print(f"PASS {mode} compared 90963 native calls and 20 delivered messages")
            if level == 3 and not flags:
                controls(host, root, driver, batches, reports)


if __name__ == "__main__":
    ebi, cxx, runtime, sanitize, *link = sys.argv[1:]
    with TemporaryDirectory(prefix="llvm-sequences-") as tmp:
        execute(Host([ebi, cxx, runtime, sanitize, tmp, *link], strict=True), Path(tmp))
