"""RI6 and RI7. Compare ordinary and checked calls that borrow a buffer for writing."""

import argparse
from itertools import product
import json
import os
from pathlib import Path

from llvm_host import Host, check


parser = argparse.ArgumentParser(allow_abbrev=False)
parser.add_argument("--probe", required=True)
parser.add_argument("--faults", required=True)
options, args = parser.parse_known_args()
host = Host(args, strict=True)
faults = Host([*args[:2], options.faults, *args[3:]], strict=True)
source = Path(__file__).resolve().parent / "rocq/write_mut.ebi"
work = host.out.resolve()
wrap = ("-Wl,--wrap=ebi_rt_v1_write", "-Wl,--wrap=ebi_rt_v1_drop")
columns = ("input fault capacity offset length calls write_status entry_status drops "
           "freezes snapshots copied_bytes charged_bytes live_handles")
os.environ["EBI_ROCQ"] = os.environ["EBI_ROCQCHK"] = str(work / "absent")


def compile_module(src, batch, checked, level):
    flag = f"-O{level}"
    if checked:
        host.run(options.probe, src, batch, flag)
    else:
        host.run(host.ebi, "build", src, flag, "--emit-llvm", "-o", batch)
    return batch / "write_mut.o"


def audit(batch, checked, level):
    abi = json.loads((batch / "write_mut.abi.json").read_bytes())
    profile = "ebi-checked-probe-v1" if checked else "ebi-test-v1"
    check(abi["abi"] == profile + "+resources-v1" and abi["optimization"] == level, batch)
    check(abi["atoms"]["bounds"] == 16 and abi["atoms"]["ok"] == 17, abi["atoms"])
    names = ("match", "resource_trap", "closed", "resource_enomem")
    check([abi["status"][name] for name in names] == [3, 7, 9, 11], abi["status"])
    entries = {e["function"]: e for e in abi["entries"]}
    put, run = entries["write_mut:put/3"], entries["write_mut:run/2"]
    check(put["visibility"] == ("test-hidden" if checked else "internal") and put["tagged"]
          and put["payload"]["type"] == "ok" and put["payload"]["bytes"] == 4
          and put["parameters"][0]["ownership"] == "borrowed"
          and put["parameters"][0]["type"] == "ebi:borrow_mut(ebi_mem:buffer())", put)
    check(run["visibility"] == "external" and not run["tagged"]
          and run["payload"]["release"] == "ebi_rt_v1_release_binary", run)
    events = [(e["function"], e["action"], e["origin"], e["value_id"]) for e in abi["ownership"]]
    check(events == [
        ("write_mut:put/3", "acquire", "argument 1", 1),
        ("write_mut:put/3", "write", "ebi_mem:write", 5),
        ("write_mut:run/2", "acquire", "ebi_mem:alloc", 14),
        ("write_mut:run/2", "write", "write_mut:put/3", 19),
        ("write_mut:run/2", "move", "ebi_mem:freeze", 23),
        ("write_mut:run/2", "drop", "exception", 10),
    ], events)
    write, = (e for e in abi["operations"] if e["operation"] == "ebi_mem:write")
    check(write["function"] == put["symbol"] and write["value_id"] == 4 and write["tail"]
          and write["source"].endswith("write_mut.ebi:6:5"), write)
    ir = (batch / "write_mut.before.ll").read_text()
    body = ir.split("@" + put["symbol"] + "(", 1)[1].split("\n}", 1)[0]
    check(body.count("call i32 @ebi_rt_v1_write(") == 1 and "@ebi_rt_v1_drop(" not in body
          and "@ebi_rt_v1_freeze(" not in body and not abi["updates"], batch)


def driver(checked, injected):
    obj = work / f"host-{int(checked)}-{int(injected)}.o"
    flags = ["-DEBI_CHECKED_PROBE"] if checked else []
    if injected:
        flags.append("-DEBI_RT_TESTING")
    host.compile(source.with_suffix(".cpp"), obj, *flags)
    return obj


def negative_controls():
    # The public caller ignores a normal bounds error. Only the checked
    # caller can distinguish a dishonest success on the same untouched bytes.
    original = source.read_text()
    write = "ebi_mem:write(B, Offset, Data)"
    check(original.count(write) == 1, write)
    for checked, name, replacement, reason in (
        (False, "shift", "ebi_mem:write(B, 1, Data)", "wrong write operands"),
        (True, "ignore", f"_ = {write}, ok", "wrong entry status"),
    ):
        batch = work / name
        batch.mkdir(exist_ok=True)
        mutant = batch / source.name
        mutant.write_text(original.replace(write, replacement))
        obj = compile_module(mutant, batch / "out", checked, 3)
        host.link(batch / "run", drivers[checked, False], obj, flags=wrap)
        host.run(batch / "run", error=reason)
    print("PASS detected a displaced write and a suppressed bounds result")


drivers = {(c, f): driver(c, f) for c, f in product((False, True), repeat=2)}
offsets = [*range(10), 1 << 63, (1 << 64) - 2, (1 << 64) - 1]
matrix = set(product(range(5), (0, 2, 3), offsets, range(10)))
matrix.update({(0, 1, 2, 3), (0, 5, 2, 3), (0, 4, 2, 3), (0, 4, 5, 1)})
previous = None
for level in range(4):
    traces = {}
    for checked in (False, True):
        batch = work / (("checked" if checked else "native") + f"-O{level}")
        obj = compile_module(source, batch, checked, level)
        audit(batch, checked, level)
        for injected, runtime in ((False, host), (True, faults)):
            exe = work / (batch.name + ("-faults" if injected else "-production"))
            runtime.link(exe, drivers[checked, injected], obj, flags=wrap)
            text = runtime.run(exe)
            exe.with_suffix(".txt").write_text(columns + "\n" + text)
            traces[checked, injected] = [tuple(map(int, row.split())) for row in text.splitlines()]

    reference = traces[True, True]
    check(len(reference) == len(matrix) and
          {(r[0], r[1], r[3], r[4]) for r in reference} == matrix, level)
    check({r[7] for r in reference} == {0, 3, 7, 11, 16}, level)
    for (checked, injected), rows in traces.items():
        check(rows == [r for r in reference if (checked or r[0] == 0) and
                       (injected or r[1] <= 1)], (level, checked, injected))
    check(previous is None or previous == reference, level)
    previous = reference
    print(f"PASS -O{level} compared {len(reference)} borrowed writes and owner exits")

negative_controls()
