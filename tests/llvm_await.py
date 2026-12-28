#!/usr/bin/env python3
"""Verify nested LLVM waits, caller-owned slots, and resumed exception handling."""

from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_frames import validate_frames
from llvm_host import Host, check

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "tests" / "llvm_await"
host = Host(sys.argv[1:])
run, EBI, DEST = host.run, host.ebi, host.out
FIELDS = """mode quota peak_bytes process_pushes process_pops limit_failures exit_reclaims
            receives suspensions resumes cancellations saved_peak parked_peak frame_peak
            frame_pushes frame_pops frame_exit_reclaims""".split()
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


def callback_boundaries(work):
    source = work / "callbacks.ebi"
    out = work / "callbacks"

    def write(helper, caller, left="receive left -> X end", result="integer()"):
        source.write_text(f"""-module(callbacks).
-export([run/1]).
-spec left(byte()) -> byte().
left(X) -> {left}.
-spec right(byte()) -> byte().
right(X) -> receive right -> X end.
-spec invoke(fun((byte()) -> byte()), byte()) -> {result}.
invoke(F, X) -> {helper}.
-spec run(byte()) -> integer().
run(X) -> {caller}.
""")

    # A known reference is removed only in the private native instance.
    call = "invoke(fun left/1, X)"
    write("F(X)", call)
    command = [EBI, "build", source, "--no-inline", "--dump-runtime", "-o", out]
    runtime = run(*command)
    check("ref left -> callbacks:left/1" in runtime and " apply :: 0..255" in runtime, runtime)
    abi = json.loads((out / "callbacks.abi.json").read_text())
    validate_frames(abi)
    instance, = (e for e in abi["entries"] if e["function"] == "callbacks:invoke/2")
    check(instance["visibility"] == "internal" and len(instance["parameters"]) == 1, instance)
    check(any(e["function"] == instance["symbol"] and e["target"] == "ebi_9_callbacks_left_1"
              for e in abi["invokes"]), abi["invokes"])
    previous = {p.name: p.read_bytes() for p in out.iterdir() if p.is_file()}

    def unsupported(reason):
        diagnostic = run(*command, error=reason)
        check("E_LLVM_UNSUPPORTED" in diagnostic, diagnostic)
        check(previous == {p.name: p.read_bytes() for p in out.iterdir() if p.is_file()}, diagnostic)

    for helper, caller, reason in [
        ("F(X)", "F = case X of 0 -> fun left/1; _ -> fun right/1 end, invoke(F, X)",
         "cannot preserve a selected callback across suspension"),
        ("F(X)", "invoke(fun(_) -> left(X) end, X)", "cannot preserve a local callback across suspension"),
        ("1 + F(X)", call, "requires a complete statement"),
        ("A = F(X), G = F, A", call, "requires a complete statement"),
        ("F(X)", call + " + 1", "requires a complete statement"),
        ("{ok, B} = heap:zalloc(1), A = F(X), ebi_mem:free(B), A", call,
         "cannot preserve a specialized resource callback across suspension"),
    ]:
        write(helper, caller)
        unsupported(reason)

    # Include the specialized callback edge in the graph for one turn.
    # A yielding cycle can retain a caller or forward its destination.
    write("F(X)", call, f"{call}, receive left -> X end", "byte()")
    unsupported("recursive receive or yield requires a resumable dispatch loop")
    write("A = F(X), A", call, f"erlang:yield(), {call}", "byte()")
    run(*command)
    retained = json.loads((out / "callbacks.abi.json").read_text())
    validate_frames(retained)
    edges = [e for e in retained["invokes"] if e["recursive"]]
    check(len(edges) == 2 and sum(e["tail"] for e in edges) == 1, edges)
    saved, = [e for e in edges if not e["tail"]]
    check(saved["target"] == "ebi_9_callbacks_left_1" and saved["saved_bytes"] == 0, saved)
    write("F(X)", call, f"erlang:yield(), {call}", "byte()")
    run(*command)
    recursive = json.loads((out / "callbacks.abi.json").read_text())
    validate_frames(recursive)
    invokes = recursive["invokes"]
    edges = [e for e in invokes if e["recursive"]]
    check(len(edges) == 2 and all(e["tail"] for e in edges), invokes)


def symbol(name):
    return f"ebi_8_awaiting_{name}_2"


def audit(out, level):
    abi = json.loads((out / "awaiting.abi.json").read_text())
    check(abi["optimization"] == level and "ebi_rt_v1_invoke_frame" in abi["runtime_imports"]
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
    layouts = validate_frames(abi, ir)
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
        check(e["cleanup_count"] == count and e["live_bytes"] > 0, e)
    check(re.search(r"@ebi_rt_v1_stack_pop\([^\n]+\)\n[^\n]+musttail call i32 "
                    r"@ebi_8_awaiting_waiter_2\(ptr %out,", ir), "helper must pop before forwarding")
    return abi, layouts


def resident_sizes(frames):
    # Tail forwarding retires helper before waiter runs. A second receive
    # inside leaf uses the original frame. Sequential children do not overlap.
    def size(*names):
        return sum(frames[symbol(n)] for n in names)

    check(set(frames) == {symbol(name) for name in
                          ("outer", "waiter", "pair", "leaf", "middle", "hidden", "scalar",
                           "guarded", "chain", "twice", "closing")}, frames)
    point = size("outer", "waiter")
    scalar = size("scalar", "middle", "leaf")
    protected = size("guarded", "middle", "leaf")
    cleanup = size("closing", "leaf")
    before = size("chain", "leaf")
    after = size("chain", "waiter")
    # Each pair gives the maximum concurrent frame bytes and total activations.
    return {"deferred": (point, 2), "immediate": (point, 2), "exit": (point, 2),
            "pair": (size("pair", "waiter"), 2), "short_slot": (size("outer"), 1),
            "short_helper": (size("outer"), 1), "nested": (scalar, 3),
            "twice": (size("twice", "leaf"), 3), "throw": (scalar, 3),
            "public": (size("leaf"), 1), "private": (size("hidden"), 1),
            "normal": (protected, 3), "catch": (protected, 3), "after": (cleanup, 2),
            "preserve": (cleanup, 2), "override": (cleanup, 2),
            "short_resume": (before, 2), "chain": (max(before, after), 3)}


def exercise(work, level):
    out = DEST / f"O{level}"
    run(EBI, "build", SOURCE / "awaiting.ebi", "--backend", "llvm", f"-O{level}", "--emit-llvm",
        "--emit-asm", "--layout-report", "--allocation-report", "--opt-report", "-o", out)
    abi, frames = audit(out, level)
    obj = out / "awaiting.o"
    exe = work / f"driver-O{level}"
    host.link(exe, work / "driver.o", obj)
    sizes = resident_sizes(frames)
    rows = []
    for line in run(exe).splitlines():
        name, *numbers = line.split()
        check(len(numbers) == len(FIELDS), line)
        row = {"case": name, **dict(zip(FIELDS, map(int, numbers)))}
        peak, pushes = sizes[name]
        check(row["process_pushes"] == row["process_pops"] and row["saved_peak"] == 0
              and row["suspensions"] == row["resumes"] + row["cancellations"], row)
        check(row["frame_peak"] == peak and row["frame_pushes"] == row["frame_pops"] == pushes
              and row["frame_exit_reclaims"] == (2 if name == "exit" else 0)
              and row["parked_peak"] == (peak if row["suspensions"] else 0), (sizes[name], row))
        rows.append(row)
    check(Counter((r["case"], r["mode"]) for r in rows)
          == Counter((case, mode) for case in sizes for mode in (1, 2)), rows)
    return {"optimization": level, "compiler": abi["compiler"], "invokes": abi["invokes"],
            "object_sha256": hashlib.sha256(obj.read_bytes()).hexdigest(), "observed": rows}


(DEST / "await.json").unlink(missing_ok=True)
with TemporaryDirectory(dir=DEST, prefix="await-") as folder:
    work = Path(folder)
    rejected(work)
    callback_boundaries(work)
    host.compile(SOURCE / "driver.cpp", work / "driver.o")
    results = [exercise(work, level) for level in (0, 3)]
check(results[0]["observed"] == results[1]["observed"], "O0/O3 runtime counters disagree")
report = {"schema": "ebi.llvm-await.v1", "source": "tests/llvm_await/awaiting.ebi", "results": results}
(DEST / "await.json").write_text(json.dumps(report, indent=2) + "\n")
print("PASS nested LLVM waits, tail forwarding, re-suspension and protected calls at O0/O3")
