"""RI6. Compare native dynamic writes, checked transfers and injected failures."""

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
injected = Host([*args[:2], options.faults, *args[3:]], strict=True)
source = Path(__file__).resolve().parent / "rocq/write_at.ebi"
work = host.out.resolve()
wrap = ("-Wl,--wrap=ebi_rt_v1_write", "-Wl,--wrap=ebi_rt_v1_drop")
header = ("entry fault capacity offset length probe write_status entry_status "
          "drops freezes snapshots copied_bytes")
for tool in ("EBI_ROCQ", "EBI_ROCQCHK"):
    os.environ[tool] = str(work / "missing" / tool)
    check(not Path(os.environ[tool]).exists(), tool)


def check_abi(output, level, checked):
    abi = json.loads((output / "write_at.abi.json").read_bytes())
    expected = "ebi-checked-probe-v1" if checked else "ebi-test-v1"
    check(abi["abi"] == expected + "+resources-v1" and abi["optimization"] == level, output)
    entries = {e["function"]: e for e in abi["entries"]}
    owner = entries["write_at:set/3"]
    check(owner["visibility"] == ("test-hidden" if checked else "internal")
          and owner["parameters"][0]["ownership"] == "consumed"
          and owner["payload"]["ownership"] == "transferred", owner)
    for name, tagged in (("run/2", False), ("probe/3", True)):
        entry = entries["write_at:" + name]
        check(entry["visibility"] == "external" and entry["tagged"] == tagged, entry)
    check([abi["status"][key] for key in ("ok", "badarg", "match", "resource_trap")]
          == [0, 2, 3, 7] and abi["atoms"]["bounds"] == 18, abi["status"])
    update, = abi["updates"]
    operation, = update["operations"]
    write = update["write"]
    check(update["function"] == "write_at:set/3" and update["pending"]
          and write["offset_input"] == 2 and "offset" not in write and write["binary_input"] == 3
          and write["value_id"] == operation["value_id"] and write["operation"] == "ebi_rt_v1_write"
          and all(req == "not requested" for req in update["requirements"].values())
          and operation["operation"] == "ebi_mem:write"
          and operation["source"].endswith("write_at.ebi:6:10"), update)


def ordinary_vs_proof(batch):
    # Explicit proof requests need the prover. The existing native release
    # must survive both missing-tool diagnostics.
    def saved():
        return {p.relative_to(batch): p.read_bytes() for p in batch.rglob("*") if p.is_file()}

    before = saved()
    manifest = source.with_suffix(".memory")
    for action, flags in (("verify", ()), ("build", ("-o", batch, "--emit-rocq", batch / "Model.v"))):
        diagnostic = host.run(host.ebi, action, source, "--verify-memory", manifest, *flags,
                              error="E_ROCQ_TOOL")
        check(os.environ["EBI_ROCQ"] in diagnostic and saved() == before, diagnostic)
    print("PASS explicit proof requests failed without Rocq and preserved the native batch")


def negative_controls(driver):
    # Both programs still build. An in-bounds write to the wrong location
    # changes a byte. Discarding a failed write bypasses the match and drop.
    original = source.read_text()
    for name, old, new, expected in (
        ("shift", "write(B, Offset, Data)", "write(B, 1, Data)", "Unexpected byte"),
        ("ignore", "ok = ebi_mem:write(B, Offset", "_ = ebi_mem:write(B, Offset",
         "Unexpected entry status"),
    ):
        check(original.count(old) == 1, old)
        directory = work / name
        directory.mkdir(exist_ok=True)
        mutant = directory / source.name
        mutant.write_text(original.replace(old, new))
        target = directory / "build"
        host.run(host.ebi, "build", mutant, "-O3", "-o", target)
        executable = directory / "run"
        host.link(executable, driver, target / "write_at.o", flags=wrap)
        host.run(executable, "--sample", error=expected)
    print("PASS native observations detected a misplaced write and an unchecked failure")


# Compile each caller once. Only the test backend exposes set/3 to the host.
drivers = {}
for checked in (False, True):
    for faults, runtime in ((False, host), (True, injected)):
        flags = ["-DEBI_CHECKED_PROBE"] if checked else []
        if faults:
            flags.append("-DEBI_RT_TESTING")
        obj = work / f"driver-{int(checked)}-{int(faults)}.o"
        runtime.compile(source.with_suffix(".cpp"), obj, *flags)
        drivers[checked, faults] = obj

previous = None
for level in range(4):
    flag = f"-O{level}"
    traces = {}
    for checked in (False, True):
        output = work / (("checked" if checked else "native") + flag)
        if checked:
            host.run(options.probe, source, output, flag)
        else:
            host.run(host.ebi, "build", source, flag, "--emit-llvm", "-o", output)
        check_abi(output, level, checked)
        for faults, runtime in ((False, host), (True, injected)):
            executable = work / (output.name + ("-faults" if faults else "-production"))
            runtime.link(executable, drivers[checked, faults], output / "write_at.o", flags=wrap)
            text = runtime.run(executable)
            traces[checked, faults] = [tuple(map(int, row.split())) for row in text.splitlines()]
            executable.with_suffix(".txt").write_text(header + "\n" + text)

    # Public calls must agree between both backends. All unfaulted calls
    # must agree between the production library and the instrumented one.
    reference = traces[True, True]
    check({r[0] for r in reference} == {0, 1, 2} and {r[1] for r in reference} == set(range(7))
          and {r[7] for r in reference} == {0, 2, 3, 7, 18}, flag)
    for (checked, faults), rows in traces.items():
        check(rows == [r for r in reference if (checked or r[0] != 2) and (faults or not r[1])],
              (flag, checked, faults))
    check(previous is None or previous == reference, flag)
    previous = reference
    print(f"PASS {flag} compared {len(reference)} cases across native and checked entries")

ordinary_vs_proof(work / "native-O3")
negative_controls(drivers[False, False])
