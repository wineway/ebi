"""Recheck complete M01 captures offline. This does not issue new kernel evidence."""

import argparse
import json
from pathlib import Path
import re
import subprocess

from check import check_result, load_cases, require, sha


def read_capture(directory, cases):
    report = json.loads((directory / "report.json").read_text(encoding="utf-8"))
    require(report["prover"] == "rocq", f"{directory}: expected Rocq")
    require(re.fullmatch("[0-9a-f]{64}", report["compiler_sha256"]), "missing compiler digest")
    require(report["cache_modes"] == ["on", "off"], f"{directory}: incomplete cache coverage")
    require(report["cases"].keys() == cases.keys(), f"{directory}: incomplete M01 corpus")
    for case, row in cases.items():
        record = report["cases"][case]
        for cache in report["cache_modes"]:
            work = directory / f"{case}.{cache}"
            source = (work / (row["module"] + ".ebi")).read_bytes()
            model = (work / "Model.v").read_bytes()
            require(sha(source) == record["source_sha256"] == row["sha256"], f"{work}: Ebi input")
            require(sha(model) == record["model_sha256"], f"{work}: model bytes")
            result = subprocess.CompletedProcess([], record["exit"],
                                                (work / "stdout.txt").read_text(encoding="utf-8"),
                                                (work / "stderr.txt").read_text(encoding="utf-8"))
            evidence = check_result(case, row, result, model, cache)
            require(record["evidence"] == evidence, f"{work}: incorrect declaration map")
            require(record["goals"] == len(row["goals"]), f"{work}: obligation count")
            require(record["diagnostics"] == row.get("errors", []), f"{work}: diagnostics")
            value = work / "value.txt"
            require(value.is_file() == ("model" in row) == ("value" in record), f"{work}: model coverage")
            if "model" in row:
                require(value.read_text().strip() == row["model"] == record["value"], f"{work}: value")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--baseline", type=Path, help="optional previous Rocq capture")
    args = parser.parse_args()
    cases = load_cases()
    report = read_capture(args.capture, cases)
    print("PASS M01 Rocq, 54 cases × 2 cache modes, 92 obligations, 34 diagnostics, 7 values per mode")
    if args.baseline:
        baseline = read_capture(args.baseline, cases)
        require(baseline["cases"] == report["cases"], "verdict, evidence or exported model changed")
        print("PASS baseline evidence and 108 exported models")


if __name__ == "__main__":
    main()
