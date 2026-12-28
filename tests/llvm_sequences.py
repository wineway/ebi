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
DYNAMIC = "sequences_dynamic"
QUOTA = "sequence_quota"
WRAP = ("-Wl,--wrap=ebi_rt_v1_send_atom",)

# Keep the numeric example free of a runtime context. Exercise identical
# variable-size stages here with a visible reservation and an after block.
QUOTA_SOURCE = """-module(sequence_quota).
-export([reserved/2, ordered/2]).
-spec reserved(array(N,u8()),ebi:val(N,0..4096)) -> u32().
reserved(A,_) ->
    {ok,_} = heap:zalloc(3),
    M = ebi_array:map(fun(X) -> X*X end,A),
    V = ebi_array:filter(fun(X) -> X>9 end,M),
    ebi_vector:sum(V).
-spec second(u8()) -> u8().
second(2) -> error(map_second);
second(X) -> X.
-spec first(u8()) -> boolean().
first(_) -> error(filter_first).
-spec ordered(array(N,u8()),ebi:val(N,0..4096)) -> u32().
ordered(A,_) ->
    {ok,B} = heap:zalloc(3),
    try
        M = ebi_array:map(fun second/1,A),
        V = ebi_array:filter(fun first/1,M),
        ebi_vector:sum(V)
    after
        ebi_mem:free(B)
    end.
"""


def function(ir, symbol):
    pattern = rf"^define [^\n]+@{re.escape(symbol)}\([^\n]*\{{\n(.*?)^\}}"
    body, = re.findall(pattern, ir, re.MULTILINE | re.DOTALL)
    return body


def audit_stages(symbol, before, rows, dump):
    # Match reported locations and result identities against the actual
    # erased expressions, including the two producers of a fused reduction.
    calls = re.findall(r"call ebi_(?:array|vector):(map|filter|sum|fill|from_tuple) :: "
                       r".*? value=(\d+) .*? (\S+\.ebi:\d+:\d+)$", dump, re.MULTILINE)
    sites = {(name, loc): int(value) for name, value, loc in calls}
    check(len(sites) == len(calls), (symbol, calls))
    scratch = []
    expected_heads = []
    for row in rows:
        name = row["operation"]
        size = row["scratch_bytes"]
        if name == "map-filter-sum":
            check(sites.pop(("map", row["map_source"])) > 0
                  and sites.pop(("filter", row["filter_source"])) > 0, row)
            name = "sum"
            expected_heads.append("fused")
        elif name != "from_tuple":
            expected_heads.append(name)
        check(sites.pop((name, row["source"])) == row["value_id"], row)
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


def frame_budget(name, symbol, before, optimized, rows, fusion, inline):
    # The caller retains a 32 KiB selection across a private call. In
    # staged mode, inlining the private stages would add another 16 KiB.
    caller = name == "budget/3"
    reserved = caller or not fusion
    stride = 4 if caller else 2
    ops = ["map", "filter", "sum"] if reserved else ["map-filter-sum"]
    sizes = [4096 * stride, 4096 * stride, 0] if reserved else [0]
    check([r["operation"] for r in rows] == ops and
          [r["scratch_bytes"] for r in rows] == sizes, (name, rows))
    group, = re.findall(rf"^define [^\n]+@{re.escape(symbol)}\([^\n]*\) (#\d+) \{{",
                        before, re.MULTILINE)
    attrs, = re.findall(rf"^attributes {group} = (.+)$", before, re.MULTILINE)
    check(("noinline" in attrs) == (reserved or not inline), (name, attrs))
    if reserved:
        machine = function(optimized, symbol)
        arrays = re.findall(r"alloca \[(\d+) x (\w+)\]", machine)
        check(arrays == [("4096", f"i{stride * 8}")] * 2, (name, arrays))
        if caller and (not fusion or not inline):
            check("@ebi_17_sequences_dynamic_inner_2(" in machine, name)


def varying_chain(name, symbol, rows, body, before, optimized, fusion, inline):
    bounds = {
        "reduce/2": ("L", 1, 4096), "aligned/3": ("R", 2, 4),
        "separate/4": ("N", 4, 4096), "exchange/5": ("N", 1, 32),
        "signed/2": ("K", 2, 255), "rounded/2": ("F", 2, 4096),
        "budget/3": ("N", 1, 4096), "inner/2": ("N", 1, 4096),
    }
    index, param, limit = bounds.get(name, ("N", 2, 4096))
    # Each traversal uses a live input length or a retained count.
    if rows:
        test = r"icmp ult i64 %index\d*, %[-.\w]+"
        check(len(re.findall(test, body)) == len(rows), (name, rows, body))
    check(not re.search(r"alloca [^\n]*, i\d+ %|@malloc\(|@ebi_rt_v1_\w*alloc\(", body), name)
    if name == "branch/5":
        expected = []
        for letter, position, size in (("T", 1, 7), ("U", 4, 4096)):
            stages = ([("map-filter-sum", 0)] if fusion else
                      [("map", size * 2), ("filter", size * 2), ("sum", 0)])
            for op, scratch in stages:
                expected.append((letter, position, size, op, scratch))
        check([(r["length_index"], r["length_parameter"], r["capacity"], r["operation"],
                r["scratch_bytes"]) for r in rows] == expected, rows)
        return
    for row in rows:
        check((row["length_index"], row["length_parameter"], row["capacity"])
              == (index, param, limit), row)
    if name in ("budget/3", "inner/2"):
        frame_budget(name, symbol, before, optimized, rows, fusion, inline)
        return
    if name == "reduce/2" and f"@{symbol}(" not in optimized:
        # The private function has one caller. When LLVM removes it, audit
        # the lowered stages above and the actual inlined computation here.
        symbol = "ebi_17_sequences_dynamic_reversed_2"
        caller = function(optimized, symbol)
        for pattern in (r"load i8,", r"mul .*i16 (%\w+), \1\b", r"icmp ugt i16 .*?, 9\b",
                        r"add .*i3[23] ", r"store i32 "):
            check(re.search(pattern, caller), (pattern, caller))
        check(fusion and inline, name)
    if name in ("selected/2", "reduce/2", "separate/4", "aligned/3", "exchange/5"):
        square_chain(name, symbol, rows, body, optimized, limit, fusion)
        return
    operations = [r["operation"] for r in rows]
    if name == "signed/2" and fusion:
        check(operations == ["map-filter-sum"], rows)
    elif name in ("signed/2", "shared/2", "captured/3", "ordered/2", "rounded/2"):
        check(operations == ["map", "filter", "sum"], rows)
        size = limit * {"signed/2": 1, "ordered/2": 1, "rounded/2": 4}.get(name, 2)
        check([r["scratch_bytes"] for r in rows] == [size, size, 0], rows)
    elif name == "retained/3":
        check(operations == ["map", "filter"], rows)
    elif name == "squared/3":
        check(operations == ["map"], rows)
    else:
        check(not rows, (name, rows))
    if name == "rounded/2":
        check("fadd float" in body and "fadd double" not in body, name)
    if name == "reversed/2":
        check("@ebi_17_sequences_dynamic_reduce_2(" in body, body)


def audit(batch, module, dump, level, flags):
    abi = json.loads((batch / f"{module}.abi.json").read_bytes())
    fusion = "--no-sequence-fusion" not in flags
    check(abi["sequence_fusion"] == fusion and abi["optimization"] == level
          and abi["variant_options"]["inline"] == ("--no-inline" not in flags), batch)
    check(abi["resource_context"] == (module in ("sequences_trace", QUOTA)), module)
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
        if module == DYNAMIC:
            varying_chain(name, symbol, rows, body, before, optimized, fusion, "--no-inline" not in flags)
        elif module == QUOTA and rows:
            cleanup = "free" if name == "ordered/2" else "drop"
            expected = (["map-filter-sum"] if fusion and name == "reserved/2"
                        else ["map", "filter", "sum"])
            check(operations == expected and "@ebi_rt_v1_alloc(" in body
                  and f"@ebi_rt_v1_{cleanup}(" in body, qualified)
            check(all((r["length_parameter"], r["capacity"]) == (2, 4096) for r in rows), rows)
        elif qualified == "sequences_trace:reserved/1":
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
    if module in ("sequences", DYNAMIC):
        # The self-contained ELF must not acquire an undefined libc symbol
        # during instruction selection for a large copy or fill.
        obj = (batch / f"{module}.o").read_bytes()
        check(not abi["runtime_imports"] and b"memcpy\0" not in obj and b"memset\0" not in obj,
              batch)
    return abi


def varying(host, driver, out, level, flags):
    batch = out / DYNAMIC
    dump = host.run(host.ebi, "build", HERE / f"{DYNAMIC}.ebi", f"-O{level}", *flags,
                    "--emit-llvm", "--dump-runtime", "-o", batch)
    abi = audit(batch, DYNAMIC, dump, level, flags)
    check(any(row["operation"] == "tail loop" and "exchange" in row["function"]
              for row in abi["operations"]), abi["operations"])
    charges = out / QUOTA
    source = out / f"{QUOTA}.ebi"
    source.write_text(QUOTA_SOURCE)
    dump = host.run(host.ebi, "build", source, f"-O{level}", *flags,
                    "--emit-llvm", "--dump-runtime", "-o", charges)
    charged = audit(charges, QUOTA, dump, level, flags)
    exe = out / "varying"
    host.link(exe, driver, batch / f"{DYNAMIC}.o", charges / f"{QUOTA}.o")
    args = (abi["atoms"]["bounds"], abi["error_atoms"]["map_second"],
            abi["error_atoms"]["filter_first"], charged["error_atoms"]["map_second"],
            charged["error_atoms"]["filter_first"])
    result = host.run(exe, *map(str, args))
    check(result == "dynamic 5608\n", result)
    return result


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
    for name, spec, body, error in (
        ("unrelated", "array(N,u8()), ebi:val(M,0..8)",
         "ebi_vector:length(ebi_array:filter(fun(_) -> true end,A))",
         "a numeric sequence requires a fixed capacity"),
        ("combined", "array(N,u8()), ebi:val(N,0..8193)",
         "B=ebi_array:map(fun(X) -> X*X end,A), V=ebi_array:filter(fun(_) -> true end,B), "
         "ebi_vector:sum(V) + ebi_array:length(B)",
         "numeric sequence temporaries exceed 32768 bytes"),
        ("park", "array(N,u8()), ebi:val(N,0..8)",
         "B=ebi_array:map(fun(X) -> X*X end,A), erlang:yield(), ebi_array:length(B)",
         "cannot retain a borrowed raw address across erlang:yield/0"),
    ):
        source = root / f"{name}.ebi"
        source.write_text(f"-module({name}).\n-export([run/2]).\n"
                          f"-spec run({spec}) -> usize().\nrun(A,_) -> {body}.\n")
        host.run(host.ebi, "check", source)
        out = root / name
        for flags in ((), ("--no-sequence-fusion",)):
            message = host.run(host.ebi, "build", source, "-O3", *flags, "-o", out, error=error)
            check("E_LLVM_UNSUPPORTED" in message and not out.exists(), message)
    # A mandatory higher-order expansion has no local length PHI. The
    # enclosing frame's identically spelled N belongs to a different array.
    source = root / "other_frame.ebi"
    source.write_text("""-module(other_frame).
-export([run/4]).
-spec id(u8()) -> u8().
id(X) -> X.
-spec read(fun((u8()) -> u8()), ebi:val(N,0..8), array(N,u8())) -> u32().
read(F, _, A) ->
    M = ebi_array:map(fun(X) -> F(X) end, A),
    ebi_vector:sum(ebi_array:filter(fun(X) -> X > 0 end, M)).
-spec run(ebi:val(N,0..8), array(N,u8()), ebi:val(L,0..8), array(L,u8())) -> u32().
run(_, _, C, A) -> read(fun id/1, C, A).
""")
    host.run(host.ebi, "check", source)
    out = root / "other_frame"
    for flags in ((), ("--no-inline", "--no-sequence-fusion")):
        message = host.run(host.ebi, "build", source, "-O3", *flags, "-o", out,
                           error="numeric sequence length is unavailable in this frame")
        check("E_LLVM_UNSUPPORTED" in message and not out.exists(), message)
    print("PASS rejected unbounded, oversized and escaping temporaries before publication")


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
    dynamic_driver = root / "varying.o"
    host.compile(HERE / f"{DYNAMIC}.cpp", dynamic_driver)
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
            varied = varying(host, dynamic_driver, out, level, flags)
            check(reference is None or (trace, varied) == reference, (mode, trace, varied))
            reference = trace, varied
            print(f"PASS {mode} compared 90963 fixed and 5608 varying-length calls and 20 messages")
            if level == 3 and not flags:
                controls(host, root, driver, batches, reports)


if __name__ == "__main__":
    ebi, cxx, runtime, sanitize, *link = sys.argv[1:]
    with TemporaryDirectory(prefix="llvm-sequences-") as tmp:
        execute(Host([ebi, cxx, runtime, sanitize, tmp, *link], strict=True), Path(tmp))
