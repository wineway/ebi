#!/usr/bin/env python3
"""D17–D20 and D22. Exercise the caller-slot ABI with actual LLVM objects."""

from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory
from textwrap import dedent

from llvm_host import Host, check

SOURCE = Path(__file__).resolve().with_suffix("")
host = Host(sys.argv[1:])
run, EBI, DEST = host.run, host.ebi, host.out
PREFIX = "ebi_5_slots_"
CAPABILITY = "E_TARGET_CAPABILITY: llvm/linux-x86_64"
PUBLIC = {"chain_2", "by_case_3", "by_if_3", "spin_3", "exchange_3", "sum_3", "nested_2",
          "finish_3", "fault_3"}
CONSTRUCT = {"a_3", "b_3", "case_point_3", "if_point_3", "make_2", "rotate_3"}
FORWARD = {"a_3", "b_3", "case_point_3", "if_point_3", "construct_3", "forward_2",
           "protected_3", "reverse_2", "swap_3", "two_live_2"}
TEMPORARY = {"a_3", "construct_3", "protected_3", "swap_3"}
RESERVE = PUBLIC | {"two_live_2"}
LOOPS = {"spin_3", "exchange_3", "sum_3", "a_3", "swap_3"}
COUNTERS = """mode status value quota peak_bytes process_peak native_peak process_pushes
              process_pops native_pushes native_pops process_allocations process_releases
              sync_entries sync_leaves sync_fallbacks limit_failures""".split()


def rejected(work):
    previous = work / "previous"
    previous.mkdir()
    marker = previous / "marker"
    marker.write_text("previous build")

    def deny(name, body, at, detail, error=CAPABILITY):
        path = work / f"{name}.ebi"
        source = f"-module({name}).\n" + dedent(body).strip() + "\n"
        path.write_text(source)
        locations = []
        for marker_text in (at,) if isinstance(at, str) else at:
            pos = source.index(marker_text)
            line = source.count("\n", 0, pos) + 1
            column = pos - source.rfind("\n", 0, pos)
            locations.append(f"{path.name}:{line}:{column}: error: {error}")
        diagnostic = run(EBI, "build", path, "--backend", "llvm", "--emit-llvm",
                         "--allocation-report", "-o", previous, error=error)
        check(any(loc in diagnostic for loc in locations) and detail in diagnostic,
              (at, diagnostic))
        check(list(previous.iterdir()) == [marker] and marker.read_text() == "previous build",
              f"{name} changed published files")

    deny("mixed", """
        -spec make(boolean()) -> local({byte(),byte()}).
        make(F) -> case F of true -> stack:hint({1,2}); false -> {3,4} end.
    """, "make(F)", "mixed stack and non-stack")
    deny("overlap", """
        -spec make(boolean()) -> local({byte(),byte()}).
        make(F) ->
            A = stack:hint({1,2}),
            B = stack:hint({3,4}),
            case F of true -> A; false -> B end.
    """, "stack:hint({3,4})", "overlapping constructions")
    deny("late", """
        -spec use(local({byte(),byte()})) -> byte().
        use({X,_}) -> X.
        -spec run() -> byte().
        run() -> P = stack:hint({1,2}), use(P).
    """, "use(P)", "tail call would outlive")
    deny("incompatible", """
        -export([run/3]).
        -spec run(u32(),byte(),byte()) -> byte().
        run(N,X,Y) -> left(N,X,Y).
        -spec left(u32(),byte(),byte()) -> byte().
        left(0,X,_) -> X;
        left(N,X,Y) when N > 0 ->
            Temp = stack:hint({X,Y}),
            {A,B} = Temp,
            right(N-1,B,A,0).
        -spec right(u32(),byte(),byte(),byte()) -> byte().
        right(0,X,_,_) -> X;
        right(N,X,Y,_) when N > 0 -> left(N-1,Y,X).
    """, ("right(N-1,B,A,0)", "left(N-1,Y,X)"),
         "recursive tail transfer requires a compatible ABI", "E_LLVM_UNSUPPORTED")
    deny("layout", """
        -spec small() -> local({byte(),byte()}).
        small() -> stack:hint({1,2}).
        -spec large() -> local({u16(),u16()}).
        large() -> small().
    """, "small().", "different physical layout")
    deny("escape", """
        -spec run(byte(),byte()) -> {byte(),byte()}.
        run(X,Y) -> P = stack:hint({X,Y}), P.
    """, "P.", "escape.ebi:3:17: local value originates here", "E_LOCAL_ESCAPE")
    deny("hidden", """
        -spec run(byte()) -> {ok,{byte(),byte()}}.
        run(X) -> P = stack:hint({X,2}), {ok,P}.
    """, "{ok,P}", "hidden.ebi:3:15: local value originates here", "E_LOCAL_ESCAPE")
    deny("closure", """
        -spec run(byte()) -> fun(() -> byte()).
        run(X) -> P = stack:hint({X,2}), fun() -> {Y,_}=P, Y end.
    """, "P, Y end", "closure.ebi:3:15: local value originates here", "E_LOCAL_ESCAPE")

    def claim(name, body, requirement="zero_alloc"):
        deny(name, f"-{requirement}([test/1]).\n" + dedent(body),
             f"{requirement}([", f"cannot verify {requirement} for {name}:test/1")

    for flag in ("no_alloc", "no_gc", "native"):
        claim("require_" + flag, """
            -spec test(byte()) -> byte().
            test(X) -> P = stack:hint({X,1}), {A,_} = P, A.
        """, flag)
    claim("wait", """
        -spec test(byte()) -> byte().
        test(X) -> P = stack:hint({X,1}), receive ready -> {A,_} = P, A end.
    """)
    claim("helper", """
        -spec allocate(byte()) -> byte().
        allocate(X) -> {ok,H} = ebi_mem:alloc(1), ok = ebi_mem:free(H), X.
        -spec test(byte()) -> byte().
        test(X) -> P = stack:hint({X,1}), {A,_} = P, allocate(A).
    """)
    claim("indirect", """
        -spec id(byte()) -> byte().
        id(X) -> X.
        -spec invoke(fun((byte()) -> byte()),byte()) -> byte().
        invoke(F,X) -> F(X).
        -spec test(byte()) -> byte().
        test(X) -> P = stack:hint({X,1}), {A,_} = P, invoke(fun id/1, A).
    """)
    claim("ordinary", """
        -spec test(byte()) -> {byte(),byte()}.
        test(X) -> {X,X}.
        -spec unrelated(byte()) -> byte().
        unrelated(X) -> P = stack:hint({X,1}), {A,_} = P, A.
    """)


def metadata(out, level):
    reports = [json.loads((out / f"slots.{name}.json").read_text())
               for name in ("abi", "layout", "allocation", "opt")]
    abi = reports[0]
    check(abi["optimization"] == level and abi["stack_abi"] == "ebi-data-stack-v1"
          and abi["resource_context"], "stack ABI")
    check({"ok": 0, "badarith": 1, "resource_system_limit": 12}.items()
          <= abi["status"].items(), abi["status"])
    check(abi["entries"] == reports[1]["entries"], "layout disagreement")
    for key in ("stack_selection", "stack_sites"):
        check(all(d[key] == abi[key] for d in reports), key)
    entries = {s["symbol"].removeprefix(PREFIX): s for s in abi["entries"]}
    check(entries.keys() == PUBLIC | CONSTRUCT | FORWARD, entries.keys())
    for key, entry in entries.items():
        payload = entry["payload"]
        check(payload["bytes"] == 2 and entry["symbol"] == PREFIX + key
              and len(entry["parameters"]) == int(key[-1]), entry)
        if key in PUBLIC:
            check(entry["visibility"] == "external" and "region" not in payload, entry)
        else:
            check(entry["visibility"] == "internal" and payload["region"] == "caller stack"
                  and payload["alignment"] == 1 and payload["offsets"] == [0, 1], entry)

    # Each exception edge can carry a clone of an explicit finalizer. Compare
    # the identities of actual source sites, then count executions at runtime.
    sites = {}
    for s in abi["stack_sites"]:
        key = (s["symbol"], s["value_id"])
        check(s["bytes"] == 2 and s["alignment"] == 1 and s["value_id"] > 0
              and "slots.ebi:" in s["source"], s)
        if key in sites:
            check(sites[key] == s and s["kind"] == "temporary" and
                  key[0] in (PREFIX + "construct_3", PREFIX + "protected_3"), s)
        sites[key] = s
    expected = Counter((PREFIX + name, kind)
                       for kind, names in (("caller-construction", CONSTRUCT),
                                           ("caller-forward", FORWARD),
                                           ("caller-reservation", RESERVE),
                                           ("temporary", TEMPORARY))
                       for name in names)
    actual = Counter((s["symbol"], s["kind"]) for s in sites.values())
    check(actual == expected, (actual - expected, expected - actual))
    choices = {s["symbol"].removeprefix(PREFIX): s for s in abi["stack_selection"]}
    check(choices.keys() == RESERVE | TEMPORARY, choices.keys())
    for name, s in choices.items():
        if name in LOOPS:
            check(s["strategy"] == "process" and s["work"] is None and s["reason"], s)
        else:
            check(s["strategy"] == "native-if-granted" and s["work"] > 0 and s["no_suspend"], s)
    for op, names in (("tail loop", {"rotate_3", "swap_3"}),
                      ("forward caller slot", {"a_3", "b_3", "reverse_2"}),
                      ("try/after", {"protected_3", "construct_3"})):
        emitted = {r["function"].removeprefix(PREFIX) for r in abi["operations"]
                   if r["operation"] == op}
        check(emitted == names, (op, emitted))
    return abi


def machine_transfer(asm, caller, operation, callee):
    symbol = re.escape(caller)
    match = re.search(rf"^{symbol}:.*?^\s*\.size\s+{symbol},", asm, re.S | re.M)
    check(match and re.search(rf"\b{operation}q?\s+{re.escape(callee)}\b", match[0]),
          ("missing machine transfer", caller, operation, callee))


def code(out, level):
    ir = (out / "slots.before.ll").read_text()
    definitions = {key.removeprefix(PREFIX): body for key, body in
                   re.findall(r"^define [^\n]+@([-\w.]+)(\(.*?^})", ir, re.M | re.S)}
    check("llvm.memcpy" not in ir and "llvm.memmove" not in ir, "unexpected aggregate copy")
    for name in CONSTRUCT | FORWARD:
        variants = [b for key, b in definitions.items() if key.split(".")[0] == name
                    and b.startswith("(ptr %out, ptr %context,")]
        check(variants, ("no implementation", name))
        for body in variants:
            if name not in TEMPORARY | RESERVE:
                check("@ebi_rt_v1_stack_push(" not in body, ("redundant reservation", name))
            if name in CONSTRUCT:
                pointers = re.findall(r"(%[-\w.]+) = getelementptr [^\n]*\{ i8, i8 \}, ptr %out, "
                                      r"i32 0, i32 ([01])", body)
                writes = {field for address, field in pointers
                          if re.search(r"store i8 [^\n]+, ptr " + re.escape(address) + ",", body)}
                check(writes == {"0", "1"}, ("missing caller stores", name, writes))
            if name in FORWARD:
                callee = {"a_3": "b_3", "b_3": "a_3", "forward_2": "reverse_2",
                          "reverse_2": "make_2", "swap_3": "make_2"}.get(name, "forward_2")
                kind = "musttail call" if name in {"a_3", "b_3", "reverse_2"} else "call"
                call = f"{kind} i32 @{PREFIX}{callee}(ptr %out, ptr %context,"
                check(call in body, (name, call))
                if name == "a_3":
                    check(0 < body.find("@ebi_rt_v1_stack_pop(") < body.index(call),
                          "mutual tail transfer skipped cleanup")
                if name == "two_live_2":
                    check(f"@{PREFIX}make_2(ptr %stack.slot," in body, "lost nested temporary")
            if name in {"rotate_3", "swap_3"}:
                check(f"@{PREFIX}{name}(" not in body and body.count("br label %loop") >= 2,
                      ("self recursion was not lowered to a loop", name))
    if level == 0:
        asm = (out / "slots.s").read_text()
        # Retain every boundary in the unoptimized chain. At O3 LLVM can
        # inline the same functions, so compare their runtime counters.
        for caller, operation, callee in (
                ("chain_2.native", "call", "forward_2"),
                ("chain_2.process", "call", "forward_2"),
                ("forward_2", "call", "reverse_2"),
                ("reverse_2", "jmp", "make_2"),
                ("a_3", "jmp", "b_3"),
                ("b_3", "jmp", "a_3")):
            machine_transfer(asm, PREFIX + caller, operation, PREFIX + callee)


def scalar_code(out, level):
    prefix = "ebi_6_scalar_"
    abi = json.loads((out / "scalar.abi.json").read_text())
    loops = {prefix + name for name in ("left_3", "right_3")}
    entry = prefix + "run_3"
    check({e["symbol"] for e in abi["entries"]} == loops | {entry}, abi["entries"])
    for e in abi["entries"]:
        payload = e["payload"]
        check((e["visibility"] == "external") == (e["symbol"] == entry)
              and [p["bytes"] for p in e["parameters"]] == [4, 1, 1]
              and payload["bytes"] == 2 and "region" not in payload, e)
    check(Counter((s["symbol"], s["kind"], s["bytes"]) for s in abi["stack_sites"])
          == Counter((name, "temporary", 2) for name in loops), abi["stack_sites"])
    check({s["symbol"] for s in abi["stack_selection"] if s["strategy"] == "process"
           and s["work"] is None} == loops, abi["stack_selection"])
    transfers = [op for op in abi["operations"] if op["operation"] == "forward scalar result"]
    check({op["function"] for op in transfers if op["tail"]} == loops | {entry}, transfers)
    ir = (out / "scalar.before.ll").read_text()
    asm = (out / "scalar.s").read_text()
    bodies = dict(re.findall(r"^define [^\n]+@([-\w.]+)(\(.*?^})", ir, re.M | re.S))
    for caller, callee in (("left_3", "right_3"), ("right_3", "left_3"),
                           ("run_3.owned", "left_3")):
        body = bodies[prefix + caller]
        call = re.search(rf"(%[-\w.]+) = musttail call i32 @{prefix}{callee}"
                         r"\(ptr %out, ptr %context, i32 [^\n]+\)\n\s*ret i32 \1\b", body)
        check(call, ("missing direct scalar transfer", caller, callee))
        if prefix + caller in loops:
            last_block = body[:call.start()].rsplit("\n\n", 1)[-1]
            check("@ebi_rt_v1_stack_pop(" in last_block, ("missing pre-transfer cleanup", caller))
        if level == 0:
            machine_transfer(asm, prefix + caller, "jmp", prefix + callee)
    return transfers


def contracts(out, module):
    text = (SOURCE / f"{module}.ebi").read_text()
    annotated = [line for line in text.splitlines(keepends=True)
                 if line.startswith(("-zero_alloc(", "-check("))]
    original = (SOURCE.with_name("llvm_stack") / f"{module}.ebi").read_text()
    check(len(annotated) == 1 and text.replace(annotated[0], "") == original, module)
    names = {"make_point", "sum_coords"} if module == "points" else {"wide"}
    location = "2:2" if module == "points" else "3:17"
    abi, costs = [json.loads((out / f"{module}.{kind}.json").read_text())
                  for kind in ("abi", "allocation")]
    claims = abi["stack_contracts"]
    check(claims == costs["stack_contracts"] and len(claims) == len(names)
          and {c["function"] for c in claims} == names, claims)
    for c in claims:
        symbol = f"ebi_{len(module)}_{module}_{c['function']}_2"
        check(c["module"] == module and c["arity"] == 2 and c["symbol"] == symbol
              and c["source"].endswith(f"{module}.ebi:{location}")
              and c["requirement"] == "zero_alloc" and c["gc_heap_words"] == 0
              and c["native_allocations"] is None and c["native_allocation_bytes"] is None
              and c["evidence"] == "LLVM IR before/after and x86-64 ELF", c)
    return claims


def observed(raw):
    straight, flipped, sentinel = 17 * 256 + 201, 201 * 256 + 17, 0xa55a
    # Each entry specifies status, result, quota, successful reservations and peak bytes.
    expected = {}
    for name in ("chain", "case0", "if1"):
        expected[name] = (0, flipped, 2, 1, 2)
    for name in ("case1", "if0"):
        expected[name] = (0, straight, 2, 1, 2)
    for name in ("nested", "finish", "fault"):
        expected[name] = (0, flipped, 4, 2, 4)
        expected[name + "_error"] = (1, sentinel, 4, 2, 4)
    for name in ("nested_limit", "finish_limit", "fault_override", "exchange_limit"):
        expected[name] = (12, sentinel, 3, 1, 2)
    expected["short"] = (12, sentinel, 1, 0, 0)
    expected["scalar_limit"] = (12, sentinel, 1, 0, 0)
    expected["scalar0"] = (0, straight, 2, 0, 0)
    expected["recover"] = (0, flipped, 6, 4, 6)
    expected["wide"] = (0, 1, 2, 1, 2)
    expected["points"] = (0, 218, 2, 1, 2)
    for n in (1, 10_000, 100_000, 1_000_000):
        result = flipped if n % 2 else straight
        expected[f"spin{n}"] = (0, result, 2, 1, 2)
        expected[f"exchange{n}"] = (0, result, 4, n + 1, 4)
        expected[f"mutual{n}"] = (0, result, 4, (n + 1) // 2 + 1, 4)
        expected[f"scalar{n}"] = (0, 201 * 256 + (255 - 17) if n % 2 else straight, 2, n, 2)

    rows = []
    for line in raw.splitlines():
        name, *values = line.split()
        check(name in expected and len(values) == len(COUNTERS), line)
        row = {"case": name, **dict(zip(COUNTERS, map(int, values)))}
        status, result, quota, pushes, peak = expected[name]
        recursive = name.startswith(("spin", "exchange", "mutual", "scalar"))
        granted = row["mode"] == 2 and not recursive
        outer = int(name == "recover")
        process = outer if granted else pushes
        native = pushes - process
        check(row["status"] == status and row["value"] == result and row["quota"] == quota
              and row["limit_failures"] == int(status == 12) and row["peak_bytes"] == peak
              and row["process_peak"] == (2 * outer if granted else peak)
              and row["native_peak"] == (peak - 2 * outer if granted else 0)
              and row["process_pushes"] == row["process_pops"] == process
              and row["native_pushes"] == row["native_pops"] == native
              and row["process_allocations"] == row["process_releases"]
              and row["sync_entries"] == row["sync_leaves"]
              and bool(row["sync_entries"]) == granted
              and bool(row["sync_fallbacks"]) == (not granted and not recursive), row)
        rows.append(row)
    check(Counter((r["case"], r["mode"]) for r in rows)
          == Counter((name, mode) for name in expected for mode in (1, 2)), rows)
    return rows


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def exercise(work, level):
    out = DEST / f"O{level}"
    objects, checked = [], []
    for name in ("slots", "scalar", "points", "wide"):
        folder = out / name
        run(EBI, "build", SOURCE / f"{name}.ebi", "--backend", "llvm", f"-O{level}",
            "--emit-llvm", "--emit-asm", "--layout-report", "--allocation-report",
            "--opt-report", "-o", folder)
        objects.append(folder / f"{name}.o")
        if name == "slots":
            abi = metadata(folder, level)
            code(folder, level)
        elif name == "scalar":
            scalar = scalar_code(folder, level)
        else:
            checked.extend(contracts(folder, name))
    exe = work / f"driver-O{level}"
    host.link(exe, work / "driver.o", *objects)
    raw = run(exe)
    (out / "counters.txt").write_text("case " + " ".join(COUNTERS) + "\n" + raw)
    return {"optimization": level, "compiler": abi["compiler"], "stack_abi": abi["stack_abi"],
            "object_sha256": {p.name: digest(p) for p in objects}, "contracts": checked,
            "stack_sites": abi["stack_sites"], "scalar_transfers": scalar,
            "observed": observed(raw)}


def main():
    report = DEST / "slots.json"
    report.unlink(missing_ok=True)
    with TemporaryDirectory(dir=DEST, prefix="slots-") as folder:
        work = Path(folder)
        rejected(work)
        host.compile(SOURCE / "driver.cpp", work / "driver.o")
        results = [exercise(work, level) for level in range(4)]
    check(all(r["observed"] == results[0]["observed"] for r in results[1:]),
          "stack counters disagree across optimization levels")
    data = {"schema": "ebi.llvm-slots.v1", "results": results,
            "source_sha256": {p.name: digest(p) for p in sorted(SOURCE.glob("*.ebi"))}}
    report.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")
    print("checked caller slots, stack cleanup, zero_alloc and 1000000 tail transfers")


if __name__ == "__main__":
    main()
