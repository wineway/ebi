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
import sys
from tempfile import TemporaryDirectory
import time
from typing import NamedTuple

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import dispatch


class Program(NamedTuple):
    sources: tuple[Path, Path]
    host: Path
    entry: str
    peer: str
    extra_exports: tuple[str, ...] = ()


SCALAR = Program((HERE / "shipment.ebi", HERE / "freight.ebi"), HERE / "measure.cpp",
                 "ebi_8_shipment_quote_2", "ebi_7_freight_fee_2")
FIXTURES = HERE.parents[2] / "tests/llvm_lto_dispatch"
CHARGE = Program((FIXTURES / "wide.ebi", FIXTURES / "peer.ebi"), dispatch.HOST,
                 "ebi_4_wide_charge_1", "ebi_4_peer_cost_1", ("ebi_4_peer_round_step_3",))
FOLD = "ebi_4_wide_fold_3"
QUERY = "ebi_cpu_v1_4_wide"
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


def objects(work, mode, stage, indexed, program):
    sources = program.sources
    abis = [json.loads((work / f"{p.stem}.abi.json").read_bytes()) for p in sources]
    lto, profile = abis[0].get("lto"), abis[0].get("profile")
    public = ({program.entry}, {program.peer, *program.extra_exports})
    for source, abi, symbols in zip(sources, abis, public):
        opt = json.loads((work / f"{source.stem}.opt.json").read_bytes())
        exports = {e["symbol"] for e in abi["entries"] if e["visibility"] == "external"}
        if (exports != symbols or abi["optimization"] != 3 or abi["cpu"] != "x86-64" or
                abi["target"] != "x86_64-unknown-linux-gnu" or abi.get("lto") != lto or
                abi.get("profile") != profile or opt.get("profile") != profile or
                abi.get("cpu_dispatch") != opt.get("cpu_dispatch")):
            raise ValueError(f"inconsistent reports in {work}")
    routing = abis[0].get("cpu_dispatch")
    if program is CHARGE:
        variants = {tier: f"{FOLD}.{tier}" for tier in dispatch.TIERS}
        proofs = [r["length_limit"] for r in abis[0]["loop_versions"]
                  if r["applied"] and r["symbol"] == FOLD]
        if (not routing or routing["selector"] != QUERY or routing["limit"] != "avx512" or
                routing["minimum_length"] != 64 or proofs != [4294967297] or
                routing["kernels"] != [{"symbol": FOLD, **variants}] or
                abis[1].get("cpu_dispatch") or (lto and lto["selectors"] != [QUERY])):
            raise ValueError(f"unexpected reduction dispatch in {work}")
    if (stage != "plain") != bool(profile):
        raise ValueError(f"unexpected profile stage in {work}")
    if profile:
        digest = artifact(indexed)["sha256"] if stage == "use" else None
        if (profile["mode"] != stage or profile["pipeline"] != mode or not profile["functions"] or
                not re.fullmatch("[a-f0-9]{64}", profile["identity"]) or
                profile["sha256"] != digest):
            raise ValueError(f"profile mismatch in {work}")
        if stage == "use":
            # Ordinary builds can execute a private copy of fee inside shipment.
            observed = {f["symbol"] for f in profile["functions"] if f["observed"]}
            if not {program.entry, program.peer} <= observed:
                raise ValueError(f"missing profile observations in {work}")

    if mode == "ordinary":
        if lto:
            raise ValueError(f"unexpected LTO in {work}")
        paths = sorted(work / f"{p.stem}.o" for p in sources)
    else:
        modules = sources[:1] if mode == "full" else sources
        expected = sorted(p.stem + ".lto.obj" for p in modules)
        edge = {"module": sources[0].stem, "from": sources[1].stem, "symbol": program.peer}
        if (not lto or lto["mode"] != mode or sorted(lto["objects"]) != expected or
                lto["imports"] != [edge]):
            raise ValueError(f"unexpected LTO group in {work}")
        paths = [work / name for name in lto["objects"]]
    for obj in paths:
        if (b"__llvm_prf_cnts" in obj.read_bytes()) != (stage == "generate"):
            raise ValueError(f"unexpected instrumentation state for {obj}")
    return paths, profile, routing


def inspect(asm, program):
    def body(symbol):
        marker = f"<{symbol}>:\n"
        if asm.count(marker) != 1:
            raise ValueError(f"expected one definition of {symbol}")
        return asm.split(marker)[1].split("\n\n")[0]

    body(program.peer)
    if program is CHARGE:
        body(QUERY)
        for tier in dispatch.TIERS:
            body(f"{FOLD}.{tier}")
    batch = body("run_batch")
    calls = re.findall(r"^\s*([\da-f]+):\s+callq?\s+0x[\da-f]+ <([^>]+)>", batch, re.M)
    if (len(calls) != 3 or calls[1][1] != program.entry or calls[0][1] != calls[2][1] or
            "steady_clock" not in calls[0][1]):
        raise ValueError(f"unexpected calls in timed batch {calls}")
    start, quote, stop = (int(address, 16) for address, _ in calls)
    jumps = re.findall(r"^\s*([\da-f]+):\s+j\w+\s+0x([\da-f]+)", batch, re.M)
    if not any(start < int(dst, 16) <= quote < int(src, 16) < stop for src, dst in jumps):
        raise ValueError("the timed loop does not enclose the public entry call")
    return f"<{program.peer}>" in body(program.entry)


def build(args, mode, stage):
    program = args.program
    work = args.output / mode / stage
    indexed = work.parent / "train.profdata"
    options = [] if mode == "ordinary" else ["--lto", mode]
    if program is CHARGE:
        options.extend(["--cpu", "dispatch"])
    link = []
    if stage == "generate":
        options.append("--profile-generate")
        link = ["-Wl,-u,__llvm_profile_runtime", args.runtime]
    elif stage == "use":
        options.extend(["--profile-use", indexed])
    compile_ebi, _ = run(args.ebi, "build", *program.sources, "-O3", "--emit-llvm", "--opt-report",
                         *options, "-o", work)
    paths, profile, routing = objects(work, mode, stage, indexed, program)
    exe = work / "measure"
    link_host, _ = run(args.cxx, "-fno-lto", "-Wl,-z,now", args.output / "host.o",
                       *paths, *link, "-o", exe)
    disassemble, asm = run(args.objdump, "-d", "--no-show-raw-insn", exe, DEBUGINFOD_URLS="")
    (work / "linked.asm").write_text(asm)
    return {"build": compile_ebi, "link": link_host, "objdump": disassemble,
            "objects": [p.name for p in paths],
            "object_bytes": sum(p.stat().st_size for p in paths),
            "executable_bytes": exe.stat().st_size, "direct_fee_reference": inspect(asm, program),
            "profile": profile, "cpu_dispatch": routing, "samples": []}


def sample(work, seed, count, program, train=False):
    env = {"LLVM_PROFILE_FILE": str(work.parent / "train.profraw")} if train else {}
    if program is CHARGE:
        command, output = run(work / "measure", seed, count, **env)
        rows = dispatch.observations(output, "avx512", count)
        first = {r["length"]: r.pop("first_ns") for r in rows}
        steady = {r["length"]: r.pop("batch_ns") for r in rows}
        for i, row in enumerate(rows):
            row.update(seed=seed + i, initial_calls=1, warmup_calls=min(row["calls"], 8),
                       charge=row["sum"] // 3 + 11)
        selected, = {r["selected"] for r in rows if r["length"] >= 64}
        return {"command": command, "workload": {"lengths": rows, "selected": selected},
                "first_ns": {n: t for n, t in first.items() if t}, "batch_ns": steady}
    command, output = run(work / "measure", "train" if train else "evaluate", seed, count, **env)
    rows, large, inputs, outputs, elapsed = map(int, output.split())
    if rows != count or not 0 < large < rows or elapsed <= 0:
        raise ValueError(f"invalid sample from {work} {output}")
    workload = {"seed": seed, "calls": rows, "large_orders": large,
                "input_hash": f"{inputs:016x}", "output_hash": f"{outputs:016x}"}
    return {"command": command, "workload": workload, "batch_ns": elapsed}


def check_dispatch_counts(text, profile, workload):
    # Compare training counters with the actual host calls. A query alone
    # cannot establish that the selected kernel executed.
    printed = dict(re.findall(r"^  (\S+):\n(?:    .*\n)*?    Block counts: \[([\d, ]+)\]",
                              text, re.M))
    counters = {}
    for row in profile["functions"]:
        values = [int(n) for n in printed[row["record"]].split(",")]
        if len(values) != row["counters"] or any(values) != row["observed"]:
            raise ValueError(f"incorrect profile coverage for {row['record']}")
        if row["module"] == "wide":
            counters[row["symbol"]] = values
    work = {tier: 0 for tier in dispatch.TIERS}
    calls = eligible = queries = 0
    for row in workload["lengths"]:
        count = row["initial_calls"] + row["warmup_calls"] + row["calls"]
        work[row["selected"]] += row["length"] * count
        calls += count
        if row["length"] >= 64:
            eligible += count
            queries += 1
    if (calls not in counters[CHARGE.entry] or counters[QUERY] != [queries] or
            sorted(counters[FOLD]) != sorted([calls - eligible, eligible]) or
            max(counters[FOLD + ".dispatch"]) != eligible):
        raise ValueError("incorrect entry, dispatch or query counts")
    for tier, elements in work.items():
        if max(counters[f"{FOLD}.{tier}"]) != elements:
            raise ValueError(f"incorrect number of elements processed by {tier}")


def train(args, mode, count):
    root = args.output / mode
    data = build(args, mode, "generate")
    data["samples"].append(sample(root / "generate", TRAIN_SEED, count, args.program, train=True))
    raw, indexed = root / "train.profraw", root / "train.profdata"
    data["merge"], _ = run(args.profdata, "merge", raw, "-o", indexed)
    data["show"], text = run(args.profdata, "show", "--all-functions", "--counts", indexed)
    (root / "profile.txt").write_text(text)
    return data


def summarize_dispatch(runs):
    print("mode selected first_31 first_64", *dispatch.LENGTHS, "(median ns/call)")
    for name, data in runs.items():
        samples = data["samples"]
        plain = runs[name.partition("-")[0]]["samples"]
        selected, = {r["workload"]["selected"] for r in samples}
        first = {n: median(s["first_ns"][n] for s in samples) for n in (31, 64)}
        steady = {}
        for i, n in enumerate(dispatch.LENGTHS):
            times = [s["batch_ns"][n] / s["workload"]["lengths"][i]["calls"] for s in samples]
            ratios = [s["batch_ns"][n] / b["batch_ns"][n] for s, b in zip(samples, plain)]
            center = median(times)
            steady[n] = {"median_ns_per_call": center,
                         "mad_ns_per_call": median(abs(t - center) for t in times),
                         "median_paired_time_ratio": median(ratios)}
        data.update(selected=selected, median_first_ns=first, steady=steady)
        print(name, selected, *first.values(), *(f"{t['median_ns_per_call']:.2f}"
                                                for t in steady.values()))


def measure(args, report):
    runs = report["runs"]
    unit = "elements" if args.program is CHARGE else "calls"
    stride = len(dispatch.LENGTHS) if args.program is CHARGE else 1
    reference = None
    for mode in MODES:
        runs[mode] = build(args, mode, "plain")
        training = report["training"][mode] = train(args, mode, report["training_" + unit])
        use = runs[mode + "-pgo"] = build(args, mode, "use")
        if training["profile"]["identity"] != use["profile"]["identity"]:
            raise ValueError(f"profile identity changed for {mode}")
        workload = training["samples"][0]["workload"]
        if args.program is CHARGE:
            text = (args.output / mode / "profile.txt").read_text()
            check_dispatch_counts(text, use["profile"], workload)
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
            row = sample(work, EVALUATE_SEED + i * stride, report["evaluation_" + unit],
                         args.program)
            if reference is not None and row["workload"] != reference:
                raise ValueError(f"unequal workloads in round {i} for {name}")
            reference = row["workload"]
            runs[name]["samples"].append(row)

    if args.program is CHARGE:
        return summarize_dispatch(runs)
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
    program = args.program
    sources = [*program.sources, program.host, Path(__file__).resolve()]
    flags = []
    report = {"machine": machine(args), "smoke": args.smoke, "rounds": 2 if args.smoke else 16,
              "order_seed": ORDER_SEED, "order": [], "runs": {}, "training": {}}
    if program is CHARGE:
        sources.append(Path(dispatch.__file__).resolve())
        flags.append("-DEBI_DISPATCH_CHARGE")
        report.update(training_elements=32768 if args.smoke else 1048576,
                      evaluation_elements=65536 if args.smoke else 8388608)
    else:
        report.update(training_calls=32768 if args.smoke else 1048576,
                      evaluation_calls=65536 if args.smoke else 4194304)
    report["sources"] = {str(p): artifact(p) for p in sources}
    report["host"], _ = run(args.cxx, "-std=c++20", "-O3", "-march=x86-64", "-fno-lto",
                            *flags, "-c", program.host, "-o", args.output / "host.o")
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
    parser.add_argument("--dispatch", action="store_const", dest="program", const=CHARGE,
                        default=SCALAR, help="measure the CPU-dispatched wide:charge/1 reduction")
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
