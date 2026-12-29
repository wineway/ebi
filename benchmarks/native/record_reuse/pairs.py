"""Collect matched process-level record update timings on an explicitly selected CPU."""

import argparse
from collections import Counter, defaultdict
import csv
import json
from math import ceil, comb
import os
from pathlib import Path
import platform
from random import Random
from statistics import median
import sys
import time

from measure import (COUNTS, WORKLOADS, check, consistent, expected_counts, fingerprint,
                     sample, save, sources, turn_count)


ROLES = ("candidate", "baseline", "cpp")
POLICY_ROLES = (*ROLES, "pre_policy")
INSERT_SEED = 951941
CELLS = [f"{mode}/{case}" for mode in COUNTS for case in (*WORKLOADS, "abi", "early")]
ROUNDS, ROWS, PILOT_SWEEPS, TARGET_NS = 31, 4096, 5, 5_000_000
SEEDS = {"pilot": 501319, "initial": 501823, "retest": 502549}
COVERAGE = 1 - 2 * sum(comb(ROUNDS, k) for k in range(10)) / 2**ROUNDS


def machine(cpu):
    cpu_dir = Path(f"/sys/devices/system/cpu/cpu{cpu}")
    info = Path("/proc/cpuinfo").read_text().split("\n\n")
    entries = [dict(tuple(s.strip() for s in line.split(":", 1)) for line in block.splitlines()
                    if ":" in line) for block in info]
    current = next(entry for entry in entries if entry.get("processor") == str(cpu))
    sysfs = {}
    for name in ("topology/thread_siblings_list", "cpufreq/scaling_governor",
                 "cpufreq/scaling_driver", "cpufreq/scaling_min_freq", "cpufreq/scaling_max_freq",
                 "cpufreq/scaling_cur_freq"):
        path = cpu_dir / name
        sysfs[name] = path.read_text().strip() if path.is_file() else None
    proc = Path("/proc/self/status").read_text().splitlines()
    return {"platform": platform.platform(), "python": sys.version, "cpu": current, "sysfs": sysfs,
            "online_nodes": [p.name for p in cpu_dir.glob("node*")],
            "memory": "default NUMA policy, first touch after pinning",
            "masks": [s for s in proc if s.startswith(("Cpus_allowed_list:", "Mems_allowed_list:"))],
            "threads": 1, "load": os.getloadavg(), "isolation": "shared host",
            "wall_clock_ns": time.time_ns()}


def verify(directory):
    path = directory / "verified.json"
    data = json.loads(path.read_text())
    roles = POLICY_ROLES if "pre_policy" in data["roles"] else ROLES
    check(sorted(data["roles"]) == sorted(roles), "need candidate, previous Ebi and C++")
    check(data["sources"] == sources(), "benchmark source has changed since validation")
    check(set(data["builds"]) == {f"{mode}/{role}" for mode in COUNTS for role in roles},
          "missing linked build")
    for name, expected in data["artifacts"].items():
        check(fingerprint(directory / name) == expected, name)
    return fingerprint(path), roles


def schedule(phase, cells, roles=ROLES):
    rng = Random(SEEDS[phase])
    jobs = []
    for i in range(1 if phase == "pilot" else ROUNDS):
        for cell in rng.sample(cells, len(cells)):
            jobs.append({"round": i + 1, "cell": cell, "seed": rng.getrandbits(64),
                         "order": rng.sample(ROLES, len(ROLES))})
    if roles == POLICY_ROLES:
        # Preserve every input and the relative order of the original three.
        insert = Random(INSERT_SEED + SEEDS[phase])
        for job in jobs:
            job["order"].insert(insert.randrange(4), "pre_policy")
    return jobs


def collect(directory, phase, cpu, cells, sweeps, roles):
    jobs = schedule(phase, cells, roles)
    save(directory / f"{phase}.json", {"jobs": jobs, "sweeps": sweeps})
    batches = {cell: [] for cell in cells}
    with (directory / f"{phase}.jsonl").open("x") as log:
        for job in jobs:
            cell = job["cell"]
            mode, case = cell.split("/")
            n = turn_count(mode, case)
            results = {}
            for role in job["order"]:
                result = sample(directory / mode / role, case, n, job["seed"], ROWS, sweeps[cell])
                check(result["cpu_start"] == result["cpu_stop"] == cpu, "wrong CPU")
                results[role] = result
            consistent(results)
            batches[cell].append(results)
            print(json.dumps({**job, "results": results}), file=log, flush=True)
    return batches


def stats(xs):
    check(len(xs) == ROUNDS and all(x > 0 for x in xs), xs)
    ordered = sorted(xs)
    center = median(xs)
    return {"median": center, "mad": median(abs(x - center) for x in xs),
            "lower": ordered[9], "upper": ordered[-10]}


def ratios(elapsed):
    result = {}
    for role in (r for r in POLICY_ROLES[1:] if r in elapsed):
        pairs = list(zip(elapsed["candidate"], elapsed[role], strict=True))
        result[role] = {"time": stats([a / b for a, b in pairs]),
                        "throughput": stats([b / a for a, b in pairs])}
    return result


def compare(samples):
    units = {}
    elapsed = {}
    for role in samples[0]:
        records = [s[role] for s in samples]
        calls = [r["rows"] * len(r["timed_ns"]) for r in records]
        work = [(r["attempts"] or r["rows"]) * len(r["timed_ns"]) for r in records]
        ns = [sum(r["timed_ns"]) for r in records]
        elapsed[role] = ns
        units[role] = {
            "timed_calls": sum(calls),
            **{key: sum(r[key] * len(r["timed_ns"]) for r in records)
               for key in ("attempts", "successful", "hits", "inserted", "failures", "crossed")},
            "ns_per_call": stats([t / c for t, c in zip(ns, calls)]),
            "ns_per_unit": stats([t / c for t, c in zip(ns, work)]),
            "units_per_second": stats([c * 1e9 / t for t, c in zip(ns, work)]),
            "timed_ns": stats(ns),
            "process_ns": stats([r["command"]["wall_ns"] for r in records]),
            **{key: stats([r[key] for r in records]) for key in
               ("prepare_ns", "initialize_ns", "oracle_ns", "verify_ns", "first_ns", "warmup_ns")},
        }
    return {"costs": units, "ratios": ratios(elapsed),
            "orders": dict(Counter(",".join(s) for s in samples))}


def flagged_cells(results):
    return [cell for cell in CELLS if cell in results and
            any(metric["time"]["median"] >= 1.05 for role, metric in results[cell]["ratios"].items()
                if role != "cpp")]


def run(directory, cpu):
    verified, roles = verify(directory)
    plan = {"roles": roles, "insertion_seed_offset": INSERT_SEED, "seed": SEEDS, "rows": ROWS, "paired_rounds": ROUNDS, "pilot_sweeps": PILOT_SWEEPS,
            "target_ns": TARGET_NS, "cells": CELLS, "unit": "attempted update, or call for abi",
            "sizing": "ceil(target / minimum implementation median pilot sweep per cell)",
            "excluded": "pilot, first call, one warm-up sweep, setup and verification",
            "retest": "candidate/previous or candidate/pre-policy median >= 1.05 triggers "
                      "independent 31 rounds at fixed sweep count",
            "filtering": "none, abort on error, retain all samples",
            "interval": "10th and 22nd ordered paired ratios under continuous iid sampling",
            "nominal_coverage": COVERAGE, "dispersion": "unscaled median absolute deviation",
            "verified": verified, "driver": sys.argv, "host": machine(cpu)}
    check(not (directory / "plan.json").exists(), "use a new output directory")
    save(directory / "plan.json", plan)
    pilot = collect(directory, "pilot", cpu, CELLS, dict.fromkeys(CELLS, PILOT_SWEEPS), roles)
    sweeps = {cell: ceil(TARGET_NS / min(median(sample["timed_ns"]) for sample in group[0].values()))
              for cell, group in pilot.items()}
    initial = collect(directory, "initial", cpu, CELLS, sweeps, roles)
    results = {cell: compare(samples) for cell, samples in initial.items()}
    flagged = flagged_cells(results)
    save(directory / "initial-summary.json", results)
    print(f"{len(results)} initial cells complete. Retesting {flagged}", flush=True)
    follow_up = collect(directory, "retest", cpu, flagged, {c: sweeps[c] for c in flagged}, roles)
    retest = {cell: compare(samples) for cell, samples in follow_up.items()}
    check((verified, roles) == verify(directory), "linked artifacts changed during sampling")
    save(directory / "summary.json", {"initial": results, "retest": retest, "host_after": machine(cpu)})
    for phase, measured in (("initial", results), ("retest", retest)):
        for cell, values in measured.items():
            ratios = [r["time"] for r in values["ratios"].values()]
            print(phase, cell, *(f"{r['median']:.4f} [{r['lower']:.4f}, {r['upper']:.4f}]"
                                 for r in ratios))


METRICS = ("attempts", "successful", "inserted", "failures", "crossed")
DIGESTS = ("input_hash", "answer_hash")


def order(names):
    return "".join({"candidate": "N", "baseline": "O", "cpp": "C", "pre_policy": "P"}[role] for role in names)


def export(directories):
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["run", "phase", "round", "cell", "seed", "order", "rows", "sweeps",
                     *METRICS, *DIGESTS, *(role + "_ns" for role in POLICY_ROLES)])
    for directory in directories:
        for phase in SEEDS:
            plan = json.loads((directory / f"{phase}.json").read_text())
            lines = (directory / f"{phase}.jsonl").read_text().splitlines()
            for line, job in zip(lines, plan["jobs"], strict=True):
                record = json.loads(line)
                data = record.pop("results")
                check(record == job and list(data) == job["order"], job)
                consistent(data)
                common = data["candidate"]
                sweeps = plan["sweeps"][job["cell"]]
                check(all(len(r["timed_ns"]) == sweeps for r in data.values()), job)
                writer.writerow([directory.name, phase, job["round"], job["cell"], job["seed"],
                                 order(job["order"]), common["rows"], sweeps,
                                 *(common[k] for k in METRICS), *(f"{common[k]:016x}" for k in DIGESTS),
                                 *(sum(data[role]["timed_ns"]) if role in data else ""
                                   for role in POLICY_ROLES)])


def rescore(path):
    """Reconstruct the paired comparisons from the original round totals."""
    runs = defaultdict(list)
    with path.open() as f:
        for row in csv.DictReader(f):
            runs[row["run"]].append(row)
    check(runs, "empty CSV")
    scores = {}
    for name, records in runs.items():
        results, sweeps = {}, {}
        roles = POLICY_ROLES if records[0]["pre_policy_ns"] else ROLES
        rows = iter(records)
        cells = CELLS
        for phase in SEEDS:
            groups = defaultdict(list)
            for job in schedule(phase, cells, roles):
                row = next(rows, None)
                check(row, ("missing sample", job))
                cell = job["cell"]
                mode, case = cell.split("/")
                counts = expected_counts(case, turn_count(mode, case), ROWS)
                check(all(int(row[k]) == counts[k] for k in METRICS), row)
                check(bool(row["pre_policy_ns"]) == (roles == POLICY_ROLES), row)
                check(all(int(row[r + "_ns"]) > 0 for r in roles), row)
                check((row["phase"], int(row["round"]), row["cell"], int(row["seed"]), row["order"]) ==
                      (phase, job["round"], cell, job["seed"], order(job["order"])), row)
                count = int(row["sweeps"])
                expected = PILOT_SWEEPS if phase == "pilot" else sweeps.setdefault(cell, count)
                check(count == expected > 0 and int(row["rows"]) == ROWS, row)
                groups[cell].append(row)
            if phase == "pilot":
                continue
            results[phase] = {}
            for cell, group in groups.items():
                ns = {role: [int(row[role + "_ns"]) for row in group] for role in roles}
                work = [(int(row["attempts"]) or ROWS) * sweeps[cell] for row in group]
                costs = {role: {"ns_per_unit": stats([t / n for t, n in zip(times, work)]),
                                "units_per_second": stats([n * 1e9 / t for t, n in zip(times, work)])}
                         for role, times in ns.items()}
                results[phase][cell] = {"costs": costs, "ratios": ratios(ns)}
            cells = flagged_cells(results[phase])
        check(next(rows, None) is None, "unexpected additional samples")
        scores[name] = results
    return scores


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--output", type=Path, help="sample a fresh verified build directory")
    action.add_argument("--export", nargs="+", type=Path, help="compact run directories to CSV")
    action.add_argument("--rescore", type=Path, help="recompute timings from a compact CSV")
    parser.add_argument("--cpu", type=int)
    args = parser.parse_args()
    if args.export:
        return export(args.export)
    if args.rescore:
        return print(json.dumps(rescore(args.rescore), indent=2))
    if args.cpu is None:
        parser.error("sampling requires an explicit --cpu")
    original = os.sched_getaffinity(0)
    check(args.cpu in original, "requested CPU unavailable")
    try:
        os.sched_setaffinity(0, {args.cpu})
        run(args.output.absolute(), args.cpu)
    finally:
        os.sched_setaffinity(0, original)


if __name__ == "__main__":
    main()
