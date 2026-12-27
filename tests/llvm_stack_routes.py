"""Check per-call stack grants around waits, nested calls and process boundaries."""

import json
from pathlib import Path
import re
import sys

from llvm_frames import validate_frames
from llvm_host import Host, check

ebi, processes, *args = sys.argv[1:]
host = Host([ebi, *args], strict=True)
source = Path(__file__).resolve().with_suffix("")


def build(module, level):
    out = host.out / level / module
    host.run(host.ebi, "build", source / f"{module}.ebi", f"-{level}", "--emit-llvm", "-o", out)
    abi = json.loads((out / f"{module}.abi.json").read_bytes())
    ir = (out / f"{module}.before.ll").read_text()
    validate_frames(abi, ir)
    prefix = f"ebi_{len(module)}_{module}_"
    functions = dict(re.findall(r"^define [^\n]+@([-\w.]+)\([^\n]*\n(.*?)^}", ir, re.S | re.M))
    direct = re.compile(r"call i32 @" + prefix + r"([-\w.]+)\(")
    calls = {name.removeprefix(prefix): set(direct.findall(body))
             for name, body in functions.items()}
    gates = {"leaf_2", "pair_2"} if module == "routing" else {"leaf_2"}
    for symbol, body in functions.items():
        name = symbol.removeprefix(prefix)
        check(body.count("@ebi_rt_v1_sync_enter(") == body.count("@ebi_rt_v1_sync_leave(")
              == int(name in gates), name)
        if name in gates:
            check(calls[name] == {name + ".native", name + ".process"}, calls[name])
        pushes = [line for line in body.splitlines() if "@ebi_rt_v1_stack_push(" in line]
        for push in pushes:
            check((", ptr null)" in push) == (not name.endswith(".native")), (name, push))
    check(calls["relay_2"] == {"leaf_2"}, calls)
    choices = {row["symbol"].removeprefix(prefix): row for row in abi["stack_selection"]}
    for name in gates:
        choice = choices[name]
        check(choice["no_suspend"] and choice["strategy"] == "native-if-granted"
              and 0 < choice["machine_frame_bytes"] <= choice["native_frame_bytes"], choice)
    return abi, calls, choices, ir


def routing(level):
    abi, calls, choices, _ = build("routing", level)
    contract, = abi["stack_contracts"]
    check(contract["function"] == "sync" and contract["gc_heap_words"] == 0, contract)
    retained = choices["retained_2"]
    check(not retained["no_suspend"] and retained["strategy"] == "process"
          and retained["native_frame_bytes"] is None, retained)
    slot, = (s for s in abi["stack_sites"] if s["kind"] == "caller-reservation")
    check(slot["symbol"] == retained["symbol"] and slot["bytes"] == 2, slot)
    check(calls["middle_2"] == {"pair_2"} and calls["pair_2.process"] == {"relay_2"}
          and calls["pair_2.native"] == {"relay_2.nested"}
          and calls["relay_2.nested"] == {"leaf_2.native"}
          and calls["loop_3.owned"] == {"middle_2", "step_3"}
          and calls["step_3"] == {"loop_3.owned"}, calls)
    for name in ("before", "child", "parked", "retained", "sync"):
        check("middle_2" in calls[name + "_2.owned"], calls)
    for site in abi["yields"] + abi["receives"] + abi["invokes"]:
        name = site["callback"].removeprefix("ebi_7_routing_")
        expected = "loop_3.owned" if name.startswith("deferred_") else "middle_2"
        check(calls[name] == {expected}, (name, calls[name]))
        if "start" in site:
            check(calls[site["start"].removeprefix("ebi_7_routing_")] == {"child_2.owned"}, site)
    exe = host.out / level / "driver"
    host.link(exe, host.out / "driver.o", exe.parent / "routing" / "routing.o")
    host.run(exe, *(str(choices[name][key]) for key in ("native_frame_bytes", "work")
                    for name in ("leaf_2", "pair_2")))


def dispatch(level):
    abi, calls, _, ir = build("dispatch", level)
    starts = {s["start"]: s["target"] for s in abi["process_calls"]}
    actual = re.findall(r"call i32 @ebi_rt_v1_spawn\([^\n]+ptr @([-\w.]+)\)", ir)
    check(len(actual) == 2 and set(actual) == starts.keys(), actual)
    prefix = "ebi_8_dispatch_"
    check(set(starts.values()) == {prefix + "relay_2", prefix + "delayed_2"}, starts)
    for start, target in starts.items():
        check(calls[start.removeprefix(prefix)] == {target.removeprefix(prefix)}, start)
    exe = host.out / level / "spawn"
    host.link(exe, host.out / "spawn.o", exe.parent / "dispatch" / "dispatch.o", processes,
              flags=("-Wl,--wrap=ebi_rt_v1_sync_enter", "-Wl,--wrap=ebi_rt_v1_sync_leave",
                     "-Wl,--wrap=ebi_rt_v1_stack_push"))
    host.run(exe)


host.compile(source / "driver.cpp", host.out / "driver.o")
host.compile(source / "spawn.cpp", host.out / "spawn.o", "-I", source.parents[1] / "src/processes")
for opt in ("O0", "O1", "O2", "O3"):
    routing(opt)
    dispatch(opt)
print("PASS per-call stack grants, retained slots, recursive routes and spawned calls at O0–O3")
