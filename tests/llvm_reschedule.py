"""Tail recursion after explicit yields must not retain earlier continuations."""

import json
from pathlib import Path
import sys

from llvm_frames import validate_frames
from llvm_host import Host

host = Host(sys.argv[1:])
run, ebi, out = host.run, host.ebi, host.out
src = Path(__file__).resolve().with_suffix("")


def reject(name, body, reason="recursive receive or yield requires a resumable dispatch loop"):
    path = out / (name + ".ebi")
    path.write_text(f"-module({name}).\n-export([go/1]).\n-spec go(u32()) -> byte().\n"
                    f"go(0) -> 0;\n{body}\n")
    run(ebi, "check", path)
    run(ebi, "build", path, "--backend", "llvm", "-o", out / name, error=reason)
    assert not (out / name / (name + ".o")).exists()


# Each function contains a yield. All three can recurse before resumption.
reject("bypass", "go(1) -> erlang:yield(), go(0);\n"
                 "go(N) when N > 1 -> go(N-1).")
reject("nontail", "go(N) when N > 0 -> X = go(N-1), erlang:yield(), X.")
reject("late", "go(N) when N > 0 -> try go(N-1) after erlang:yield() end.")
# The same cleanup runs after a successful yield and on its exception edge.
# Only the former path returned to the scheduler before reaching the call.
reject("exceptional", "go(N) when N > 0 -> try erlang:yield(), 1 after go(N-1) end.")

# A yield in the component is insufficient if a smaller cycle bypasses it.
reject("subcycle", """go(N) when N > 0 -> erlang:yield(), step(N-1).
-spec step(u32()) -> byte().
step(0) -> go(0);
step(N) when N > 0 -> relay(N-1).
-spec relay(u32()) -> byte().
relay(N) -> step(N).""")
reject("immediate", """go(N) when N > 0 -> step(N-1).
-spec step(u32()) -> byte().
step(N) -> receive after 0 -> go(N) end.""")
# A non-tail edge can also close a cycle of immediately ready calls.
reject("retained", """go(N) when N > 0 -> receive after 0 -> step(N-1) end.
-spec step(u32()) -> byte().
step(N) -> X = go(N), X.""")
# Retain only genuine non-tail callers. The narrow result cannot be
# forwarded by go/1 under its original tail transfer contract.
reject("widen", """go(N) when N > 0 -> erlang:yield(), narrow(N-1).
-spec narrow(u32()) -> 1..2.
narrow(N) -> _ = go(N), 1.""", "recursive waiting tail transfer requires a compatible result")

host.compile(src / "driver.cpp", out / "driver.o")
reports = {}
for opt in ("O0", "O1", "O2", "O3"):
    dest = out / opt
    run(ebi, "build", src / "rounds.ebi", "--backend", "llvm", "-" + opt, "--emit-llvm",
        "--opt-report", "--allocation-report", "-o", dest)
    abi = json.loads((dest / "rounds.abi.json").read_text())
    frames = validate_frames(abi, (dest / "rounds.before.ll").read_text())
    for kind in ("allocation", "opt"):
        report = json.loads((dest / f"rounds.{kind}.json").read_text())
        for key in ("yields", "receives", "invokes"):
            assert report[key] == abi[key], (kind, key)
    tails = [i for i in abi["invokes"] if i["tail"]]
    assert {i["target"] for i in tails} == {f"ebi_6_rounds_{f}_3" for f in
                                           ("run", "rotate", "step", "next", "turn", "relay")}
    assert all(i["recursive"] == i["tail"] for i in abi["invokes"])
    assert len(tails) == 6 and all("callback" not in i for i in tails)
    assert sum(".yield." in i["function"] for i in tails) == 4
    assert len(abi["yields"]) == 5 and len(abi["receives"]) == 1
    assert sorted(s["live_bytes"] for s in abi["yields"]) == [1, 12, 12, 12, 12]
    assert sorted(s["live_bytes"] for s in abi["invokes"] if not s["tail"]) == [1, 14, 14]
    assert abi["receives"][0]["live_bytes"] == 6
    assert len(abi["stack_selection"]) == 6
    for choice in abi["stack_selection"]:
        assert not choice["no_suspend"] and choice["strategy"] == "process", choice
        assert "yield/0" in choice["reason"], choice
    assert "ebi_rt_v1_sync_enter" not in abi["runtime_imports"]
    exe = out / ("run-" + opt)
    host.link(exe, out / "driver.o", dest / "rounds.o")
    keys = ("mode", "slot", "mutual", "rounds", "result", "saved_bytes", "timeouts",
            "resumes", "pushes", "peak", "parked_bytes", "frame_peak_bytes",
            "frame_pushes", "frame_pops", "frame_grows", "frame_allocations")
    rows = [dict(zip(keys, map(int, row.split()), strict=True))
            for row in run(exe).splitlines()]
    assert len(rows) == 24
    for mode in (1, 2):
        for slot in (0, 1):
            for mutual in (0, 1):
                group = [r for r in rows
                         if (r["mode"], r["slot"], r["mutual"]) == (mode, slot, mutual)]
                assert {r["rounds"] for r in group} == {1, 10000, 100000}
                child = (("run", "step"), ("rotate", "turn"))[slot][mutual]
                caller = ("slot", "pair")[mutual]
                parent = frames[f"ebi_6_rounds_{caller}_3"] if slot else 0
                turn = frames[f"ebi_6_rounds_{child}_3"]
                relay = frames["ebi_6_rounds_relay_3"] if slot and mutual else 0
                for row in group:
                    assert row["saved_bytes"] == 0 and row["parked_bytes"] == parent + turn, row
                    assert row["frame_peak_bytes"] == parent + max(turn, relay), row
                    # Count the final zero-round activation, the optional caller
                    # and one additional relay for every immediate timeout.
                    calls = row["rounds"] + 1 + slot + row["timeouts"]
                    assert row["frame_pushes"] == row["frame_pops"] == calls, row
                # At 100,000 turns the process still reuses its initial segment.
                assert len({r["frame_allocations"] for r in group}) == 1, group
    reports[opt] = rows
assert all(rows == reports["O0"] for rows in reports.values())
(out / "reschedule.json").write_text(json.dumps(reports, indent=2) + "\n")
