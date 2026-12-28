"""Measure fixed-layout and dynamically converted orders through the same host ABI."""

import argparse
import json
import os
from pathlib import Path
from random import Random
import re
import shutil
from statistics import median
import struct
import sys
from tempfile import TemporaryDirectory


HERE = Path(__file__).resolve().parent
BENCH = HERE.parents[1]
sys.path.insert(0, str(BENCH))
from native import measure as baseline
from native.pgo.measure import artifact, run


SOURCE = BENCH / "ebi/bench_order.ebi"
ENTRY = "ebi_5_order_value_1"
IMPLEMENTATIONS = ("cpp", "ebi")
PATHS = ("direct", "dynamic")
INPUT_SEED, ORDER_SEED = 183607, 94514
TOOLS = ("ebi", "cxx", "objdump")
INPUT = struct.Struct("<QQIHBx")
OUTPUT = struct.Struct("<QQI")
FLAGS = ("-std=c++20", "-O3", "-march=x86-64", "-mno-red-zone", "-fno-lto",
         "-Wall", "-Wextra", "-Werror")


def contract(folder):
    abi, opt, allocation = (json.loads((folder / f"order.{ext}.json").read_bytes())
                            for ext in ("abi", "opt", "allocation"))
    [entry] = abi["entries"]
    [arg] = entry["parameters"]
    [claim] = abi["entry_contracts"]
    fields = [(f["name"], f["offset"], f["storage"]) for f in arg["fields"]]
    expected = [("id", 0, "ebi:u64()"), ("price", 8, "ebi:u64()"), ("quantity", 16, "ebi:u32()"),
                ("flags", 20, "ebi:u16()"), ("side", 22, "ebi:u8()")]
    if (abi["cpu"] != "x86-64" or abi["target"] != "x86_64-unknown-linux-gnu" or
            abi["optimization"] != 3 or abi["resource_context"] or abi["runtime_imports"] or
            entry["visibility"] != "external" or entry["symbol"] != ENTRY or
            entry["function"] != "order:value/1" or entry["tagged"] or
            entry["payload"] != {"type": "ebi:u128()", "bytes": 16, "alignment": 16,
                                 "passing": "caller-owned result slot"} or
            arg["tag"] != "order" or arg["passing"] != "pointer" or arg["alignment"] != 8 or
            arg["stride"] != INPUT.size or arg["bytes"] != INPUT.size or fields != expected):
        raise ValueError(f"unexpected order ABI {entry}")
    if (claim["symbol"] != ENTRY or claim["requirements"] != ["native", "zero_alloc"] or
            claim["gc_heap_words"] or claim["instruction_bound"] <= 0 or
            [claim] != opt["entry_contracts"] or [claim] != allocation["entry_contracts"]):
        raise ValueError(f"missing or inconsistent contract evidence {claim}")
    if "machine_bodies" in claim:
        [body] = claim["machine_bodies"]
        if (body["symbol"] != ENTRY or body["calls"] or body["frame_bytes"] != claim["frame_bytes"]
                or body["instructions"] != claim["instruction_bound"]):
            raise ValueError(f"unexpected machine body {body}")
    return claim


def inspect(assembly):
    def body(name):
        marker = f"<{name}>:\n"
        if assembly.count(marker) != 1:
            raise ValueError(f"expected one linked definition of {name}")
        return assembly.split(marker)[1].split("\n\n")[0]

    def calls(name):
        code = body(name)
        found = re.findall(r"^\s*([\da-f]+):\s+callq?\s+(?:0x)?[\da-f]+ <([^>]+)>", code, re.M)
        if len(found) != len(re.findall(r"\bcallq?\s", code)):
            raise ValueError(f"indirect call in {name}")
        return found

    if (calls(ENTRY) or not re.search(r"\bmulq?\s", body(ENTRY)) or
            [name for _, name in calls("convert_order")] != [ENTRY] or
            re.search(r"\bi?mulq?\s", body("convert_order"))):
        raise ValueError("expected a leaf multiply and a converting adapter calling that leaf")
    result = {}
    for path, target in (("direct", ENTRY), ("dynamic", "convert_order")):
        name = "run_" + path
        edges = calls(name)
        if (len(edges) != 3 or edges[1][1] != target or edges[0][1] != edges[2][1] or
                "steady_clock" not in edges[0][1]):
            raise ValueError(f"incorrect timed calls in {name} {edges}")
        start, call, stop = (int(pc, 16) for pc, _ in edges)
        jumps = re.findall(r"^\s*([\da-f]+):\s+j\w+\s+(?:0x)?([\da-f]+)", body(name), re.M)
        if not any(start < int(dst, 16) <= call < int(src, 16) < stop for src, dst in jumps):
            raise ValueError(f"missing loop around {target}")
        result[path] = [name, target] + ([ENTRY] if path == "dynamic" else [])
    return result


def build(args):
    root = args.output
    order = root / "order.ebi"
    source = SOURCE.read_text().replace("-module(bench_order).", "-module(order).")
    order.write_text(source.replace("-spec value", "-check({value/1, [native, zero_alloc]}).\n"
                                    "-spec value"))
    ebi = root / "ebi"
    compile_ebi, _ = run(args.ebi, "build", order, "-O3", "--emit-llvm", "--opt-report",
                         "--allocation-report", "-o", ebi)
    cpp = root / "cpp"
    cpp.mkdir()
    compile_cpp, _ = run(args.cxx, *FLAGS, "-c", HERE / "value.cpp", "-o", cpp / "order.o")
    host, _ = run(args.cxx, *FLAGS, "-c", HERE / "measure.cpp", "-o", root / "host.o")
    builds = {"host": host, "cpp": {"compile": compile_cpp},
              "ebi": {"compile": compile_ebi, "contract": contract(ebi)}}
    for name in IMPLEMENTATIONS:
        folder = root / name
        exe = folder / "measure"
        link, _ = run(args.cxx, "-fno-lto", "-Wl,-z,now", root / "host.o", folder / "order.o",
                      "-o", exe)
        dump, assembly = run(args.objdump, "-d", "--no-show-raw-insn", exe, DEBUGINFOD_URLS="")
        (folder / "linked.asm").write_text(assembly)
        builds[name].update(link=link, disassemble=dump, paths=inspect(assembly))
    return builds


def corpus(root, seed, count):
    random = Random(seed)
    source, answers = root / f"{seed}.orders", root / f"{seed}.answers"
    with source.open("wb") as inputs, answers.open("wb") as outputs:
        for _ in range(count):
            fields = [random.getrandbits(width) for width in (64, 64, 32, 16, 8)]
            value = fields[1] * fields[2]
            inputs.write(INPUT.pack(*fields))
            outputs.write(OUTPUT.pack(value & ((1 << 64) - 1), value >> 64, 0))
    return source, answers


def sample(exe, path, files, count, sweeps):
    cmd, raw = run(exe, path, *files, count, sweeps)
    rows, warmup, *times = map(int, raw.split())
    if rows != count or len(times) != sweeps or min(warmup, *times) <= 0:
        raise ValueError(f"invalid measurement {raw}")
    return {"command": cmd, "warmup_ns": warmup, "warmup_calls": rows, "timed_ns": times,
            "calls": rows * sweeps, "verified_rows": rows * (sweeps + 1),
            "ns_per_call": sum(times) / (rows * sweeps)}


def summarize(pairs):
    ratios = sorted(r["ebi"]["ns_per_call"] / r["cpp"]["ns_per_call"] for r in pairs)
    mid = median(ratios)
    summary = {"pairs": len(pairs), "median_time_ratio": mid,
               "mad_time_ratio": median(abs(x - mid) for x in ratios),
               "median_throughput_ratio": median(1 / x for x in ratios),
               "median_interval": [ratios[3], ratios[-4]] if len(pairs) == 16 else None}
    for name in IMPLEMENTATIONS:
        times = [r[name]["ns_per_call"] for r in pairs]
        center = median(times)
        summary[name] = {"median_ns_per_call": center,
                         "mad_ns_per_call": median(abs(t - center) for t in times),
                         "median_calls_per_second": median(1e9 / t for t in times)}
    return summary


def measure(args):
    tools = {}
    for name in TOOLS:
        tool = getattr(args, name)
        tools[name] = {"path": str(tool), "version": run(tool, "--version")[1].strip(),
                       **artifact(tool)}
    if not re.search(r"\bclang version 21\.1\.", tools["cxx"]["version"]):
        raise ValueError("the C++ control requires Clang 21.1")
    root = args.output
    rounds, rows, sweeps = (2, 4096, 2) if args.smoke else (16, 65536, 8)
    sources = (SOURCE, HERE / "measure.cpp", HERE / "order.hpp", HERE / "value.cpp",
               Path(__file__).resolve(), HERE.parent / "measure.py", HERE.parent / "pgo/measure.py")
    report = {"schema": "ebi.order-entries.v1", "smoke": args.smoke, "rounds": rounds,
              "rows_per_sweep": rows, "timed_sweeps": sweeps, "order_seed": ORDER_SEED,
              "host": baseline.host(args.pin), "git_head": baseline.commit(), "tools": tools,
              "sources": {str(p.relative_to(BENCH)): artifact(p) for p in sources},
              "builds": build(args), "clock": "std::chrono::steady_clock",
              "input": "Uniform full-width id, price, quantity, flags and side. One seed per pair.",
              "input_format": INPUT.format, "answer_format": OUTPUT.format,
              "checks": "Every u128 result and status verified after every sweep.",
              "excluded": ["startup", "preflight", "warmup", "input setup", "verification", "I/O"],
              "interval": "4th to 13th ordered paired time ratios of 16. Nominal coverage "
                          "97.87% for independent continuous identically distributed pairs.",
              "workloads": [], "samples": {p: [] for p in PATHS}}
    random = Random(ORDER_SEED)
    for i in range(rounds):
        seed = INPUT_SEED + i
        files = corpus(root, seed, rows)
        paths = random.sample(PATHS, len(PATHS))
        report["workloads"].append({"seed": seed, "inputs": files[0].name,
                                    "answers": files[1].name, "paths": paths})
        for path in paths:
            order = random.sample(IMPLEMENTATIONS, len(IMPLEMENTATIONS))
            pair = {"seed": seed, "order": order}
            for name in order:
                pair[name] = sample(root / name / "measure", path, files, rows, sweeps)
            report["samples"][path].append(pair)
    report["summary"] = {p: summarize(pairs) for p, pairs in report["samples"].items()}
    report["artifacts"] = {str(p.relative_to(root)): artifact(p)
                           for p in sorted(root.rglob("*")) if p.is_file()}
    (root / "results.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS {rounds} pairs per path, {rows * sweeps} timed calls per implementation per pair")
    if not args.smoke:
        print("path cpp_ns_per_call ebi_ns_per_call paired_time_ratio")
        for path, item in report["summary"].items():
            print(path, *(f"{item[k]['median_ns_per_call']:.3f}" for k in IMPLEMENTATIONS),
                  f"{item['median_time_ratio']:.3f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for tool in TOOLS:
        parser.add_argument("--" + tool, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--pin", type=int, default=min(os.sched_getaffinity(0)))
    parser.add_argument("--smoke", action="store_true")
    args = parser.parse_args()
    for name in TOOLS:
        path = shutil.which(getattr(args, name))
        if not path:
            parser.error(f"cannot locate --{name}")
        setattr(args, name, Path(path).absolute())
    if args.pin not in os.sched_getaffinity(0):
        parser.error("select an available logical CPU with --pin")
    os.sched_setaffinity(0, {args.pin})
    args.output = args.output.resolve()
    args.output.mkdir(exist_ok=True, parents=True)
    if args.smoke:
        with TemporaryDirectory(prefix="entries-smoke-", dir=args.output) as work:
            args.output = Path(work)
            measure(args)
    elif any(args.output.iterdir()):
        parser.error("use an empty --output directory for each run")
    else:
        measure(args)


if __name__ == "__main__":
    main()
