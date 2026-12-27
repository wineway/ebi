#!/usr/bin/env python3
"""R01. Observe self sends, callback specialization and actual mailbox delivery."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_frames import validate_frames
from llvm_host import Host, check

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "llvm_self_send"
host = Host(sys.argv[1:], strict=True)
driver = host.out / "driver.o"
host.compile(SOURCE / "driver.cpp", driver)
MODULES = {"sender": SOURCE / "sender.ebi", "mail_loop": SOURCE / "mail_loop.ebi",
           "plain_effect": HERE / "repair/cases/plain_effect.ebi"}


def audit(batch, module):
    abi = json.loads((batch / f"{module}.abi.json").read_bytes())
    check(abi["mailbox_abi"] == "ebi-atom-receive-v1" and abi["resource_context"], abi)
    check("ebi_rt_v1_send_atom" in abi["runtime_imports"], abi)
    ir = (batch / f"{module}.before.ll").read_text()
    frames = validate_frames(abi, ir)
    check(ir.count("call i32 @ebi_rt_v1_send_atom(") ==
          {"plain_effect": 2, "mail_loop": 4, "sender": 1}[module], module)
    if module == "sender":
        check(not frames and not abi["receives"] and not abi["invokes"], abi)
        check(not any(s.startswith("ebi_rt_v1_frame_") for s in abi["runtime_imports"]), abi)
        return
    check(all(not r["live_bytes"] and not r["slot_offsets"] for r in abi["receives"]), abi)
    entries = {e["symbol"]: e for e in abi["entries"]}
    public = {symbol for symbol, e in entries.items() if e["visibility"] == "external"}
    expected = ({"main"} if module == "plain_effect" else
                {"from_host", "from_second", "start", "switched", "marked"})
    check(public == {f"ebi_{len(module)}_{module}_{name}_0" for name in expected}, public)
    # Each body calls a single concrete target twice, even when the
    # suspension happens during the second application only.
    calls = [row for row in abi["invokes"] if not row["tail"]]
    first = [row for row in calls if row["function"] in entries]
    check(len(first) == (1 if module == "plain_effect" else 2), calls)
    check(len(calls) == 2 * len(first) and len({row["target"] for row in first}) == len(first),
          calls)
    for call in first:
        second, = (row for row in calls if row["function"] == call["callback"])
        check(call["target"] == second["target"] and call["value_id"] != second["value_id"],
              (call, second))
        # The first result survives the second application in its caller's frame.
        check(call["live_bytes"] == 0 and not call["slot_offsets"]
              and second["live_bytes"] == 16 and len(second["slot_offsets"]) == 1
              and second["slot_offsets"][0] + 16 <= second["frame_bytes"], (call, second))
    sizes = {frames[call["target"]] + call["frame_bytes"] for call in first}
    check(len(sizes) == 1, (module, sizes))
    return sizes.pop()


def run():
    for level in range(4):
        for inline in (True, False):
            flag = f"-O{level}"
            option = [] if inline else ["--no-inline"]
            out = host.out / f"O{level}{'' if inline else '-calls'}"
            objects = []
            sizes = set()
            for module, path in MODULES.items():
                batch = out / module
                host.run(host.ebi, "build", path, flag, *option, "--emit-llvm", "-o", batch)
                size = audit(batch, module)
                if size is not None:
                    sizes.add(size)
                objects.append(batch / f"{module}.o")
            program = out / "run"
            host.link(program, driver, *objects)
            result = host.run(program)
            size, = sizes
            check(result.splitlines() == [f"{mode} -1 1 3 1 -1 -3 14 12 4 {size}" for mode in (1, 2)],
                  (out, result))
            print("PASS", out.name, "ordered self sends, host messages, immediate and resumed calls")


def reject():
    template = "-module(bad).\n-export([run/0]).\n-spec run() -> integer().\nrun() -> "
    for body, reason in [
        ("A = msg, self() ! A, 1.", "native send requires a literal atom"),
        ("self() ! 42, 1.", "native send requires a literal atom"),
        ("self() ! 'a\\x{0}b', 1.", "native send requires a literal atom"),
        ("P = self(), P ! 42, 1.", "native send requires a literal atom"),
        ("self() ! 42, 1.\n-spec self() -> pid().\nself() -> erlang:self().",
         "native send requires a literal atom"),
    ]:
        with TemporaryDirectory(prefix="ebi-mail-") as directory:
            path = Path(directory) / "bad.ebi"
            path.write_text(template + body + "\n")
            error = host.run(host.ebi, "build", path, "-o", path.parent / "bad",
                             error="E_LLVM_UNSUPPORTED")
            check(reason in error and not list(path.parent.rglob("*.o")), error)
    print("PASS unsupported messages and destinations rejected before publication")


reject()
run()
