"""Tail recursion after explicit yields must not retain earlier continuations."""

import json
from pathlib import Path
import sys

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


# Each of the three functions contains a yield. None proves that the
# recursive call itself is a direct transfer after returning to the host.
reject("bypass", "go(1) -> erlang:yield(), go(0);\n"
                 "go(N) when N > 1 -> go(N-1).")
reject("nontail", "go(N) when N > 0 -> erlang:yield(), X = go(N-1), X.")
reject("late", "go(N) when N > 0 -> try go(N-1) after erlang:yield() end.")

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
# A saved caller on every turn would cause unbounded continuation storage.
reject("retained", """go(N) when N > 0 -> erlang:yield(), step(N-1).
-spec step(u32()) -> byte().
step(N) -> X = go(N), X.""", "recursive yield requires a direct tail transfer")

host.compile(src / "driver.cpp", out / "driver.o")
reports = {}
for opt in ("O0", "O3"):
    dest = out / opt
    run(ebi, "build", src / "rounds.ebi", "--backend", "llvm", "-" + opt, "--emit-llvm",
        "--opt-report", "--allocation-report", "-o", dest)
    abi = json.loads((dest / "rounds.abi.json").read_text())
    tails = [i for i in abi["invokes"] if i["tail"]]
    assert {i["target"] for i in tails} == {f"ebi_6_rounds_{f}_3" for f in
                                           ("run", "rotate", "step", "next", "turn", "relay")}
    assert all(i["recursive"] == i["tail"] for i in abi["invokes"])
    assert len(tails) == 6 and all("callback" not in i for i in tails)
    assert sum(".yield." in i["function"] for i in tails) == 4
    assert len(abi["yields"]) == 5 and len(abi["receives"]) == 1
    assert len(abi["stack_selection"]) == 6
    for choice in abi["stack_selection"]:
        assert not choice["no_suspend"] and choice["strategy"] == "process", choice
        assert "yield/0" in choice["reason"], choice
    assert "ebi_rt_v1_sync_enter" not in abi["runtime_imports"]
    exe = out / ("run-" + opt)
    host.link(exe, out / "driver.o", dest / "rounds.o")
    keys = ("mode", "slot", "mutual", "rounds", "result", "saved_bytes", "timeouts",
            "resumes", "pushes", "peak")
    rows = [dict(zip(keys, map(int, row.split()), strict=True))
            for row in run(exe).splitlines()]
    assert len(rows) == 24
    for mode in (1, 2):
        for slot in (0, 1):
            for mutual in (0, 1):
                group = [r for r in rows
                         if (r["mode"], r["slot"], r["mutual"]) == (mode, slot, mutual)]
                assert {r["rounds"] for r in group} == {1, 10000, 100000}
                assert len({r["saved_bytes"] for r in group}) == 1
    reports[opt] = rows
assert reports["O0"] == reports["O3"]
(out / "reschedule.json").write_text(json.dumps(reports, indent=2) + "\n")
