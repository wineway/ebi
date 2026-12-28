"""Train LLVM profiles and compare six Ebi builds on paired, held-out inputs."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import re
import shutil
from statistics import median
import subprocess
from tempfile import TemporaryDirectory
import time

HERE = Path(__file__).resolve().parent
SOURCES = (HERE / "shipment.ebi", HERE / "freight.ebi")
HOST = HERE / "measure.cpp"
QUOTE = "ebi_8_shipment_quote_2"
FEE = "ebi_7_freight_fee_2"
MODES = ("ordinary", "thin", "full")
TRAIN_SEED, EVALUATE_SEED, ORDER_SEED = 70781, 311021, 9791


def artifact(path):
    return {"bytes": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def run(*args, **env):
    argv = list(map(str, args))
    start = time.perf_counter_ns()
    result = subprocess.run(argv, check=True, text=True, stdout=subprocess.PIPE,
                            env={**os.environ, **env}, timeout=180)
    elapsed = time.perf_counter_ns() - start
    return {"argv": argv, "env": env, "wall_ns": elapsed}, result.stdout


def machine(args):
    processors = Path("/proc/cpuinfo").read_text().strip().split("\n\n")
    rows = [dict(map(str.strip, line.split(":", 1)) for line in block.splitlines() if ":" in line)
            for block in processors]
    cpu = next(r for r in rows if r["processor"] == str(args.pin))
    governor = Path(f"/sys/devices/system/cpu/cpu{args.pin}/cpufreq/scaling_governor")
    mems = next(s.split()[1] for s in Path("/proc/self/status").read_text().splitlines()
                if s.startswith("Mems_allowed_list:"))
    tools = {}
    for name in ("ebi", "cxx", "objdump", "profdata"):
        tool = getattr(args, name)
        tools[name] = {"path": str(tool), "version": run(tool, "--version")[1].strip()}
    tools["ebi"].update(artifact(args.ebi))
    tools["runtime"] = {"path": str(args.runtime), **artifact(args.runtime)}
    return {"kernel": platform.release(), "python": platform.python_version(), "tools": tools,
            "pin": args.pin, "threads": 1, "model": cpu["model name"], "flags": cpu["flags"],
            "memory_nodes_allowed": mems,
            "governor": governor.read_text().strip() if governor.is_file() else None}


def objects(work, mode, stage, indexed):
    abis = [json.loads((work / f"{p.stem}.abi.json").read_bytes()) for p in SOURCES]
    lto, profile = abis[0].get("lto"), abis[0].get("profile")
    for source, abi, symbol in zip(SOURCES, abis, (QUOTE, FEE)):
        opt = json.loads((work / f"{source.stem}.opt.json").read_bytes())
        exports = [e["symbol"] for e in abi["entries"] if e["visibility"] == "external"]
        if (exports != [symbol] or abi["optimization"] != 3 or abi["cpu"] != "x86-64" or
                abi["target"] != "x86_64-unknown-linux-gnu" or abi.get("lto") != lto or
                abi.get("profile") != profile or opt.get("profile") != profile):
            raise ValueError(f"inconsistent reports in {work}")
    if (stage != "plain") != bool(profile):
        raise ValueError(f"unexpected profile stage in {work}")
    if profile:
        digest = artifact(indexed)["sha256"] if stage == "use" else None
        if (profile["mode"] != stage or profile["pipeline"] != mode or not profile["functions"] or
                not re.fullmatch("[a-f0-9]{64}", profile["identity"]) or profile["sha256"] != digest):
            raise ValueError(f"profile mismatch in {work}")
        if stage == "use":
            # Ordinary builds can execute a private copy of fee inside shipment.
            observed = {f["symbol"] for f in profile["functions"] if f["observed"]}
            if not {QUOTE, FEE} <= observed:
                raise ValueError(f"missing profile observations in {work}")

    if mode == "ordinary":
        if lto:
            raise ValueError(f"unexpected LTO in {work}")
        paths = sorted(work / f"{p.stem}.o" for p in SOURCES)
    else:
        modules = SOURCES[:1] if mode == "full" else SOURCES
        expected = sorted(p.stem + ".lto.obj" for p in modules)
        edge = {"module": "shipment", "from": "freight", "symbol": FEE}
        if (not lto or lto["mode"] != mode or sorted(lto["objects"]) != expected or
                lto["imports"] != [edge]):
            raise ValueError(f"unexpected LTO group in {work}")
        paths = [work / name for name in lto["objects"]]
    return paths, profile


def inspect(asm):
    def body(symbol):
        marker = f"<{symbol}>:\n"
        if asm.count(marker) != 1:
            raise ValueError(f"expected one definition of {symbol}")
        return asm.split(marker)[1].split("\n\n")[0]

    body(FEE)
    batch = body("run_batch")
    calls = re.findall(r"^\s*([\da-f]+):\s+callq?\s+0x[\da-f]+ <([^>]+)>", batch, re.M)
    if (len(calls) != 3 or calls[1][1] != QUOTE or calls[0][1] != calls[2][1] or
            "steady_clock" not in calls[0][1]):
        raise ValueError(f"unexpected calls in timed batch {calls}")
    start, quote, stop = (int(address, 16) for address, _ in calls)
    jumps = re.findall(r"^\s*([\da-f]+):\s+j\w+\s+0x([\da-f]+)", batch, re.M)
    if not any(start < int(dst, 16) <= quote < int(src, 16) < stop for src, dst in jumps):
        raise ValueError("the timed loop does not enclose the quote call")
    return f"<{FEE}>" in body(QUOTE)


def build(args, mode, stage):
    work = args.output / mode / stage
    indexed = work.parent / "train.profdata"
    options = [] if mode == "ordinary" else ["--lto", mode]
    link = []
    if stage == "generate":
        options.append("--profile-generate")
        link = ["-Wl,-u,__llvm_profile_runtime", args.runtime]
    elif stage == "use":
        options.extend(["--profile-use", indexed])
    compile_ebi, _ = run(args.ebi, "build", *SOURCES, "-O3", "--emit-llvm", "--opt-report",
                         *options, "-o", work)
    paths, profile = objects(work, mode, stage, indexed)
    exe = work / "measure"
    link_host, _ = run(args.cxx, "-fno-lto", "-Wl,-z,now", args.output / "host.o",
                       *paths, *link, "-o", exe)
    disassemble, asm = run(args.objdump, "-d", "--no-show-raw-insn", exe, DEBUGINFOD_URLS="")
    (work / "linked.asm").write_text(asm)
    return {"build": compile_ebi, "link": link_host, "objdump": disassemble,
            "objects": [p.name for p in paths],
            "object_bytes": sum(p.stat().st_size for p in paths),
            "executable_bytes": exe.stat().st_size, "direct_fee_reference": inspect(asm),
            "profile": profile, "samples": []}


def sample(work, seed, count, train=False):
    env = {"LLVM_PROFILE_FILE": str(work.parent / "train.profraw")} if train else {}
    command, output = run(work / "measure", "train" if train else "evaluate", seed, count, **env)
    rows, large, inputs, outputs, elapsed = map(int, output.split())
    if rows != count or not 0 < large < rows or elapsed <= 0:
        raise ValueError(f"invalid sample from {work} {output}")
    workload = {"seed": seed, "calls": rows, "large_orders": large,
                "input_hash": f"{inputs:016x}", "output_hash": f"{outputs:016x}"}
    return {"command": command, "workload": workload, "batch_ns": elapsed}


def train(args, mode, count):
    root = args.output / mode
    data = build(args, mode, "generate")
    data["samples"].append(sample(root / "generate", TRAIN_SEED, count, train=True))
    raw, indexed = root / "train.profraw", root / "train.profdata"
    data["merge"], _ = run(args.profdata, "merge", raw, "-o", indexed)
    data["show"], text = run(args.profdata, "show", "--all-functions", "--counts", indexed)
    (root / "profile.txt").write_text(text)
    return data


def measure(args, report):
    runs = report["runs"]
    reference = None
    for mode in MODES:
        runs[mode] = build(args, mode, "plain")
        training = report["training"][mode] = train(args, mode, report["training_calls"])
        use = runs[mode + "-pgo"] = build(args, mode, "use")
        if training["profile"]["identity"] != use["profile"]["identity"]:
            raise ValueError(f"profile identity changed for {mode}")
        workload = training["samples"][0]["workload"]
        if reference is not None and workload != reference:
            raise ValueError(f"unequal training workload for {mode}")
        reference = workload

    rng = random.Random(ORDER_SEED)
    for i in range(report["rounds"]):
        order = list(runs)
        rng.shuffle(order)
        report["order"].append(order)
        reference = None
        for name in order:
            mode, _, pgo = name.partition("-")
            work = args.output / mode / ("use" if pgo else "plain")
            row = sample(work, EVALUATE_SEED + i, report["evaluation_calls"])
            if reference is not None and row["workload"] != reference:
                raise ValueError(f"unequal workloads in round {i} for {name}")
            reference = row["workload"]
            runs[name]["samples"].append(row)

    print("mode build_ms link_ms object_bytes executable_bytes",
          "median_ns_per_call paired_time_ratio")
    for name, data in runs.items():
        base = runs[name.partition("-")[0]]["samples"]
        times = [r["batch_ns"] / report["evaluation_calls"] for r in data["samples"]]
        ratios = [r["batch_ns"] / b["batch_ns"] for r, b in zip(data["samples"], base)]
        data["median_ns_per_call"] = center = median(times)
        data["mad_ns_per_call"] = median(abs(t - center) for t in times)
        data["median_paired_time_ratio"] = ratio = median(ratios)
        print(name, f"{data['build']['wall_ns'] / 1e6:.1f}", f"{data['link']['wall_ns'] / 1e6:.1f}",
              data["object_bytes"], data["executable_bytes"], f"{center:.3f}", f"{ratio:.3f}")


def execute(args):
    report = {"machine": machine(args), "smoke": args.smoke, "rounds": 2 if args.smoke else 16,
              "training_calls": 32768 if args.smoke else 1048576,
              "evaluation_calls": 65536 if args.smoke else 4194304,
              "order_seed": ORDER_SEED, "order": [], "runs": {}, "training": {},
              "sources": {str(p): artifact(p) for p in (*SOURCES, HOST, Path(__file__).resolve())}}
    report["host"], _ = run(args.cxx, "-std=c++20", "-O3", "-march=x86-64", "-fno-lto",
                            "-c", HOST, "-o", args.output / "host.o")
    measure(args, report)
    report["artifacts"] = {str(p.relative_to(args.output)): artifact(p)
                           for p in sorted(args.output.rglob("*")) if p.is_file()}
    (args.output / "results.json").write_text(json.dumps(report, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    tools = ("ebi", "cxx", "objdump", "profdata")
    for name in tools:
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--pin", type=int, default=min(os.sched_getaffinity(0)))
    parser.add_argument("--smoke", action="store_true")
    args = parser.parse_args()
    for name in tools:
        tool = shutil.which(getattr(args, name))
        if tool is None:
            parser.error(f"cannot find executable for --{name}")
        setattr(args, name, Path(tool).absolute())
    args.runtime = args.runtime.resolve()
    if not args.runtime.is_file():
        parser.error("--runtime needs the LLVM profile runtime archive")
    if args.pin not in os.sched_getaffinity(0):
        parser.error("--pin needs an available logical CPU")
    os.sched_setaffinity(0, {args.pin})
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    if args.smoke:
        with TemporaryDirectory(prefix="pgo-smoke-", dir=args.output) as work:
            args.output = Path(work)
            execute(args)
    elif any(args.output.iterdir()):
        parser.error("use an empty --output directory for each run")
    else:
        execute(args)


if __name__ == "__main__":
    main()
