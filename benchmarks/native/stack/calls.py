"""Measure real Ebi calls within one process turn, including a repeated yield control."""

import argparse
import json
import os
from pathlib import Path
from random import Random
import re
import shlex
from statistics import median
import subprocess

from measure import HERE, ROOT, check, fingerprint, host


CASES = {
    "direct": "recurrence in the Ebi loop body",
    "ordinary": "one direct no-inline helper per step",
    "resident": "ordinary loop with one yield and resume after the entire loop",
    "placed": "one no-inline helper with a two-byte process slot per step and one final yield",
    "pause": "one ordinary helper, yield and resume per step",
    "immediate": "one public entry and immediately ready receive in a child per step",
}
FIELDS = ("case cpu elapsed_ns value resumes process_pushes process_allocations "
          "frame_peak_bytes frame_pushes frame_allocations").split()


def compile_trial(args, name, compiler, runtime):
    work = args.output / name
    work.mkdir(parents=True, exist_ok=True)
    commands = []

    def run(*cmd):
        commands.append(list(map(str, cmd)))
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=90)
        check(result.returncode == 0, (cmd, result.stdout[-1000:], result.stderr[-3000:]))
        return result.stdout

    run(compiler, "build", HERE / "calls.ebi", "-O3", "--backend", "llvm", "--no-inline",
        "--emit-llvm", "--emit-asm", "-o", work)
    obj = work / "calls.o"
    exe = work / "calls"
    legacy = name == "baseline"
    defines = ["-DEBI_BASELINE"] if legacy else []
    flags = ["-fno-lto", "-pthread"]
    if args.sanitize.upper() in {"ON", "TRUE", "1"}:
        flags.extend(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])
    driver = work / "driver.o"
    run(args.cxx, "-std=c++20", "-O3", "-march=x86-64", *flags, *defines,
        "-I", ROOT / "src/runtime", "-c", HERE / "calls.cpp", "-o", driver)
    run(args.cxx, *flags, *shlex.split(args.link_flags), driver, obj, runtime, "-o", exe)
    linked = run(args.objdump, "-d", "--disassemble-symbols=ebi_5_calls_ordinary_3.owned,"
                 "ebi_5_calls_direct_3.owned,ebi_5_calls_steps_3,ebi_5_calls_next_2", exe)
    (work / "linked.asm").write_text(linked)
    bodies = dict(re.findall(r"^[0-9a-f]+ <ebi_5_calls_([-\w.]+)>:\n(.*?)(?=\n\n|\Z)",
                             linked, re.M | re.S))
    for key, target in (("ordinary_3.owned", "next_2"), ("steps_3", "local_step_2")):
        check(re.search(rf"\bcallq?\s+.*<ebi_5_calls_{target}>", bodies[key]), bodies[key])
    for key in ("ordinary_3.owned", "direct_3.owned", "next_2"):
        check("ebi_rt_v1_frame_" not in bodies[key] and "ebi_rt_v1_stack_" not in bodies[key], key)
    check("ebi_5_calls_next_2" not in bodies["direct_3.owned"], "invalid control")
    abi = json.loads((work / "calls.abi.json").read_bytes())
    if not legacy:
        check(abi["frame_abi"] == "ebi-resident-frame-v1" and all(
            row["saved_bytes"] == 0 for key in ("receives", "yields", "invokes")
            for row in abi[key] if not row.get("tail")), "wait storage")
    artifacts = {str(p): fingerprint(p) for p in
                 (compiler, runtime, HERE / "calls.ebi", HERE / "calls.cpp", Path(__file__),
                  ROOT / "src/runtime/ebi_runtime.h", ROOT / "src/runtime/ebi_mailbox.h",
                  work / "calls.abi.json", driver, obj, exe, work / "linked.asm")}
    return exe, {"commands": commands, "artifacts": artifacts, "samples": []}


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--output", type=Path, required=True)
    cli.add_argument("--ebi", type=Path, default=ROOT / "build/native/ebi")
    cli.add_argument("--runtime", type=Path, default=ROOT / "build/native/src/runtime/libebi_runtime.a")
    cli.add_argument("--baseline-ebi", type=Path)
    cli.add_argument("--baseline-runtime", type=Path)
    cli.add_argument("--cpu", type=int, default=min(os.sched_getaffinity(0)))
    cli.add_argument("--seed", type=int, default=271828)
    cli.add_argument("--cxx", default="clang++-21")
    cli.add_argument("--objdump", default="llvm-objdump-21")
    cli.add_argument("--sanitize", default="OFF")
    cli.add_argument("--link-flags", default="")
    cli.add_argument("--smoke", action="store_true")
    args = cli.parse_args()
    allowed = os.sched_getaffinity(0)
    if args.cpu not in allowed or bool(args.baseline_ebi) != bool(args.baseline_runtime):
        cli.error("use an allowed CPU and supply both baseline paths together")
    variants = {"current": (args.ebi, args.runtime)}
    if args.baseline_ebi:
        variants["baseline"] = args.baseline_ebi, args.baseline_runtime
    trials, iterations = (2, 256) if args.smoke else (16, 65536)
    random = Random(args.seed)
    programs, data = {}, {}
    for name, paths in variants.items():
        programs[name], data[name] = compile_trial(args, name, *paths)
    report = {"schema": "ebi.stack-calls.v1", "machine": host(args.cpu), "iterations": iterations,
              "cases": CASES, "variants": data, "seed": args.seed, "trials": trials,
              "counters": "include 128 warmup steps per case, excluded from time",
              "schedule": "nonpreemptive, no native grant, one creator on one pinned CPU"}
    firsts = [i % 2 for i in range(trials)]
    random.shuffle(firsts)
    try:
        os.sched_setaffinity(0, {args.cpu})
        for trial, first in enumerate(firsts):
            order = list(range(len(CASES)))
            random.shuffle(order)
            x, y = random.randrange(1, 251), random.randrange(1, 251)
            requests = "".join(f"{k} {iterations} {x} {y}\n" for k in order)
            values = set()
            for name in list(variants)[::-1 if first else 1]:
                raw = subprocess.run([programs[name]], input=requests, capture_output=True,
                                     text=True, timeout=90)
                check(raw.returncode == 0 and not raw.stderr, (name, raw.stderr, raw.stdout))
                for k, line in zip(order, raw.stdout.splitlines(), strict=True):
                    row = dict(zip(FIELDS, map(int, line.split()), strict=True))
                    check(row["case"] == k and row["cpu"] == args.cpu, row)
                    values.add(row["value"])
                    row.update(case=list(CASES)[k], trial=trial, x=x, y=y,
                               ns_per_step=row["elapsed_ns"] / iterations)
                    if name == "baseline":
                        for field in FIELDS[-3:]:
                            row[field] = None
                    data[name]["samples"].append(row)
            check(len(values) == 1, values)
    finally:
        os.sched_setaffinity(0, allowed)
    lines = ["Median nanoseconds per step. Each case includes the same integer recurrence.",
             "case " + " ".join(variants)]
    for item in data.values():
        item["median_ns_per_step"] = {
            case: median(r["ns_per_step"] for r in item["samples"] if r["case"] == case)
            for case in CASES}
    for case in CASES:
        lines.append(case + " " + " ".join(f"{v['median_ns_per_step'][case]:.3f}"
                                           for v in data.values()))
    (args.output / "calls.json").write_text(json.dumps(report, indent=2) + "\n")
    (args.output / "calls.txt").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
