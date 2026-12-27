#!/usr/bin/env python3
"""Run terminal LLVM receives against the real process stack and mailbox."""

from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "tests" / "llvm_receive"
EXAMPLE = ROOT / "examples" / "stack"
host = Host(sys.argv[1:])
run, EBI, DEST = host.run, host.ebi, host.out
PREFIX = "ebi_6_parked_"
POINT_CALLERS = {"wait", "poll", "timed", "nested", "fault", "around", "late", "tail", "owned"}
PUBLIC = {**{f"{name}_2": (2, 1 if name == "fault" else 2) for name in POINT_CALLERS},
          "vector_1": (1, 1), "snapshot_0": (0, 16), "probe_0": (0, 1)}
CASES = {"migrate", "immediate", "timer", "nested", "baseline", "around", "fault", "free", "drop",
         "throw", "exit", "short_owner", "short", "short_inner", "short_resume", "tail", "vector",
         "snapshot"}
COUNTERS = """mode migrations sends receives timeouts suspensions resumes cancellations queued
              exit_discards peak_bytes process_pushes process_pops native_pushes native_pops
              limit_failures stack_exit_reclaims allocations releases explicit_frees implicit_drops
              resource_exit_reclaims copied_bytes snapshots quota process_peak native_peak
              process_allocations process_releases sync_entries sync_leaves sync_fallbacks
              last_fallback native_limit work_budget""".split()


def build(source, out, level, error=None):
    return run(EBI, "build", source, "--backend", "llvm", f"-O{level}", "--emit-llvm",
               "--emit-asm", "--layout-report", "--allocation-report", "--opt-report", "-o", out,
               error=error)


def artifacts(out):
    snapshot = {}
    for path in out.rglob("*"):
        if path.is_file():
            stat = path.stat()
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            snapshot[path.relative_to(out)] = (stat.st_ino, stat.st_mtime_ns, digest)
    return snapshot


def rejected(work, out, level):
    # Rebuild the same module into the example's output directory. Rejection
    # must preserve every published object, report and listing.
    previous = artifacts(out)
    check({Path("worker.o"), Path("worker.abi.json"), Path("worker.ll")} <= previous.keys(),
          previous)
    diagnostics = {}

    def reject(case, path, location, reason):
        error = build(path, out, level, error="E_LLVM_UNSUPPORTED")
        message = error.partition("E_LLVM_UNSUPPORTED: ")[2].strip()
        check(f"{path.name}:{location}: error: E_LLVM_UNSUPPORTED" in error
              and re.search(reason, message), (case, error))
        check(artifacts(out) == previous, f"{case} changed the last successful build")
        diagnostics[case] = message

    reject("borrow", SOURCE / "unsafe_view.ebi", "7:5", "cannot retain")
    needs_atom = "literal atoms without guards"
    cases = [
        ("guard", "5:13", "receive ready when X > Y -> X; cancel -> Y end.", needs_atom),
        ("variable", "5:13", "receive Msg -> X end.", needs_atom),
        ("dynamic_timeout", "5:30", "receive ready -> Y after X -> 0 end.", "literal timeout"),
        ("large_timeout", "5:30", "receive ready -> Y after 4294967296 -> X end.", "timeout outside"),
        ("recursive", "5:34", "receive ready -> X; again -> wait_sum(Y, X) end.", "recursive receive"),
        ("nonterminal", "5:9", "N = receive ready -> X; cancel -> Y end, N.",
         "receive requires a terminal position"),
    ]
    path = work / "worker.ebi"
    for case, location, body, reason in cases:
        path.write_text("-module(worker).\n-export([wait_sum/2]).\n"
                        "-spec wait_sum(byte(), byte()) -> byte().\n"
                        f"wait_sum(X, Y) ->\n    {body}\n")
        reject(case, path, location, reason)
    return diagnostics


def transfers(work, level):
    # Equal scalar ABIs allow a direct tail transfer to either visibility.
    source = work / "relay.ebi"
    source.write_text("""-module(relay).
-export([public/2, private/2, waiter/2]).
-spec public(byte(), byte()) -> byte().
public(X, Y) -> waiter(X, Y).
-spec private(byte(), byte()) -> byte().
private(X, Y) -> hidden(X, Y).
-spec waiter(byte(), byte()) -> byte().
waiter(X, Y) -> receive ready -> X; cancel -> Y end.
-spec hidden(byte(), byte()) -> byte().
hidden(X, Y) -> receive ready -> X; cancel -> Y end.
""")
    out = work / f"relay-O{level}"
    build(source, out, level)
    abi = json.loads((out / "relay.abi.json").read_text())
    names = {e["symbol"]: e["visibility"] for e in abi["entries"]}
    edges = abi["invokes"]
    expected = {"ebi_5_relay_public_2": "ebi_5_relay_waiter_2",
                "ebi_5_relay_private_2": "ebi_5_relay_hidden_2"}
    check(names["ebi_5_relay_waiter_2"] == "external" and names["ebi_5_relay_hidden_2"] == "internal",
          names)
    check(len(edges) == 2 and {e["function"]: e["target"] for e in edges} == expected
          and all(e["tail"] and not e["slot"] for e in edges), edges)
    return edges


def example(work, out, level):
    build(EXAMPLE / "worker.ebi", out, level)
    diagnostics = rejected(work, out, level)
    # Link the successfully published object only after all failed rebuilds.
    executable = work / f"worker-O{level}"
    host.link(executable, work / "main.o", out / "worker.o")
    rows = {}
    for line in run(executable).splitlines():
        match = re.fullmatch(r"(preemptive|nonpreemptive) result=(\d+) process=(\d+) "
                             r"native=(\d+) remaining=(\d+)", line)
        check(match and match[1] not in rows, line)
        mode = match[1]
        result, process, native, remaining = map(int, match.groups()[1:])
        # The process slot is mandatory. Either synchronous child may fall
        # back when the worker cannot grant a native interval.
        check(result == 6 and remaining == 0 and process >= 1 and process + native == 3
              and (mode == "nonpreemptive" or native == 0), line)
        rows[mode] = {"result": result, "process": process, "native": native, "remaining": remaining}
    check(rows.keys() == {"preemptive", "nonpreemptive"}, rows)
    return {"source": "examples/stack/worker.ebi", "observed": rows,
            "preserved_after_rejection": diagnostics}


def metadata(out, level):
    def load(name):
        return json.loads((out / f"parked.{name}.json").read_text())

    abi, layout, costs, opt = map(load, ("abi", "layout", "allocation", "opt"))
    check(abi["optimization"] == level and abi["mailbox_abi"] == "ebi-atom-receive-v1"
          and abi["stack_abi"] == "ebi-data-stack-v1" and abi["resource_context"], "ABI")
    status = {"ok": 0, "badarith": 1, "badarg": 2, "match": 3, "not_owner": 8, "closed": 9,
              "resource_system_limit": 12, "waiting": 13}
    check(status.items() <= abi["status"].items(), abi["status"])
    imports = {"ebi_rt_v1_" + name for name in ("receive", "stack_push", "stack_pop",
               "process_enter", "process_leave", "sync_enter", "sync_leave", "alloc", "free",
               "drop", "stack_read", "stack_write")}
    check(imports <= set(abi["runtime_imports"]), abi["runtime_imports"])
    check(abi["entries"] == layout["entries"], "entry layouts disagree")
    public = {e["symbol"]: ([p["bytes"] for p in e["parameters"]], e["payload"]["bytes"])
              for e in abi["entries"] if e["visibility"] == "external"}
    check(public == {PREFIX + key: ([1] * n, size) for key, (n, size) in PUBLIC.items()}, public)
    make, = (e for e in abi["entries"] if e["symbol"] == PREFIX + "make_point_2")
    payload = make["payload"]
    check(make["visibility"] == "internal" and payload["region"] == "caller stack"
          and payload["bytes"] == 2 and payload["alignment"] == 1 and payload["offsets"] == [0, 1],
          make)
    for key in ("stack_selection", "stack_sites"):
        check(abi[key] == layout[key] == costs[key] == opt[key], f"{key} report drift")
    sites = [(PREFIX + name + "_2", "caller-reservation", 2) for name in POINT_CALLERS]
    sites.extend([(PREFIX + "make_point_2", "caller-construction", 2),
                  (PREFIX + "synchronous_2", "temporary", 2),
                  (PREFIX + "snapshot_0", "temporary", 4), (PREFIX + "vector_1", "temporary", 4)])
    check(Counter((s["symbol"], s["kind"], s["bytes"]) for s in abi["stack_sites"])
          == Counter(sites), abi["stack_sites"])
    selections = {s["symbol"]: s for s in abi["stack_selection"]}
    check(set(selections) == {s for s, kind, _ in sites if kind != "caller-construction"},
          selections)
    child = selections.pop(PREFIX + "synchronous_2")
    check(child["strategy"] == "native-if-granted" and child["no_suspend"] and child["work"] > 0,
          child)
    for choice in selections.values():
        check(choice["strategy"] == "process" and not choice["no_suspend"]
              and choice["work"] is None and choice["reason"], choice)
    check("receive" in selections[PREFIX + "wait_2"]["reason"], selections)
    return abi


def continuations(out, abi):
    ir = (out / "parked.before.ll").read_text()
    functions = dict(re.findall(r"^define [^\n]+@([-\w.]+)(\(.*?^})", ir, re.M | re.S))
    plans = abi["receives"]
    callbacks = {p["callback"] for p in plans}
    expected = Counter(PREFIX + key for key in PUBLIC if key != "probe_0")
    expected[PREFIX + "nested_2"] += 1
    check(len(callbacks) == len(plans) and
          Counter(c.split(".resume.")[0] for c in callbacks) == expected, callbacks)
    check(ir.count("call i32 @ebi_rt_v1_receive(") == len(callbacks), "receive site count")
    for p in plans:
        callback = p["callback"]
        key = callback.split(".resume.")[0]
        timeout = {PREFIX + "poll_2": 0, PREFIX + "timed_2": 10}.get(key)
        check(p["timeout_ms"] == timeout and p["value_id"] > 0 and p["bindings"]
              and "parked.ebi:" in p["source"] and p["saved_bytes"] >= 8, p)
        check(p["cleanup_count"] == (2 if key == PREFIX + "owned_2" else 1), p)
        check(callback in functions and f"i64 {p['saved_bytes']}, ptr @{callback})" in ir, p)
        check("@ebi_rt_v1_stack_push(" not in functions[callback]
              and "@ebi_6_parked_make_point_2(" not in functions[callback], callback)

    # The pending state copies one pointer, never the tuple or the old result destination.
    wait = PREFIX + "wait_2"
    plan, = (p for p in plans if p["callback"].startswith(wait + ".resume."))
    check(plan["patterns"] == ["ready", "cancel"] and plan["saved_bytes"] == 8, plan)
    body, = (body for name, body in functions.items()
             if name.startswith(wait) and "@ebi_rt_v1_receive(" in body)
    slot = re.search(r"@ebi_rt_v1_stack_push\(ptr (%[-\w.]+), ptr %context, i64 2, i64 1, ptr null\)"
                     r".*?(%[-\w.]+) = load ptr, ptr \1,"
                     r".*?@ebi_6_parked_make_point_2\(ptr \2,.*?store ptr \2,"
                     r".*?@ebi_rt_v1_receive\(", body, re.S)
    check(slot and "ret i32 13" in body and "store ptr %out," not in body, body)
    resume = functions[plan["callback"]]
    check("load ptr," in resume and "load i8," in resume and "@ebi_rt_v1_stack_pop(" in resume,
          resume)


def observed(text):
    rows = []
    for line in text.splitlines():
        name, *numbers = line.split()
        check(len(numbers) == len(COUNTERS), line)
        row = {"case": name, **dict(zip(COUNTERS, map(int, numbers)))}
        check(row["suspensions"] == row["resumes"] + row["cancellations"]
              and row["migrations"] == row["resumes"]
              and row["sends"] == row["receives"] + row["queued"] + row["exit_discards"]
              and row["process_pushes"] == row["process_pops"]
              and row["native_pushes"] == row["native_pops"]
              and row["process_allocations"] == row["process_releases"]
              and row["sync_entries"] == row["sync_leaves"]
              and max(row["process_peak"], row["native_peak"]) <= row["peak_bytes"] <= row["quota"]
              and row["allocations"] == row["releases"], row)
        rows.append(row)
    check(Counter((r["case"], r["mode"]) for r in rows)
          == Counter((name, mode) for name in CASES for mode in (1, 2)), rows)
    return rows


def exercise(work, level):
    out = DEST / f"O{level}"
    build(SOURCE / "parked.ebi", out, level)
    abi = metadata(out, level)
    continuations(out, abi)
    obj = out / "parked.o"
    executable = work / f"driver-O{level}"
    host.link(executable, work / "driver.o", obj)
    raw = run(executable)
    (out / "counters.txt").write_text("case " + " ".join(COUNTERS) + "\n" + raw)
    return {"optimization": level, "compiler": abi["compiler"], "mailbox_abi": abi["mailbox_abi"],
            "object_sha256": hashlib.sha256(obj.read_bytes()).hexdigest(),
            "receives": abi["receives"], "stack_selection": abi["stack_selection"],
            "observed": observed(raw), "example": example(work, out / "example", level),
            "tail_transfers": transfers(work, level)}


(DEST / "receive.json").unlink(missing_ok=True)
with TemporaryDirectory(dir=DEST, prefix="receive-") as folder:
    work = Path(folder)
    for source in (SOURCE / "driver.cpp", EXAMPLE / "main.cpp"):
        host.compile(source, work / source.with_suffix(".o").name)
    results = [exercise(work, level) for level in (0, 3)]
check(results[0]["observed"] == results[1]["observed"], "O0/O3 runtime counters disagree")
report = {"schema": "ebi.llvm-receive.v1", "source": str(SOURCE.relative_to(ROOT) / "parked.ebi"),
          "source_sha256": hashlib.sha256((SOURCE / "parked.ebi").read_bytes()).hexdigest(),
          "host_compiler": run(host.cxx, "--version").splitlines()[0], "sanitizers": host.sanitizers,
          "runtime_sha256": hashlib.sha256(host.runtime.read_bytes()).hexdigest(),
          "results": results}
(DEST / "receive.json").write_text(json.dumps(report, indent=2) + "\n")
print("PASS LLVM receive, worker migration, cleanup, rejected rebuilds and stack example at O0/O3")
