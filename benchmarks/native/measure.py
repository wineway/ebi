"""Paired observations of the already checked O3 ELF objects, on one Linux CPU."""

import json
import os
from pathlib import Path
import platform
from random import Random
import re
from statistics import median
import subprocess

from verify import digest, source_map

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PAIRS = 10
SIZES = {("order", 1): "order", ("sum", 0): "call", ("sum", 64): "element",
         ("sum", 4096): "element", ("sum", 1048576): "element", ("dot", 4096): "pair",
         ("parse", 1): "frame"}


def host(cpu):
    governor = Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/scaling_governor")
    info = {}
    for processor in Path("/proc/cpuinfo").read_text().split("\n\n"):
        fields = {k.strip(): v.strip() for row in processor.splitlines() if ":" in row
                  for k, v in [row.split(":", 1)]}
        if fields.get("processor") == str(cpu):
            info = {k: fields.get(k) for k in ("model name", "flags", "microcode")}
            break
    return {"platform": platform.platform(), "cpu": cpu, **info,
            "governor": governor.read_text().strip() if governor.exists() else None,
            "threads": 1, "memory": "first touch on pinned thread", "numa_node": None}


def commit():
    try:
        cmd = ["git", "rev-parse", "--verify", "HEAD"]
        result = subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True, timeout=5)
        return result.stdout.strip() if result.returncode == 0 else None
    except OSError:
        return None


def collect(raw, seed, rows):
    seen = set()
    for row in rows.splitlines():
        path, calls, length, first, cpp, ebi, inputs, checksum = row.split()
        key = path, int(length)
        if key in seen or key not in SIZES or first not in {"cpp", "ebi"}:
            raise ValueError(row)
        seen.add(key)
        calls, cpp, ebi = int(calls), int(cpp), int(ebi)
        if min(calls, cpp, ebi) <= 0:
            raise ValueError(row)
        raw[key].append({"seed": seed, "calls": calls, "first": first,
                         "cpp_ns": cpp, "ebi_ns": ebi, "input_fnv1a64": inputs,
                         "checksum": checksum})
    if seen != SIZES.keys():
        raise ValueError(f"missing measurement paths {SIZES.keys() - seen}")


def summarize(key, samples):
    path, length = key
    denominator = samples[0]["calls"] * max(1, length)
    if len(samples) != PAIRS or len({s["calls"] for s in samples}) != 1:
        raise ValueError(key)
    ratios = sorted(s["ebi_ns"] / s["cpp_ns"] for s in samples)
    mid = median(ratios)
    summary = {"path": path, "length": length, "unit": SIZES[key], "denominator": denominator,
               "raw": samples, "median_time_ratio": mid, "median_absolute_deviation":
               median(abs(r - mid) for r in ratios), "median_interval": [ratios[1], ratios[-2]],
               "median_throughput_ratio": median(1 / r for r in ratios)}
    for name in ("cpp", "ebi"):
        times = [s[name + "_ns"] / denominator for s in samples]
        summary[name] = {"median_ns_per_unit": median(times),
                         "median_units_per_second": median(1e9 / t for t in times)}
        if path == "sum" and length:
            summary[name]["median_input_GB_per_second"] = median(4 / t for t in times)
    return summary


def audit(calls):
    # Both kernels must still be called directly in the final linked executable.
    wanted = ("::price_of(", "::sum32(", "::dot(", "::parse(", "ebi_11_bench_order_value_1",
              "ebi_9_bench_sum_sum_1", "ebi_9_bench_f32_dot_2", "ebi_11_bench_parse_parse_2")
    for symbol in wanted:
        if not any(symbol in line and re.search(r"\bcallq?\s", line) for line in calls.splitlines()):
            raise ValueError(f"missing linked benchmark call to {symbol}")
    if re.search(r"\bv?f(n?madd|msub)", calls):
        raise ValueError("unexpected fused multiply-add")


def compare(directory, run, compiler, flags, dump, seed, ebi):
    modules = ["bench_order", "bench_sum", "bench_f32", "bench_parse"]
    objects = [directory / "O3" / name / f"{name}.o" for name in modules]
    driver = HERE / "measure.cpp"
    executables = {"versioned": directory / "measure", "checked": directory / "measure-checked"}
    version = run(compiler, "--version").splitlines()[0]
    if not re.search(r"\bclang version 21[.]1[.]", version):
        raise ValueError(f"expected Clang 21.1 for the C++ comparison, got {version}")
    baseline = directory / "O3-checked" / "bench_sum" / "bench_sum.o"
    for variant, exe in executables.items():
        linked = [baseline if variant == "checked" and p.name == baseline.name else p for p in objects]
        run(compiler, *flags, driver, *linked, "-o", exe)
        asm = run(dump, "-dC", exe)
        exe.with_suffix(".asm").write_text(asm)
        audit(asm)

    results = {version: {key: [] for key in SIZES} for version in executables}
    order = []
    random = Random(seed)
    affinity = os.sched_getaffinity(0)
    cpu = min(affinity)
    try:
        os.sched_setaffinity(0, {cpu})
        machine = host(cpu)
        for i in range(PAIRS):
            # The two executables regenerate identical inputs from this seed.
            current = seed + i
            versions = list(executables)
            random.shuffle(versions)
            order.append(versions[0])
            for version in versions:
                collect(results[version], current, run(executables[version], current))
    finally:
        os.sched_setaffinity(0, affinity)
    sources = [driver, HERE.parent / "reference.cpp", HERE / "measure.py",
               *(HERE.parent / "ebi" / f"{name}.ebi" for name in modules)]
    artifacts = [*executables.values(), *objects, baseline]
    changes = []
    for key in SIZES:
        if key[0] != "sum":
            continue
        ratios = []
        for after, before in zip(results["versioned"][key], results["checked"][key], strict=True):
            if any(after[k] != before[k] for k in ("seed", "input_fnv1a64", "checksum", "calls", "first")):
                raise ValueError("checked and versioned inputs or outputs diverged")
            ratios.append(after["ebi_ns"] / before["ebi_ns"])
        ratios.sort()
        changes.append({"length": key[1], "versioned_over_checked": median(ratios),
                        "median_interval": [ratios[1], ratios[-2]]})
    report = {
        "schema": "ebi.aot-pairs.v1", "host": machine, "git_head": commit(),
        "scope": "warm successful controlled ABI calls with caller result stores",
        "excluded": ["data setup", "answer comparison", "IO", "cold start", "warmup"],
        "pairs": PAIRS, "clock": "std::chrono::steady_clock in nanoseconds",
        "order": "mt19937_64(seed), random low bit per pair and workload",
        "data": "full-width integer words, binary32 multiples of 2^-15 in [-1,1], "
                "512-byte frames, valid header length in [0,510]. See measure.cpp.",
        "interval": "2nd and 9th ordered time ratios of 10. Nominal coverage 97.85% "
                    "for independent continuous identically distributed pairs only.",
        "regression": None, "release": None, "tail_latency": None,
        "ebi": {"version": run(ebi, "--version").strip(), "sha256": digest(ebi.read_bytes()),
                "cpu": "x86-64", "optimizer": 3},
        "cpp": {"compiler": version, "flags": flags, "source": source_map()},
        "sources": {str(p.relative_to(ROOT)): digest(p.read_bytes()) for p in sources},
        "artifacts": {str(p.relative_to(directory)): {"sha256": digest(p.read_bytes()),
                      "bytes": p.stat().st_size} for p in artifacts},
        "measurements": [summarize(key, samples) for key, samples in results["versioned"].items()],
        "checked_sum": [summarize(key, samples) for key, samples in results["checked"].items()
                        if key[0] == "sum"],
        "first_executable": order, "sum_versioning": changes}
    (directory / "measurement.json").write_text(json.dumps(report, indent=2) + "\n")
    summary = ["Warm controlled calls, 10 pairs. No regression or release decision.",
               "path length unit C++-ns/unit Ebi-ns/unit median-paired-time-ratio"]
    for sample in report["measurements"]:
        summary.append(f"{sample['path']} {sample['length']} {sample['unit']} "
                       f"{sample['cpp']['median_ns_per_unit']:.4f} "
                       f"{sample['ebi']['median_ns_per_unit']:.4f} "
                       f"{sample['median_time_ratio']:.3f}")
    summary.append("sum length versioned-ns/checked-ns")
    for item in changes:
        summary.append(f"sum {item['length']} {item['versioned_over_checked']:.3f}")
    print("\n".join(summary))
    (directory / "measurement.txt").write_text("\n".join(summary) + "\n")
