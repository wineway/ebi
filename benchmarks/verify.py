#!/usr/bin/env python3
"""Reproduce the V1.1 C++ semantic controls. No Ebi timing is inferred."""

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
from collections import Counter
from pathlib import Path
from tempfile import TemporaryDirectory

from vectors import SEED, Work, check_math, generate, order_batch

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "reference.cpp"
FLAGS = ["-std=c++20", "-O3", "-fno-fast-math", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror"]
COUNTS = {"layout": 1, "order": 38, "sum": 39, "dot": 289, "parse": 12}
# Frozen independently of the generator. Changing cases requires a protocol revision.
HASHES = {
    "input.txt": "5769efc433f73d6979f2bb94db2572d6da9a6bbaa2321cdce5afa8f23a10487a",
    "expected.txt": "022b4030ac926abfab399f05d7ccc56b2271f7eef41b65580db91920d3f3fc4e",
    "names.txt": "9d9bf898935364529c6836786b464cb3c94d29d309ab96fbc1efc979739b1604",
}
INVALID = [
    "order 18446744073709551616 1 1 1 1", "order 0 18446744073709551616 1 1 1",
    "order 0 1 4294967296 1 1", "order 0 1 1 65536 1", "order 0 1 1 1 256",
    "order 0 1 1 1 -1", "sum 1 4294967296", "sum 1", "sum 0 1",
    "dot 1 1 0", "parse 0 1 256", "unknown",
]


def digest(data):
    return hashlib.sha256(data).hexdigest()


def serialize(rows):
    return "".join(row + "\n" for row in rows).encode("ascii")


def match(cases, actual, expected, kind):
    """Reject extra, missing, misshapen or mismatched lines, including the last LF."""
    observed = actual.splitlines(keepends=True)
    if len(observed) != len(cases):
        raise ValueError(f"{kind}: got {len(observed)} rows, want {len(cases)}")
    for i, (case, got, want) in enumerate(zip(cases, observed, expected, strict=True), 1):
        if got != (want + "\n").encode("ascii"):
            raise ValueError(f"{kind} row {i} {case.name}: {got[:100]!r}, want {want}")


def source_map():
    src = SOURCE.read_text(encoding="utf8").splitlines()
    symbols = {"layout": "struct Order", "order": "Wide price_of(", "batch": "Wide batch(",
               "sum": "uint64_t sum32(", "dot": "Dot dot(", "parse": "Frame parse("}
    locations = {}
    for op, symbol in symbols.items():
        lines = [i for i, line in enumerate(src, 1) if symbol in line]
        if len(lines) != 1:
            raise ValueError(f"expected one definition of {symbol} in reference.cpp")
        locations[op] = f"reference.cpp:{lines[0]}"
    return locations


def describe(case):
    unit, count = case.denominator()
    path = case.expected.partition(" ")[0] if case.expected[0].isalpha() else "ok"
    if path == "badarith":
        path += ".product" if case.work.multiplies > case.work.additions else ".accumulator"
    result = {"case": case.name, "operation": case.op, "path": path,
              "unit": unit, "denominator": count,
              "expected": case.expected, "actual": None, "expected_work": case.work._asdict(),
              "observed_work": None}
    if case.op == "sum" and unit == "element":
        result["input_bytes"] = 4 * count
    return result


def generate_fixtures(report, emit):
    cases = list(generate())
    if Counter(c.op for c in cases) != COUNTS or len({c.name for c in cases}) != len(cases):
        raise ValueError("incomplete or duplicate review cases")
    data = {"input.txt": serialize(c.line for c in cases),
            "names.txt": serialize(c.name for c in cases),
            "expected.txt": serialize(c.expected for c in cases)}
    for name, content in data.items():
        if digest(content) != HASHES[name]:
            raise ValueError(f"{name} does not match the pinned review corpus")
    batch = order_batch(cases)
    if batch.expected != "41329693245 1679081825437976895":
        raise ValueError("order batch checksum changed")
    report.update(seed=SEED, counts=COUNTS, sha256=HASHES, sum_length_bound=check_math(),
                  cases=[describe(c) for c in cases], batch=describe(batch))
    if emit:
        emit.mkdir(parents=True)
        for name, content in data.items():
            (emit / name).write_bytes(content)
        (emit / "batch.txt").write_bytes(serialize([batch.line]))
    print("Pinned fixtures:", ", ".join(f"{op}={size}" for op, size in COUNTS.items()))
    print(f"u32 length bound {report['sum_length_bound']}, input SHA-256 {HASHES['input.txt']}")
    return cases + [batch]


def run(cmd, data=None, *, success=True):
    p = subprocess.run(cmd, input=data, capture_output=True, timeout=30)
    if success and p.returncode:
        raise ValueError(f"{cmd[0]} exited {p.returncode}: {p.stderr.decode(errors='replace')[:1200]}")
    return p


def verify(cases, report, compiler, tmp, emit):
    if (platform.system(), platform.machine()) != ("Linux", "x86_64"):
        raise ValueError("layout64 needs Linux x86-64 System V, use --fixtures-only for data")
    cxx = shutil.which(compiler)
    if not cxx:
        raise ValueError(f"missing C++ compiler: {compiler}")
    version = run([cxx, "--version"]).stdout.decode().splitlines()[0]
    target = run([cxx, "-dumpmachine"]).stdout.decode().strip()
    report["build"] = {"compiler": cxx, "version": version, "target": target,
                       "backend": "c++", "flags": FLAGS, "source": source_map(),
                       "source_sha256": digest(SOURCE.read_bytes())}
    print(version, target)
    data = serialize(c.line for c in cases)
    expected = [c.expected for c in cases]
    trace = [" ".join(map(str, c.work)) for c in cases]
    for instrument in (False, True):
        flags = ["-DEBI_REFERENCE_TRACE"] if instrument else []
        exe = tmp / ("trace" if instrument else "reference")
        run([cxx, *FLAGS, *flags, SOURCE, "-o", exe])
        report["build"][exe.name] = {"extra_flags": flags, "bytes": exe.stat().st_size,
                                    "sha256": digest(exe.read_bytes())}
        output = run([exe], data)
        if emit:
            # Keep the original 379 lines byte-comparable, batch is a separate control.
            stream = output.stderr if instrument else output.stdout
            name = "trace.txt" if instrument else "actual.txt"
            (emit / name).write_bytes(b"".join(stream.splitlines(keepends=True)[:-1]))
        records = report["cases"] + [report["batch"]]
        if not instrument:
            for record, line in zip(records, output.stdout.splitlines()):
                record["actual"] = line.decode("ascii")
        match(cases, output.stdout, expected, exe.name)
        if instrument:
            match(cases, output.stderr, trace, "logical work")
            for record, line in zip(records, output.stderr.splitlines(), strict=True):
                record["observed_work"] = Work(*map(int, line.split()))._asdict()
        else:
            if output.stderr:
                raise ValueError(f"unexpected diagnostic: {output.stderr[:200]!r}")
            for line in INVALID:
                p = run([exe], serialize([line]), success=False)
                if p.returncode != 2 or p.stdout or p.stderr != b"invalid fixture row 1\n":
                    raise ValueError(f"incorrect rejection for {line!r}")
            report["invalid_rows_rejected"] = len(INVALID)
    print(f"PASS {len(cases) - 1} C++ checks, 1 batch, logical work and {len(INVALID)} invalid rows")
    print("Ebi AOT and performance are unmeasured.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "clang++-21"))
    parser.add_argument("--fixtures-only", action="store_true", help="check the Python corpus alone")
    parser.add_argument("--emit", type=Path, help="create a NEW directory for fixtures and results")
    parser.add_argument("--report", type=Path, help="write a versioned JSON report")
    args = parser.parse_args()
    report = {"schema": "ebi.reference.v1", "stage": "semantic-control", "status": "failed",
              "ebi": {"artifact": None, "cost_evidence": "unknown", "measurements": None}}
    try:
        cases = generate_fixtures(report, args.emit)
        if args.fixtures_only:
            report["status"] = "fixtures-only"
        else:
            with TemporaryDirectory(prefix="ebi-reference-") as d:
                verify(cases, report, args.cxx, Path(d), args.emit)
            report["status"] = "passed"
    except (ValueError, OSError, subprocess.TimeoutExpired) as exc:
        report["error"] = str(exc)
        print(f"FAIL {exc}", file=sys.stderr)
    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf8")
    return int(report["status"] == "failed")


if __name__ == "__main__":
    sys.exit(main())
