#!/usr/bin/env python3
"""Check borrowed parser slices, also forcing relocation with the optional byte heap."""

import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
MODULE = ROOT / "benchmarks" / "ebi" / "bench_parse.ebi"
PROBE, CXX, RUNTIME, SANITIZE, DEST, *LINK = sys.argv[1:]
GC = os.environ.get("EBI_TEST_GC", "1").upper() in ("1", "ON", "TRUE", "YES")
SANITIZERS = (["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
              if SANITIZE.upper() in ("1", "ON", "TRUE", "YES") else [])


def run(*args):
    process = subprocess.run(args, capture_output=True, text=True, timeout=60)
    if process.returncode or process.stderr:
        raise RuntimeError(f"{args} exited {process.returncode}\n"
                           f"{process.stdout[-1500:]}\n{process.stderr[-3000:]}")
    return process.stdout


def exercise(work, level):
    out = work / level
    run(PROBE, MODULE, out, "-" + level)
    obj = out / "bench_parse.o"
    abi = json.loads((out / "bench_parse.abi.json").read_text())
    entry, = abi["entries"]
    borrowed, cap = entry["parameters"]
    result = entry["payload"]
    if not (abi["abi"] == "ebi-checked-probe-v1" and abi["optimization"] == int(level[1])
            and entry["function"] == "bench_parse:parse/2" and entry["visibility"] == "test-hidden"
            and entry["symbol"] == "ebi_11_bench_parse_parse_2" and entry["tagged"]
            and borrowed["passing"] == "pointer and count" and cap["bytes"] == 8
            and borrowed["type"] == result["type"] == "ebi:slice(ebi:u8())"
            and borrowed["stride"] == result["stride"] == 1 and result["bytes"] == 16):
        raise AssertionError(abi)
    reasons = [abi["atoms"][name] for name in ("header", "limit", "truncated")]
    if len(set(reasons)) != 3 or min(reasons) < 16:
        raise AssertionError(reasons)
    run(PROBE, MODULE, out, "-" + level, "--verify-only")
    executable = work / ("views-" + level)
    run(CXX, "-pthread", work / "driver.o", obj, RUNTIME, *SANITIZERS,
        *shlex.split(" ".join(LINK)), "-o", executable)
    counters = json.loads(run(executable, *map(str, reasons)))
    expected = {"successful_parses": 20, "calls": 26}
    if GC:
        expected.update(moves=46, pinned_skips=52, collections=124)
    if counters != expected:
        raise AssertionError(counters)
    return {"compiler": abi["compiler"], "optimization": level, "entry": entry["symbol"],
            "abi": abi["abi"], "object_sha256": hashlib.sha256(obj.read_bytes()).hexdigest(),
            "observed": counters}


destination = Path(DEST)
destination.mkdir(exist_ok=True, parents=True)
with TemporaryDirectory(prefix="checked-", dir=destination) as folder:
    work = Path(folder)
    flags = [] if GC else ["-DEBI_TEST_NO_GC=1"]
    run(CXX, "-std=c++20", "-O2", "-pthread", "-I", ROOT / "src" / "runtime", *SANITIZERS, *flags,
        "-c", ROOT / "tests" / "llvm_views.cpp", "-o", work / "driver.o")
    results = [exercise(work, level) for level in ("O0", "O3")]
report = {"schema": "ebi.native-views.v1", "gc": GC, "source": str(MODULE.relative_to(ROOT)),
          "source_sha256": hashlib.sha256(MODULE.read_bytes()).hexdigest(), "results": results}
(destination / "views.json").write_text(json.dumps(report, indent=2) + "\n")
mode = "registered roots, relocation and worker handoff" if GC else "direct borrowed slices"
print(f"PASS checked Ebi header parsing with {mode} at O0/O3")
