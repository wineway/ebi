"""Check nested native dispatch through two functions without stack slots."""

import json
from pathlib import Path
import re
import sys

from llvm_host import Host

host = Host(sys.argv[1:])
run, ebi, out = host.run, host.ebi, host.out
src = Path(__file__).resolve().with_suffix("")

host.compile(src / "driver.cpp", out / "driver.o")
profiles = {}
for opt in ("O0", "O3"):
    dest = out / opt
    run(ebi, "build", src / "layers.ebi", "--backend", "llvm", "-" + opt, "--emit-llvm",
        "--allocation-report", "--opt-report", "-o", dest)
    abi = json.loads((dest / "layers.abi.json").read_text())
    [contract] = abi["stack_contracts"]
    assert contract["function"] == "outer" and contract["gc_heap_words"] == 0
    selections = {p["symbol"].removeprefix("ebi_6_layers_"): p for p in abi["stack_selection"]}
    assert set(selections) == {"outer_2", "child_2"}
    assert all(p["strategy"] == "native-if-granted" for p in selections.values())
    before = (dest / "layers.before.ll").read_text()
    for parent, child in (("outer_2.native", "relay_2.nested"), ("relay_2.nested", "middle_2.nested"),
                          ("middle_2.nested", "child_2.native"), ("outer_2.process", "relay_2"),
                          ("relay_2", "middle_2"), ("middle_2", "child_2")):
        fn = re.search(rf"^define [^\n]+@ebi_6_layers_{re.escape(parent)}\(.*?^}}",
                       before, re.S | re.M)
        assert fn and f"@ebi_6_layers_{child}(" in fn.group(), (parent, child)
    args = [str(selections[s][k]) for k in ("native_frame_bytes", "work")
            for s in ("outer_2", "child_2")]
    exe = out / ("runner-" + opt)
    host.link(exe, out / "driver.o", dest / "layers.o", flags=["-Wl,--wrap=ebi_rt_v1_stack_push"])
    keys = ("mode", "quota", "native", "process", "fallbacks", "status")
    rows = [dict(zip(keys, map(int, line.split()), strict=True))
            for line in run(exe, *args).splitlines()]
    assert [row["status"] for row in rows] == [0] * 8 + [12, 12, 9, 9]
    profiles[opt] = {"selection": selections, "samples": rows}
assert profiles["O0"]["samples"] == profiles["O3"]["samples"]
(out / "layers.json").write_text(json.dumps(profiles, indent=2) + "\n")
