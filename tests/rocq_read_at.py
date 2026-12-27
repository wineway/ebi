#!/usr/bin/env python3
"""RI6. Compare checked and public snapshot results under the native ABI."""

import argparse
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
fixture = Path(__file__).resolve().parent / "rocq" / "read_at.ebi"
work = host.out.resolve()
# Ordinary code and both native backends must run without the verified model.
os.environ["EBI_ROCQ"] = os.environ["EBI_ROCQCHK"] = str(work / "absent")


def audit(batch, level, checked):
    abi = json.loads((batch / "read_at.abi.json").read_bytes())
    check(abi["optimization"] == level and abi["atoms"]["bounds"] == 16, abi)
    functions = {item["function"]: item for item in abi["entries"]}
    read = functions["read_at:fetch/3"]
    check(read["visibility"] == ("test-hidden" if checked else "internal") and read["tagged"]
          and read["parameters"][0]["ownership"] == "borrowed"
          and read["payload"]["release"] == "ebi_rt_v1_release_binary", read)
    check(functions["read_at:run/3"]["visibility"] == "external", functions)
    check({"ebi_rt_v1_read", "ebi_rt_v1_write", "ebi_rt_v1_drop"} <= set(abi["runtime_imports"]),
          abi["runtime_imports"])
    ir = (batch / "read_at.before.ll").read_text()
    check(ir.count("call i32 @ebi_rt_v1_read(") == 1, "expected one snapshot operation")


def driver(checked, injected):
    obj = work / f"host-{int(checked)}-{int(injected)}.o"
    flags = ["-DEBI_CHECKED_PROBE"] if checked else []
    if injected:
        flags.append("-DEBI_RT_TESTING")
    host.compile(fixture.with_suffix(".cpp"), obj, *flags)
    return obj


drivers = {(c, f): driver(c, f) for c in (False, True) for f in (False, True)}
previous = None
for level in range(4):
    flag = f"-O{level}"
    groups = {}
    for checked in (False, True):
        batch = work / (("checked" if checked else "native") + flag)
        if checked:
            host.run(options.probe, fixture, batch, flag)
        else:
            host.run(host.ebi, "build", fixture, "--emit-llvm", flag, "-o", batch)
        audit(batch, level, checked)
        for injected, library in ((False, host), (True, faults)):
            output = work / (batch.name + ("-faults" if injected else "-runtime"))
            library.link(output, drivers[checked, injected], batch / "read_at.o")
            result = library.run(output)
            output.with_suffix(".txt").write_text(result)
            groups[checked, injected] = [tuple(map(int, row.split())) for row in result.splitlines()]
    reference = groups[True, True]
    check(len(reference) == 582 and {r[0] for r in reference} == {0, 1, 2, 3} and
          {r[4] for r in reference} == {0, 2, 7, 11, 16}, flag)
    for (checked, injected), observed in groups.items():
        check(observed == [r for r in reference if (checked or not r[0]) and
                           (injected or not r[3])], (flag, checked, injected))
    check(previous is None or previous == reference, flag)
    previous = reference
    print("PASS", flag, "582 snapshot checks with ownership, initialization and error paths")

# A well-typed call with two exchanged u64 arguments must fail the host
# comparison. The arguments deliberately have different values in the matrix.
source = fixture.read_text()
wrong = source.replace("read(B, Offset, Size)", "read(B, Size, Offset)")
check(source != wrong, source)
directory = work / "interchanged"
directory.mkdir(exist_ok=True)
mutant = directory / fixture.name
mutant.write_text(wrong)
host.run(host.ebi, "build", mutant, "-O3", "-o", directory / "out")
host.link(directory / "bad", drivers[False, False], directory / "out" / "read_at.o")
host.run(directory / "bad", error="read failed at line")
print("PASS host observed the wrong start and count")
