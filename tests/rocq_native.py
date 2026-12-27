"""M05/M08. Exercise LLVM release objects using both production and fault-injected runtimes."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host


CASES = Path(__file__).resolve().parent / "rocq"
EBI = Path(sys.argv[1]).resolve()
args = sys.argv[2:]
numeric_only = args[0] == "--numeric-only"
if numeric_only:
    args = args[1:]
cxx, production, testing, sanitize, *link_flags = args


def build(module, directory, *, memory, reject=False):
    command = [EBI, "build", module + ".ebi", "-O3", "-o", directory,
               "--prover", "rocq", "--emit-rocq", directory / "Model.v", "--dump-core"]
    if memory:
        command.extend(["--verify-memory", module + ".memory"])
    p = subprocess.run(command, cwd=work, text=True, capture_output=True, timeout=600)
    assert p.returncode == int(reject), (command, p.returncode, p.stderr[-2000:])
    assert "Sanitizer" not in p.stderr and "runtime error:" not in p.stderr, p.stderr
    if reject:
        assert "local_size_gap.ebi:6:10" in p.stderr and "E_MEMORY_PROOF" in p.stderr, p.stderr
        assert "verified memory" not in p.stdout
        return
    assert ("verified memory reserve-v1" in p.stdout) == memory, p.stdout
    assert ("EbiReserve.valid" in (directory / "Model.v").read_text()) == memory
    assert (directory / (module + ".o")).stat().st_size > 0
    abi = json.loads((directory / (module + ".abi.json")).read_text())
    assert abi["optimization"] == 3 and abi["entries"][0]["tagged"]
    assert abi["entries"][0]["symbol"] == f"ebi_{len(module)}_{module}_reserve_1"
    assert [(o["source"], o["value_id"]) for o in abi["operations"]
            if o["operation"] == "ebi_mem:alloc"] == [(module + ".ebi:6:10", 8)]
    assert [(o["action"], o["source"], o["value_id"], o["resource_id"]) for o in abi["ownership"]] == [
        ("acquire", module + ".ebi:6:10", 8, 1), ("drop", module + ".ebi:7:9", 10, 1)]
    return [str(abi["atoms"][name]) for name in ("enomem", "system_limit")]


def inventory(directory):
    return {p.relative_to(directory): p.read_bytes() for p in directory.rglob("*") if p.is_file()}


with TemporaryDirectory(prefix="ebi-reserve-native-") as directory:
    work = Path(directory)
    for name in ("local_size", "local_size_gap"):
        for ext in (".ebi", ".memory"):
            shutil.copy(CASES / (name + ext), work)
    release, control = work / "release", work / "control"
    atoms = build("local_size", release, memory=not numeric_only)
    atoms += build("local_size_gap", control, memory=False)
    if not numeric_only:
        before = inventory(release)
        build("local_size_gap", release, memory=True, reject=True)
        assert inventory(release) == before, "a failed memory proof changed the published release"
        print("PASS authenticated allocation and drop sites, LLVM rollback")
    for runtime, flags in ((production, []), (testing, ["-DEBI_RT_TESTING"])):
        host = Host([EBI, cxx, runtime, sanitize, work, *link_flags])
        host.compile(CASES / "reserve.cpp", work / "host.o", *flags)
        host.link(work / "reserve", work / "host.o", release / "local_size.o",
                  control / "local_size_gap.o")
        print(host.run(work / "reserve", *atoms).strip())
