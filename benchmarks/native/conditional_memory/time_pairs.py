"""Randomized process pairs for verified conditional access builds on one CPU."""

import argparse
from collections import defaultdict
import csv
import gzip
import json
from math import ceil
import os
from pathlib import Path
from random import Random
from statistics import median
from tempfile import TemporaryDirectory
import time

import compare
from compare import check, measure, pairs


EVENTS = ("enabled_ns", "running_ns", "cycles", "instructions", "branches", "branch_misses")
ALL = [*pairs.CELLS, *compare.CELLS]
COUNTER_SWEEPS = 5


def verify(root):
    manifest = root / "verified.json"
    info = json.loads(manifest.read_text())
    roles = {"candidate", "baseline", "cpp"}
    check(set(info["roles"]) in (roles, roles | {"alternative"}), info["roles"])
    check(info["sources"] == measure.sources() and info["supplement"] == compare.sources(),
          "changed sources after validation")
    for key, expected in info["artifacts"].items():
        check(measure.fingerprint(root / key) == expected, key)
    for tool in info["tools"].values():
        check(measure.fingerprint(Path(tool["path"]))["sha256"] == tool["sha256"], tool)
    return info, measure.fingerprint(manifest)


def jobs(phase, roles):
    # Preserve the RS05 primary seeds. Group, shuffle and alternate each
    # control's identical rows, always choosing a fresh order for its roles.
    order = pairs.POLICY_ROLES if "alternative" in roles else pairs.ROLES
    primary = pairs.schedule(phase, pairs.CELLS, order)
    rng = Random(49231 + pairs.SEEDS[phase])
    result = []
    for i in range(0, len(primary), len(pairs.CELLS)):
        group = primary[i:i + len(pairs.CELLS)]
        seeds = {j["cell"]: j["seed"] for j in group}
        for job in group:
            job["order"] = ["alternative" if r == "pre_policy" else r for r in job["order"]]
        sample, board = rng.getrandbits(64), rng.getrandbits(64)
        seeds = {"overwrite": seeds["batch/overwrite"], "early": seeds["batch/early"],
                 "single": seeds["boundary/overwrite"], "sample": sample, "late": sample,
                 "press": board, "call": board, "guard": rng.getrandbits(64)}
        for cell in compare.CELLS:
            group.append({"cell": cell, "seed": seeds[cell.split("/")[0]], "round": group[0]["round"],
                          "order": rng.sample(roles, len(roles))})
        result.extend(rng.sample(group, len(group)))
    return result


def monitor(cpu, sibling):
    lines = Path("/proc/stat").read_text().splitlines()
    result = {"ns": time.time_ns()}
    for index in (cpu, sibling):
        line = next(s for s in lines if s.startswith(f"cpu{index} "))
        ticks = list(map(int, line.split()[1:9]))
        total = sum(ticks)
        path = Path(f"/sys/devices/system/cpu/cpu{index}/cpufreq/scaling_cur_freq")
        result[str(index)] = [total, total - ticks[3] - ticks[4],
                              int(path.read_text()) if path.is_file() else None]
    return result


def invoke(root, job, count, cpu, perf):
    cell, seed, order = (job[k] for k in ("cell", "seed", "order"))
    if cell in compare.CELLS:
        return compare.ordered(root, cell, seed, count, order, cpu, perf)
    mode, case = cell.split("/")
    n = measure.turn_count(mode, case)
    data = {r: measure.sample(root / mode / r, case, n, seed, pairs.ROWS, count) for r in order}
    check(all(x["cpu_start"] == x["cpu_stop"] == cpu for x in data.values()), cell)
    measure.consistent(data)
    return data


def collect(root, phase, roles, sweeps, cpu, sibling):
    perf = phase == "counters"
    schedule = [j for j in jobs("initial" if perf else phase, roles) if j["cell"] in sweeps]
    measure.save(root / f"{phase}.json", {"sweeps": sweeps, "jobs": schedule})
    groups = defaultdict(list)
    hashes = {}
    print(phase, len(schedule), "groups", flush=True)
    with gzip.open(root / f"{phase}.jsonl.gz", "xt", compresslevel=3) as raw:
        for job in schedule:
            cell, seed = job["cell"], job["seed"]
            start = monitor(cpu, sibling)
            data = invoke(root, job, sweeps[cell], cpu, perf)
            stop = monitor(cpu, sibling)
            digest = tuple(data["candidate"][k] for k in ("input_hash", "answer_hash"))
            check(hashes.setdefault(seed, digest) == digest, (cell, seed))
            print(json.dumps({**job, "results": data, "start": start, "stop": stop}), file=raw)
            groups[cell].append(data)
    return groups


def elapsed(batch):
    return sum(batch["timed_ns"])


def compare_times(groups, roles):
    proposals = [r for r in ("candidate", "alternative") if r in roles]
    result = {}
    for cell, rows in groups.items():
        times = {r: pairs.stats([elapsed(g[r]) / len(g[r]["timed_ns"]) / pairs.ROWS
                                 for g in rows]) for r in roles}
        ratios = {f"{a}/{b}": pairs.stats([elapsed(g[a]) / elapsed(g[b]) for g in rows])
                  for a in proposals for b in roles if a != b}
        result[cell] = {"ns_per_call": times, "relative_time": ratios}
    return result


def flagged(groups):
    return [cell for cell, group in groups.items()
            if any(key.split("/")[1] != "cpp" and ratio["median"] >= 1.05
                   for key, ratio in group["relative_time"].items())]


def builds(root, data):
    # Measure complete invocations in empty output directories, including
    # target validation. Compare each .o with the preflight object.
    tools = data["tools"]
    rng = Random(75931)
    names = ("reuse", *compare.FILES)
    tasks = [(mode, name) for mode in measure.COUNTS for name in names]
    roles = data["roles"]
    records = defaultdict(list)
    for i in range(pairs.ROUNDS):
        for mode, name in rng.sample(tasks, len(tasks)):
            for role in rng.sample(roles, len(roles)):
                with TemporaryDirectory(dir=root) as tmp:
                    target = Path(tmp) / (name + ".o")
                    if role == "cpp":
                        source = {"samples": compare.HERE / "sample.cpp",
                                  "reuse": measure.HERE / "reference.cpp"}.get(
                                      name, compare.HERE / (name + ".cpp"))
                        direct = ["-DREUSE_NO_INLINE"] if mode == "boundary" else []
                        command = [tools["cxx"]["path"], *measure.FLAGS, *direct, source,
                                   "-c", "-o", target]
                    else:
                        source = (root / "mirror-baseline" if role == "baseline" else root)
                        direct = ["--no-inline"] if mode == "boundary" else []
                        command = [tools[role]["path"], "build", source / (name + ".ebi"),
                                   "-O3", *direct, "-o", tmp]
                    result, _ = measure.execute(*command)
                    check((root / mode / role / target.name).read_bytes() == target.read_bytes(), command)
                    records[f"{mode}/{name}/{role}"].append(result["wall_ns"])
    measure.save(root / "compiler-ns.json", records)
    return {key: pairs.stats(xs) for key, xs in records.items()}


def export(root, phases):
    columns = ["phase", "case", "round", "order", "role", "seed", "input_hash", "answer_hash",
               "runs", "rows", "attempts", "first_ns", "warmup_ns", "sweeps", "elapsed_ns", *EVENTS]
    with gzip.open(root / "samples.csv.gz", "xt", compresslevel=9) as out:
        writer = csv.writer(out)
        writer.writerow(columns)
        for phase, groups in phases.items():
            for cell, rows in sorted(groups.items()):
                for i, row in enumerate(rows, 1):
                    for place, (role, entry) in enumerate(row.items(), 1):
                        events = [sum(values) for values in zip(*entry.get("perf", []))]
                        default = pairs.ROWS * (8 if cell.startswith("overwrite/") else 1)
                        writer.writerow([phase, cell, i, place, role, entry["command"]["argv"][-2]
                                         if cell in compare.CELLS else entry["command"]["argv"][-3],
                                         entry["input_hash"], entry["answer_hash"], entry.get("runs"),
                                         entry["rows"], entry.get("attempts", default),
                                         entry["first_ns"], entry["warmup_ns"], len(entry["timed_ns"]),
                                         elapsed(entry), *(events or [None] * len(EVENTS))])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--counters", action="store_true")
    parser.add_argument("--builds", action="store_true")
    args = parser.parse_args()
    cpu, root = args.cpu, args.directory.resolve()
    os.sched_setaffinity(0, {cpu})
    data, digest = verify(root)
    roles = data["roles"]
    environment = pairs.machine(cpu)
    siblings = environment["sysfs"]["topology/thread_siblings_list"]
    sibling = next((int(n) for n in siblings.split(",") if int(n) != cpu), cpu)
    measure.save(root / "machine.json", environment)
    if args.counters:
        compare.ordered(root, "overwrite/original", measure.SEED, 1, roles, cpu, True)
    pilot = collect(root, "pilot", roles, dict.fromkeys(ALL, pairs.PILOT_SWEEPS), cpu, sibling)
    lengths = {cell: ceil(pairs.TARGET_NS / min(median(e["timed_ns"]) for e in group[0].values()))
               for cell, group in pilot.items()}
    phases, summaries = {}, {}
    for phase in ("initial", "retest"):
        if phase == "retest":
            lengths = {cell: lengths[cell] for cell in flagged(summaries["initial"])}
            if not lengths:
                break
        groups = phases[phase] = collect(root, phase, roles, lengths, cpu, sibling)
        summaries[phase] = compare_times(groups, roles)
        measure.save(root / f"summary-{phase}.json", summaries[phase])
    if args.counters:
        count = dict.fromkeys(compare.CELLS, COUNTER_SWEEPS)
        phases["counters"] = collect(root, "counters", roles, count, cpu, sibling)
    export(root, phases)
    if args.builds:
        print("compilation", flush=True)
        summaries["build_ns"] = builds(root, data)
    check(verify(root)[1] == digest, "preflight changed")
    measure.save(root / "results.json", {"inputs": digest, "paired": summaries,
                                         "finished": pairs.machine(cpu)})
    print("Complete", digest["sha256"])


if __name__ == "__main__":
    main()
