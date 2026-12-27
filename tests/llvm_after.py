#!/usr/bin/env python3
"""Check AOT try/after outcomes, caller-slot rollback, and cleanup on the owning fiber."""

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
SOURCE = ROOT / "tests" / "llvm_after" / "protected.ebi"
host = Host(sys.argv[1:], strict=True)
run, EBI, DEST = host.run, host.ebi, host.out
PREFIX = "ebi_9_protected_"
RESULTS = {"test_3": 2, "access_1": 1, "fail_1": 1, "during_2": 2, "holds_2": 2,
           "release_0": 4, "pending_2": 1, "nested_2": 1, "stages_2": 1, "chain_2": 1}
CASES = """caller access override short_stack short_heap during during_error during_other holds
           immediate immediate_after pending pending_error pending_replace pending_discard
           stages stages_error stages_kill chain chain_error chain_kill""".split()
COLUMNS = """mode receives suspensions resumes cancellations peak_bytes process_pushes native_pushes
             limit_failures slot_exit_reclaims allocations frees drops resource_exit_reclaims
             frame_peak frame_pushes frame_pops frame_exit_reclaims""".split()
WRAP = ["-Wl,--wrap=ebi_rt_v1_" + name for name in ("free", "drop", "stack_pop")]


def verify_abi(out, level):
    def read(kind):
        return json.loads((out / f"protected.{kind}.json").read_text())

    abi, allocation, opt = map(read, ("abi", "allocation", "opt"))
    check(abi["optimization"] == int(level[1]) and abi["resource_context"]
          and abi["mailbox_abi"] == "ebi-atom-receive-v1"
          and abi["stack_abi"] == "ebi-data-stack-v1", abi["abi"])
    for name, code in {"ok": 0, "badarith": 1, "match": 3, "not_owner": 8,
                       "resource_system_limit": 12, "waiting": 13}.items():
        check(abi["status"][name] == code, abi["status"])
    for key in ("stack_sites", "stack_selection", "operations"):
        check(abi[key] == allocation[key] == opt[key], (key, "report drift"))
    entries = {e["symbol"].removeprefix(PREFIX): e for e in abi["entries"]}
    check(set(entries) == set(RESULTS) | {"make_3"}, entries.keys())
    for name, width in RESULTS.items():
        entry = entries[name]
        check(entry["visibility"] == "external" and entry["payload"]["bytes"] == width and
              [arg["bytes"] for arg in entry["parameters"]] == [1] * int(name[-1]), entry)
    make = entries["make_3"]
    check(make["visibility"] == "internal" and make["payload"]["region"] == "caller stack"
          and make["payload"]["offsets"] == [0, 1] and make["payload"]["bytes"] == 2, make)

    # Each source receive can have several generated callbacks when normal
    # return and unwind take distinct paths through the same after block.
    expected = {
        ("during_2", ("ready", "end_now", "fault"), 1), ("holds_2", ("ready",), 1),
        ("pending_2", ("ready", "replace"), 1), ("stages_2", ("body",), 1),
        ("stages_2", ("cleanup",), 1), ("chain_2", ("inner",), 2),
        ("chain_2", ("outer",), 1),
    }
    ir = (out / "protected.before.ll").read_text()
    frame_sizes = validate_frames(abi, ir)
    functions = dict(re.findall(r"^define [^\n]+@([-\w.]+)(\(.*?^})", ir, re.M | re.S))
    reached = set()
    for plan in abi["receives"]:
        callback = plan["callback"]
        name = callback.split(".resume.")[0].removeprefix(PREFIX)
        reached.add((name, tuple(plan["patterns"]), plan["after_depth"]))
        check(callback in functions and plan["live_bytes"] > 0 and plan["cleanup_count"] > 0
              and "protected.ebi:" in plan["source"] and plan["timeout_ms"] is None, plan)
        check("@ebi_rt_v1_alloc(" not in functions[callback] and
              "@ebi_rt_v1_stack_push(" not in functions[callback], callback)
    check(reached == expected, reached)
    slots = {(site["symbol"].removeprefix(PREFIX), site["kind"]) for site in abi["stack_sites"]}
    check(slots == {("make_3", "caller-construction"), ("test_3", "caller-reservation"),
                    ("during_2", "temporary"), ("stages_2", "temporary")}, slots)
    for entry in abi["stack_selection"]:
        expected_strategy = "native-if-granted" if entry["symbol"] == PREFIX + "test_3" else "process"
        check(entry["strategy"] == expected_strategy, entry)
    after = Counter(op["function"].removeprefix(PREFIX) for op in abi["operations"]
                    if op["operation"] == "try/after")
    check(after == Counter({f: (2 if f in {"nested_2", "chain_2"} else 1)
                            for f in entries if f != "test_3"}), after)
    return abi, frame_sizes


def observations(text, frame_sizes):
    rows = []
    for line in text.splitlines():
        name, *values = line.split()
        check(len(values) == len(COLUMNS), line)
        row = dict(zip(COLUMNS, map(int, values)), case=name)
        check(row["suspensions"] == row["resumes"] + row["cancellations"]
              and row["allocations"] == row["frees"] + row["drops"] + row["resource_exit_reclaims"],
              row)
        # A single activation carries both the body and its nested after blocks.
        owner = {"short_stack": "during", "immediate": "during",
                 "immediate_after": "holds"}.get(name, name.split("_")[0])
        size = frame_sizes.get(PREFIX + owner + "_2", 0)
        check(row["frame_peak"] == size and row["frame_pushes"] == row["frame_pops"] == bool(size)
              and row["frame_exit_reclaims"] == row["cancellations"], row)
        if size:
            check(not row["native_pushes"], row)
        rows.append(row)
    check(Counter((r["case"], r["mode"]) for r in rows)
          == Counter((case, mode) for case in CASES for mode in (1, 2)), rows)
    return rows


def exercise(work, level):
    out = work / level
    run(EBI, "build", SOURCE, "--backend", "llvm", "-" + level, "--emit-llvm",
        "--allocation-report", "--opt-report", "-o", out)
    abi, frame_sizes = verify_abi(out, level)
    obj = out / "protected.o"
    traces = []
    for name, flags in (("direct", []), ("audit", WRAP)):
        exe = work / name
        host.link(exe, work / f"{name}.o", obj, flags=flags)
        traces.append(observations(run(exe, str(abi["atoms"]["ok"])), frame_sizes))
    check(traces[0] == traces[1], (level, "cleanup instrumentation changed execution"))
    return {"optimization": level, "compiler": abi["compiler"], "abi": abi["abi"],
            "object_sha256": hashlib.sha256(obj.read_bytes()).hexdigest(),
            "callbacks": len(abi["receives"]), "observed": traces[0]}


with TemporaryDirectory(prefix="after-", dir=DEST) as directory:
    work = Path(directory)
    for name, flags in (("direct", []), ("audit", ["-DEBI_AFTER_AUDIT"])):
        host.compile(SOURCE.with_name("driver.cpp"), work / f"{name}.o", *flags)
    results = [exercise(work, level) for level in ("O0", "O3")]
check(results[0]["observed"] == results[1]["observed"], "try/after observations differ by level")
report = {"schema": "ebi.native-after.v1", "source": str(SOURCE.relative_to(ROOT)),
          "source_sha256": hashlib.sha256(SOURCE.read_bytes()).hexdigest(), "results": results}
(DEST / "after.json").write_text(json.dumps(report, indent=2) + "\n")
print(f"PASS AOT try/after, slot rollback and fiber ownership, {len(CASES)} cases x 2 modes O0/O3")
