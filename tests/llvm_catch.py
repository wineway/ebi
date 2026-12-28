#!/usr/bin/env python3
"""D19 and C15. Recover from native stack and arithmetic failures across receive."""

from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_frames import validate_frames
from llvm_host import Host, check

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "tests" / "llvm_catch" / "recovery.ebi"
host = Host(sys.argv[1:], strict=True)
run, EBI, DEST = host.run, host.ebi, host.out
PREFIX = "ebi_8_recovery_"
CASES = """success before_write after_write slot_short retry_exact retry_short outer_short
           nested_success nested_catch handler_throws after_throws after_handler_throws
           masked_success skip_handler unmatched after_replaces_match
           once many long_success long_fault long_short
           body_success body_after_fails body_match body_divide body_slot_after body_slot_short
           guard_raise guard_queued guard_after guard_short guard_false guard_true
           select_first select_second select_miss select_handle select_queued select_after
           body_temp_short handler_fault handler_after_fails replace_fault cancel_handler queued
           stage_body stage_inner stage_fault stage_after""".split()
COLUMNS = """mode status value process_pushes native_pushes peak_bytes limit_failures
             exit_reclaims receives suspensions resumes cancellations
             frame_peak frame_pushes frame_pops frame_exit_reclaims""".split()
WRAP = ["-Wl,--wrap=ebi_rt_v1_stack_" + name for name in ("push", "pop")]


def verify_abi(out, level):
    def read(kind):
        return json.loads((out / f"recovery.{kind}.json").read_text())

    abi, allocation, opt = map(read, ("abi", "allocation", "opt"))
    check(abi["optimization"] == int(level[1]) and abi["resource_context"]
          and abi["mailbox_abi"] == "ebi-atom-receive-v1"
          and abi["stack_abi"] == "ebi-data-stack-v1", abi["abi"])
    for name, value in {"ok": 0, "badarith": 1, "match": 3, "not_owner": 8, "closed": 9,
                        "resource_system_limit": 12, "waiting": 13, "case_clause": -(2**31)}.items():
        check(abi["status"][name] == value, abi["status"])
    for key in ("stack_sites", "stack_selection", "operations"):
        check(abi[key] == allocation[key] == opt[key], (key, "report drift"))
    entries = {e["symbol"].removeprefix(PREFIX): e for e in abi["entries"]}
    local = {"make_4", "walk_4"}
    exported = {"recover_4", "parked_4", "layers_4", "nested_3", "masked_3", "chain_4"}
    check(set(entries) == local | exported, entries.keys())
    for name, entry in entries.items():
        args = [1] * int(name[-1])
        if name in {"chain_4", "walk_4"}:
            args[0] = 4
        check([p["bytes"] for p in entry["parameters"]] == args, entry)
        payload = entry["payload"]
        check(payload["bytes"] == (1 if name == "masked_3" else 2), entry)
        if name in local:
            check(entry["visibility"] == "internal" and payload["region"] == "caller stack"
                  and payload["offsets"] == [0, 1], entry)
        else:
            check(entry["visibility"] == "external", entry)
    selection = {e["symbol"].removeprefix(PREFIX): e for e in abi["stack_selection"]}
    for name in ("parked_4", "layers_4"):
        check(selection[name]["strategy"] == "process" and not selection[name]["no_suspend"],
              selection[name])
    for site in abi["stack_sites"]:
        check(site["bytes"] == 2 and site["alignment"] == 1, site)

    def operations(kind):
        return [(op["function"].removeprefix(PREFIX), op)
                for op in abi["operations"] if op["operation"] == kind]

    # Every protected prefix must survive both generated branches and resumes.
    reasons = ("system_limit", "badarith")
    catches = Counter((f, tuple(op["reasons"]), op["preserved_slots"])
                      for f, op in operations("try/catch"))
    check(catches == Counter([("recover_4", reasons, 1), ("chain_4", reasons, 1),
                              ("layers_4", ("badarith",), 1), ("layers_4", ("badarith",), 2),
                              ("parked_4", ("badarith", "{case_clause,_}", "system_limit"), 1),
                              ("nested_3", ("badarith",), 1),
                              ("nested_3", ("badarith",), 1), ("masked_3", ("system_limit",), 0),
                              ("masked_3", ("badarith",), 0)]), catches)
    after = Counter(f for f, _ in operations("try/after"))
    check(after == Counter(["make_4", "nested_3", "masked_3", "parked_4", "layers_4"]), after)
    check(any(f == "walk_4" and op["tail"] for f, op in operations("tail loop")), "missing loop")

    ir = (out / "recovery.before.ll").read_text()
    frame_sizes = validate_frames(abi, ir)
    functions = dict(re.findall(r"^define [^\n]+@([-\w.]+)(\(.*?^})", ir, re.M | re.S))
    reached = set()
    for plan in abi["receives"]:
        callback = plan["callback"]
        name = callback.split(".resume.")[0].removeprefix(PREFIX)
        check(callback in functions and plan["live_bytes"] > 0 and plan["timeout_ms"] is None, plan)
        patterns = tuple(plan["patterns"])
        reached.add((name, patterns, plan["cleanup_count"], plan["after_depth"]))
        if patterns[0] in {"retry", "quota", "matched"}:
            check("@ebi_rt_v1_stack_push(" not in functions[callback], callback)
    # Several error edges may lead to the same source handler.
    check(reached == {("parked_4", ("build", "divide", "guarded", "checked", "select", "mismatch"), 2, 2),
                      ("parked_4", ("matched",), 1, 1),
                      ("parked_4", ("retry", "again"), 1, 1), ("parked_4", ("quota",), 1, 1),
                      ("layers_4", ("stage",), 2, 3),
                      ("layers_4", ("inner_ok", "inner_fault"), 2, 2)}, reached)
    return abi, frame_sizes


def observations(text, frame_sizes):
    rows = []
    for line in text.splitlines():
        case, *numbers = line.split()
        check(len(numbers) == len(COLUMNS), line)
        row = dict(zip(COLUMNS, map(int, numbers)), case=case)
        check(row["suspensions"] == row["resumes"] + row["cancellations"], row)
        active = row["receives"] or row["suspensions"]
        owner = "layers_4" if case.startswith("stage_") else "parked_4"
        size = frame_sizes[PREFIX + owner] if active else 0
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
    build = subprocess.run([EBI, "build", SOURCE, "--backend", "llvm", "-" + level, "--emit-llvm",
                            "--allocation-report", "--opt-report", "-o", out],
                           capture_output=True, text=True, timeout=90)
    check(build.returncode == 0 and re.fullmatch(
        r".*recovery\.ebi:\d+:\d+: warning: W_NON_EXHAUSTIVE: non-exhaustive patterns in "
        r"recovery:parked/4, uncovered input \{0\}\n", build.stderr), build.stderr)
    abi, frame_sizes = verify_abi(out, level)
    obj = out / "recovery.o"
    traces = []
    for name, flags in (("direct", []), ("audit", WRAP)):
        exe = work / name
        host.link(exe, work / f"{name}.o", obj, flags=flags)
        traces.append(observations(run(exe), frame_sizes))
    check(traces[0] == traces[1], (level, "stack instrumentation changed execution"))
    return {"optimization": level, "compiler": abi["compiler"], "abi": abi["abi"],
            "object_sha256": hashlib.sha256(obj.read_bytes()).hexdigest(),
            "callbacks": len(abi["receives"]), "observed": traces[0]}


with TemporaryDirectory(prefix="catch-", dir=DEST) as directory:
    work = Path(directory)
    for name, flags in (("direct", []), ("audit", ["-DEBI_CATCH_AUDIT"])):
        host.compile(SOURCE.with_name("driver.cpp"), work / f"{name}.o", *flags)
    results = [exercise(work, f"O{level}") for level in range(4)]
for result in results[1:]:
    check(result["observed"] == results[0]["observed"], "catch observations differ by level")
report = {"schema": "ebi.native-catch.v1", "source": str(SOURCE.relative_to(ROOT)),
          "source_sha256": hashlib.sha256(SOURCE.read_bytes()).hexdigest(), "results": results}
(DEST / "catch.json").write_text(json.dumps(report, indent=2) + "\n")
print(f"PASS AOT try/catch, caller slots and fiber ownership, {len(CASES)} cases x 2 modes O0-O3")
