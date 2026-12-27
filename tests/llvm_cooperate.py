"""Check two explicit yields and the final result through the native scheduler."""

import json
from pathlib import Path
import sys

from llvm_frames import validate_frames
from llvm_host import Host

host = Host(sys.argv[1:])
run, ebi, out = host.run, host.ebi, host.out
root = Path(__file__).resolve().parents[1]
source = root / "examples/stack/cooperate.ebi"

host.compile(source.with_suffix(".cpp"), out / "host.o")
for opt in ("O0", "O3"):
    generated = out / opt
    dump = run(ebi, "build", source, "--backend", "llvm", "--dump-runtime",
               "--allocation-report", "--opt-report", "--emit-llvm", "-" + opt, "-o", generated)
    assert dump.count(" yield v") == 2, dump
    abi, allocation, optimization = (
        json.loads((generated / f"cooperate.{name}.json").read_text())
        for name in ("abi", "allocation", "opt"))
    assert len(abi["yields"]) == 2 and not abi["receives"] and not abi["invokes"]
    validate_frames(abi, (generated / "cooperate.before.ll").read_text())
    assert not abi["stack_sites"]
    assert all(p["live_bytes"] == 0 and not p["slot_offsets"] and p["frame_bytes"] == 16
               for p in abi["yields"])
    assert abi["yields"] == allocation["yields"] == optimization["yields"]
    assert all("sync_enter" not in symbol for symbol in abi["runtime_imports"])
    executable = out / f"host-{opt}"
    host.link(executable, out / "host.o", generated / "cooperate.o")
    assert run(executable).strip() == "7"
