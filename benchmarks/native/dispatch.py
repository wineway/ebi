"""Compare first entry and steady-state execution of Ebi's unsigned sum variants."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import random
from statistics import median
import subprocess

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent / "ebi/bench_sum.ebi"
HOST = HERE / "dispatch.cpp"
LENGTHS = (31, 63, 64, 65, 512, 4096, 65537, 1048577)
TIERS = ("baseline", "avx2", "avx512")
PROFILES = {
    "checked": ["--no-loop-versioning"],
    "ordinary": [],
    "baseline": ["--cpu", "dispatch", "--cpu-limit", "baseline"],
    "avx2": ["--cpu", "dispatch", "--cpu-limit", "avx2"],
    "avx512": ["--cpu", "dispatch"],
}


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE,
                          timeout=120, text=True).stdout


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build(args, profile):
    work = args.output / profile
    exe = work / "measure"
    obj = work / "bench_sum.o"
    flags = PROFILES[profile]
    run(args.ebi, "build", SOURCE, "-O3", "--emit-llvm", "--opt-report", *flags, "-o", work)
    abi = json.loads((work / "bench_sum.abi.json").read_bytes())
    dispatch = abi.get("cpu_dispatch")
    if (profile in TIERS) != bool(dispatch) or (dispatch and dispatch["limit"] != profile):
        raise ValueError(f"unexpected dispatch report for {profile}")
    if any(v["applied"] for v in abi["loop_versions"]) != (profile != "checked"):
        raise ValueError("unexpected reduction proof")
    cxx_flags = ["-std=c++20", "-O3", "-march=x86-64", "-fno-lto"]
    if dispatch:
        cxx_flags.append("-DEBI_DISPATCH")
    run(args.cxx, *cxx_flags, HOST, obj, "-o", exe)
    asm = run(args.objdump, "-d", exe)
    (work / "linked.asm").write_text(asm)
    if "<ebi_9_bench_sum_sum_1>:" not in asm:
        raise ValueError("missing linked entry")
    if dispatch:
        if dispatch["minimum_length"] != 64:
            raise ValueError("unexpected dispatch threshold")
        for kernel in dispatch["kernels"]:
            for tier in TIERS[:TIERS.index(profile) + 1]:
                if "<" + kernel[tier] + ">:" not in asm:
                    raise ValueError(f"missing body for {tier}")
    return {"flags": flags, "cxx_flags": cxx_flags, "object_bytes": obj.stat().st_size,
            "object_sha256": digest(obj), "exe_sha256": digest(exe), "dispatch": dispatch,
            "samples": []}


def sample(args, profile, seed, elements):
    rows = run(args.output / profile / "measure", str(seed), str(elements))
    return observations(rows, profile, elements)


def observations(rows, profile, elements):
    observations = []
    for line in rows.splitlines():
        n, calls, initial, total, tier, expected, inputs = map(int, line.split())
        if (n not in LENGTHS or calls != max(4, min(65536, elements // n)) or total <= 0 or
                (initial > 0) != (n in (31, 64)) or (n < 64 and tier != 0) or
                not 0 <= tier <= (TIERS.index(profile) if profile in TIERS else 0)):
            raise ValueError(line)
        observations.append({"length": n, "calls": calls, "first_ns": initial or None,
                             "batch_ns": total, "selected": TIERS[tier], "sum": expected,
                             "input_hash": f"{inputs:016x}"})
    if tuple(r["length"] for r in observations) != LENGTHS:
        raise ValueError(rows)
    return observations


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--ebi", type=Path, required=True)
    cli.add_argument("--cxx", default="clang++-21")
    cli.add_argument("--objdump", default="llvm-objdump-21")
    cli.add_argument("--output", type=Path, required=True)
    cli.add_argument("--pin", type=int, default=min(os.sched_getaffinity(0)))
    cli.add_argument("--seed", type=int, default=314159)
    cli.add_argument("--smoke", action="store_true")
    args = cli.parse_args()
    profiles = {name: build(args, name) for name in PROFILES}
    rounds, elements = (2, 65536) if args.smoke else (16, 8388608)
    os.sched_setaffinity(0, {args.pin})
    rng = random.Random(args.seed)
    orders = []
    for iteration in range(rounds):
        order = list(PROFILES)
        rng.shuffle(order)
        orders.append(order)
        reference = None
        for name in order:
            # A fresh process ensures the dispatch cache is empty.
            rows = sample(args, name, args.seed + iteration * len(LENGTHS), elements)
            checks = [(r["input_hash"], r["sum"], r["calls"]) for r in rows]
            if reference is not None and checks != reference:
                raise ValueError(f"unequal workload for {name}")
            reference = checks
            profiles[name]["samples"].append(rows)

    info = Path("/proc/cpuinfo").read_text().split("\n\n")[0].splitlines()
    model = next((row.split(":", 1)[1].strip() for row in info if row.startswith("model name")), None)
    report = {"seed": args.seed, "smoke": args.smoke, "cpu": args.pin, "model": model,
              "kernel": platform.release(), "cxx": run(args.cxx, "--version").splitlines()[0],
              "rounds": rounds, "order": orders, "profiles": profiles,
              "sha256": {p.name: digest(p) for p in (args.ebi, Path(__file__), HOST, SOURCE)}}
    print("Median ns per call including the host entry. First short call uses 31 and first eligible call uses 64 elements.")
    print("profile selected object_bytes first_31 first_64", *LENGTHS)
    for name, profile in profiles.items():
        samples = profile["samples"]
        selected = {row["selected"] for rows in samples for row in rows if row["length"] >= 64}
        if len(selected) != 1:
            raise ValueError(f"inconsistent CPU selection for {name}")
        tier = selected.pop()
        times = [median(rows[i]["batch_ns"] / rows[i]["calls"] for rows in samples)
                 for i in range(len(LENGTHS))]
        first = {n: median(rows[LENGTHS.index(n)]["first_ns"] for rows in samples)
                 for n in (31, 64)}
        profile.update({"selected": tier, "first_ns": first, "ns_per_call": dict(zip(LENGTHS, times))})
        print(name, tier, profile["object_bytes"], f"{first[31]:.1f}", f"{first[64]:.1f}",
              *(f"{n:.2f}" for n in times))
    for index, name in enumerate(TIERS):
        actual = TIERS.index(profiles[name]["selected"])
        if actual != min(index, TIERS.index(profiles["avx512"]["selected"])):
            raise ValueError(f"inconsistent ceiling for {name}")
    (args.output / "dispatch.json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
