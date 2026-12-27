#!/usr/bin/env python3
"""Verify nested LLVM waits, caller-owned slots, and resumed exception handling."""

from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "tests" / "llvm_await"
host = Host(sys.argv[1:])
run, EBI, DEST = host.run, host.ebi, host.out
FIELDS = """mode quota peak_bytes process_pushes process_pops limit_failures exit_reclaims
            receives suspensions resumes cancellations saved_peak""".split()
PUBLIC = {"outer": 4, "pair": 2, "leaf": 1, "scalar": 2, "twice": 2, "guarded": 2,
          "route": 1, "chain": 4, "closing": 2}


def rejected(work):
    source = work / "rejected.ebi"
    for arg, body, reason in [("byte()", "1 + leaf(X)", "requires a complete statement"),
                              ("binary()", "A = leaf(X), A + 1", "require numeric arguments")]:
        source.write_text(f"""-module(rejected).
-export([run/1]).
-spec run({arg}) -> 0..256.
run(X) -> {body}.
-spec leaf({arg}) -> byte().
leaf(X) -> receive ready -> 1 end.
""")
        diagnostic = run(EBI, "build", source, "--backend", "llvm", "-o", work / "bad", error=reason)
        check("E_LLVM_UNSUPPORTED" in diagnostic, diagnostic)
        check(not (work / "bad/rejected.o").exists(), body)


def symbol(name):
    return f"ebi_8_awaiting_{name}_2"


def audit(out, level):
    abi = json.loads((out / "awaiting.abi.json").read_text())
    check(abi["optimization"] == level and "ebi_rt_v1_invoke" in abi["runtime_imports"]
          and abi["status"]["waiting"] == 13, "wrong invoke ABI")
    entries = {e["symbol"]: e for e in abi["entries"]}
    public = {s: e["payload"]["bytes"] for s, e in entries.items() if e["visibility"] == "external"}
    check(public == {symbol(name): size for name, size in PUBLIC.items()}, public)
    for name in ("helper", "waiter"):
        slot = entries[symbol(name)]["payload"]
        check(slot["region"] == "caller stack" and slot["bytes"] == 2 and slot["offsets"] == [0, 1],
              slot)
    # Attribute each push to the code that executes it, including pushes
    # that occur for the first time in a completion callback.
    sites = abi["stack_sites"]
    for report in ("opt", "layout", "allocation"):
        data = json.loads((out / f"awaiting.{report}.json").read_text())
        check(sites == data["stack_sites"] and abi["stack_selection"] == data["stack_selection"],
              f"{report} stack report disagrees with ABI")
    pushes = {s["symbol"] for s in sites if s["kind"] in ("caller-reservation", "temporary")}
    choices = {s["symbol"]: s for s in abi["stack_selection"]}
    check(pushes == choices.keys() and any(s.startswith(symbol("chain") + ".complete.") for s in pushes),
          (pushes, choices))
    check(all(s["strategy"] == "process" and not s["no_suspend"] for s in choices.values()), choices)
    for name, kind in [("outer", "caller-reservation"), ("helper", "caller-forward"),
                       ("waiter", "caller-construction")]:
        check(any(s["symbol"].split(".")[0] == symbol(name) and s["kind"] == kind and s["bytes"] == 2
                  for s in sites), sites)

    ir = (out / "awaiting.before.ll").read_text()
    expected = [("outer", "helper"), ("helper", "waiter"), ("pair", "waiter"),
                ("scalar", "middle"), ("middle", "leaf"), ("twice", "leaf"), ("twice", "leaf"),
                ("route", "leaf"), ("route", "hidden"), ("guarded", "middle"),
                ("chain", "leaf"), ("chain", "waiter"), ("closing", "leaf"), ("closing", "leaf")]
    edges = abi["invokes"]
    check(Counter((e["function"].split(".")[0], e["target"]) for e in edges)
          == Counter((symbol(caller), symbol(target)) for caller, target in expected), edges)
    for e in edges:
        caller = e["function"].split(".")[0]
        check(e["tail"] == (caller in (symbol("helper"), symbol("route"))) and
              e["slot"] == (e["target"] in (symbol("helper"), symbol("waiter"))), e)
        if e["tail"]:
            check("callback" not in e and f"musttail call i32 @{e['target']}" in ir, e)
            continue
        count = {symbol("outer"): 2, symbol("pair"): 1, symbol("guarded"): 2,
                 symbol("chain"): 2 if e["slot"] else 0, symbol("closing"): 1}.get(caller, 0)
        check(e["cleanup_count"] == count and e["saved_bytes"] > 0, e)
        signature = f"i64 {e['saved_bytes']}, ptr @{e['start']}, ptr @{e['callback']})"
        check(signature in ir, e)
    check(re.search(r"@ebi_rt_v1_stack_pop\([^\n]+\)\n[^\n]+musttail call i32 "
                    r"@ebi_8_awaiting_waiter_2\(ptr %out,", ir), "helper must pop before forwarding")
    return abi


def saved_sizes(abi):
    # Sum only the currently waiting parents. Sequential calls and
    # nested receive arms replace their previous state when they suspend.
    def frames(caller, child):
        return [e["saved_bytes"] for e in abi["invokes"]
                if e["function"].split(".")[0] == symbol(caller) and e["target"] == symbol(child)]

    waits = {tuple(r["patterns"]): r["saved_bytes"] for r in abi["receives"]}
    waiter = waits["ready", "swap"]
    leaf = waits["take", "divide", "step"]
    nested = max(leaf, waits["finish",])
    point = max(frames("outer", "helper")) + waiter
    middle = max(frames("middle", "leaf"))
    scalar = max(frames("scalar", "middle")) + middle
    protected = max(frames("guarded", "middle")) + middle + leaf
    cleanup = frames("closing", "leaf")
    before = max(frames("chain", "leaf")) + leaf
    after = max(frames("chain", "waiter")) + waiter
    return {"deferred": point, "immediate": 0, "exit": point,
            "pair": max(frames("pair", "waiter")) + waiter,
            "short_slot": 0, "short_helper": 0, "nested": scalar + nested,
            "twice": max(frames("twice", "leaf")) + nested, "throw": scalar + leaf,
            "public": leaf, "private": waits["take",],
            "normal": protected, "catch": protected, "after": max(cleanup) + leaf,
            "preserve": min(cleanup) + leaf, "override": min(cleanup) + leaf,
            "short_resume": before, "chain": max(before, after)}


def exercise(work, level):
    out = DEST / f"O{level}"
    run(EBI, "build", SOURCE / "awaiting.ebi", "--backend", "llvm", f"-O{level}", "--emit-llvm",
        "--emit-asm", "--layout-report", "--allocation-report", "--opt-report", "-o", out)
    abi = audit(out, level)
    obj = out / "awaiting.o"
    exe = work / f"driver-O{level}"
    host.link(exe, work / "driver.o", obj)
    sizes = saved_sizes(abi)
    rows = []
    for line in run(exe).splitlines():
        name, *numbers = line.split()
        check(len(numbers) == len(FIELDS), line)
        row = {"case": name, **dict(zip(FIELDS, map(int, numbers)))}
        check(row["process_pushes"] == row["process_pops"] and row["saved_peak"] == sizes[name]
              and row["suspensions"] == row["resumes"] + row["cancellations"], (sizes, row))
        rows.append(row)
    check(Counter((r["case"], r["mode"]) for r in rows)
          == Counter((case, mode) for case in sizes for mode in (1, 2)), rows)
    return {"optimization": level, "compiler": abi["compiler"], "invokes": abi["invokes"],
            "object_sha256": hashlib.sha256(obj.read_bytes()).hexdigest(), "observed": rows}


(DEST / "await.json").unlink(missing_ok=True)
with TemporaryDirectory(dir=DEST, prefix="await-") as folder:
    work = Path(folder)
    rejected(work)
    host.compile(SOURCE / "driver.cpp", work / "driver.o")
    results = [exercise(work, level) for level in (0, 3)]
check(results[0]["observed"] == results[1]["observed"], "O0/O3 runtime counters disagree")
report = {"schema": "ebi.llvm-await.v1", "source": "tests/llvm_await/awaiting.ebi", "results": results}
(DEST / "await.json").write_text(json.dumps(report, indent=2) + "\n")
print("PASS nested LLVM waits, tail forwarding, re-suspension and protected calls at O0/O3")
