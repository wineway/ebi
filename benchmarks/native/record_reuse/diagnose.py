"""Compare C++ helper placement separately from compiler revision measurements."""

import argparse
import csv
import difflib
import gzip
import json
from math import ceil
import os
from pathlib import Path
from random import Random
import re
import shutil

from pairs import (WORKLOADS, PILOT_SWEEPS, ROUNDS, ROWS, TARGET_NS, median, machine, stats,
                   consistent, sample, save, turn_count)
from measure import HERE, ROOT, FLAGS, LINK, execute, fingerprint
from costs import BATCH, PREVIOUS, check, inspect_host, linked, decode, walk, observe

ROLES = ("E", "C", "R", "P")
CASES = (*WORKLOADS, "early", "abi")
SEEDS = {"pilot": 700417, "sample": 700819}
PAIRS = ("R/C", "P/R", "P/C", "E/P", "E/C")


def variant(code, role):
    for expected in ("HELPER Location locate(", "HELPER int put(",
                     "const auto [found, which, f] = locate(table, key, h);"):
        check(code.count(expected) == 1, expected)
    text = code.replace("HELPER Location locate(", "[[gnu::noinline]] Location locate(")
    text = text.replace("HELPER int put(", "[[gnu::always_inline]] inline int put(")
    if role == "P":
        start = text.index("[[gnu::noinline]] Location locate(")
        end = text.index("[[gnu::always_inline]] inline int put(")
        body = text[start:end].replace("Location locate(", "void locate(Location* out, ")
        body, hits = re.subn(r"return ({.+});", r"return void(*out = Location\1);", body)
        check(hits == 5, hits)
        text = text[:start] + body + text[end:]
        text = text.replace("const auto [found, which, f] = locate(table, key, h);",
                            "Location result;\n    locate(&result, table, key, h);\n"
                            "    const auto [found, which, f] = result;")
    return text


def prepare(base, root):
    metadata = json.loads((base / "verified.json").read_text())
    for rel, expected in metadata["sources"].items():
        check(fingerprint(ROOT / rel) == expected, rel)
    for rel, expected in metadata["artifacts"].items():
        check(fingerprint(base / rel) == expected, rel)
    opt = json.loads((base / "batch/candidate/reuse.opt.json").read_text())
    check([e["symbol"] for e in opt["record_reuse"]] == [BATCH], "expected active batch")
    tools = metadata["tools"]
    for key in ("cxx", "objdump"):
        tool = tools[key]
        check(fingerprint(Path(tool["path"]))["sha256"] == tool["sha256"], key)
    cxx, objdump = (tools[k]["path"] for k in ("cxx", "objdump"))
    commands = []

    def run(*args):
        command, result = execute(*args)
        commands.append(command)
        return result

    source = (HERE / "reference.cpp").read_text()
    for role in ROLES:
        folder = root / role
        folder.mkdir(parents=True)
        obj = folder / "reuse.o"
        if role in ("E", "C"):
            original = base / "batch" / ("candidate" if role == "E" else "cpp")
            shutil.copy(original / "reuse.o", obj)
            if role == "E":
                shutil.copy(original / "reuse.abi.json", folder / "reuse.abi.json")
        else:
            src = folder / "reference.cpp"
            result = variant(source, role)
            src.write_text(result)
            diff = difflib.unified_diff(source.splitlines(True), result.splitlines(True),
                                        "reference.cpp", role + "/reference.cpp")
            (folder / "delta.patch").write_text("".join(diff))
            run(cxx, *FLAGS, "-I", HERE, "-c", src, "-o", obj)
        for name in ("host", "trace"):
            run(cxx, *LINK, base / (name + ".o"), obj, "-o", folder / name)
            if role in ("E", "C"):
                check((folder / name).read_bytes() == (original / name).read_bytes(), role)
        symbols = run(objdump, "-t", obj)
        check("*UND*" not in symbols, symbols)
        host = run(objdump, "-d", "--no-show-raw-insn", folder / "host")
        inspect_host(host)
        (folder / "linked.asm").write_text(host)
        dump = run(objdump, "-d", "--no-show-raw-insn", "--x86-asm-syntax=intel", obj)
        (folder / "kernel.txt").write_text(dump)
    save(root / "compile.json", {"verified": fingerprint(base / "verified.json"),
                                 "commands": commands, "tools": tools})


def audit(root):
    objdump = json.loads((root / "compile.json").read_text())["tools"]["objdump"]["path"]
    paths = {}
    for role in ROLES:
        folder = root / role
        obj = folder / "reuse.o"
        exports = {obj: {BATCH, PREVIOUS}} if role != "E" else None
        linked(objdump, folder / "host", [obj], exports=exports)
        code = linked(objdump, folder / "trace", [obj], exports=exports)
        paths[role] = {}
        for case in CASES:
            n = turn_count("batch", case)
            _, raw = execute(folder / "trace", case, n, 2882, 0)
            with gzip.open(folder / (case + ".trace.gz"), "wt") as log:
                log.write(raw)
            if role in ("E", "C"):
                paths[role][case] = observe(code, raw, case, n, role == "E" and case != "retained",
                                            role == "C", False)
                continue
            words = 12 if case == "retained" else 6
            expected, trace = raw.split("case ")
            frame, status, values = decode(code, trace, words)
            check(status == int(expected.split()[4]), case)
            check(values == [int(s, 16) for s in expected.split()[5:]], case)
            check(frame.name == (PREVIOUS if words == 12 else BATCH), case)
            check(not frame.touches(frame.regs["rdx"], 48), case)
            check(frame.extent(frame.regs["rdi"], 8 * words) ==
                  ([] if status else list(range(8 * words))), case)
            calls = list(walk(frame))[1:]
            check(len(calls) == (1 if case == "early" else n), case)
            for call in calls:
                check("6locateE" in call.name, call.name)
                if role == "P":
                    check(not call.touches(call.regs["rsi"], 48), call.name)
                    check(call.extent(call.regs["rdi"], 16) == [0, 1, *range(8, 16)], call.name)
                else:
                    check(not call.touches(call.regs["rdi"], 48), call.name)
                    i = call.start + call.instructions
                    operands = [code[pc][3] for pc in frame.pcs[i:i + 5]]
                    check(any("al" in s for s in operands) and any("rdx" in s for s in operands),
                          operands)
            paths[role][case] = {"instructions": frame.instructions, "traffic": frame.traffic(),
                                "peak_stack": frame.peak_stack, "calls": len(calls)}
    for case in CASES:
        consistent({r: sample(root / r, case, turn_count("batch", case), 1346387, 512, 0)
                    for r in ROLES})
    save(root / "audit.json", paths)


def schedule(phase):
    rng = Random(SEEDS[phase])
    return [{"case": case, "round": i + 1, "seed": rng.getrandbits(64),
             "order": "".join(rng.sample(ROLES, len(ROLES)))}
            for i in range(1 if phase == "pilot" else ROUNDS)
            for case in rng.sample(CASES, len(CASES))]


def score(path):
    with path.open() as f:
        rows = csv.DictReader(f)
        groups = {case: [] for case in CASES}
        sweeps = {}
        for phase in SEEDS:
            for expected in schedule(phase):
                row = next(rows)
                case = expected["case"]
                check(all(row[k] == str(v) for k, v in expected.items()), row)
                check(row["phase"] == phase and int(row["rows"]) == ROWS, row)
                n = 1 if case == "early" else turn_count("batch", case)
                check(int(row["attempts"]) == n * ROWS, row)
                if phase == "sample":
                    count = sweeps.setdefault(case, int(row["sweeps"]))
                    check(count == int(row["sweeps"]) > 0, row)
                    groups[case].append(row)
        check(next(rows, None) is None, "extra samples")
    results = {}
    for case, group in groups.items():
        results[case] = {pair: stats([int(row[pair[0]]) / int(row[pair[2]]) for row in group])
                         for pair in PAIRS}
    return results


def measure(root, cpu):
    files = {p: fingerprint(p) for p in root.rglob("*") if p.is_file()}
    save(root / "plan.json", {"driver": fingerprint(Path(__file__)), "roles": ROLES, "seed": SEEDS, "cases": CASES, "rounds": ROUNDS,
                              "rows": ROWS, "target_ns": TARGET_NS, "pilot": PILOT_SWEEPS,
                              "comparisons": PAIRS, "host": machine(cpu),
                              "files": {str(k.relative_to(root)): v for k, v in files.items()}})
    sweeps = {}
    path = root / "diagnostic.csv"
    with path.open("x") as output, (root / "raw.jsonl").open("x") as raw:
        writer = csv.writer(output, lineterminator="\n")
        writer.writerow(["phase", "case", "round", "seed", "order", "rows", "attempts", "sweeps",
                         "input_hash", "answer_hash", *ROLES])
        for phase in SEEDS:
            jobs = schedule(phase)
            save(root / f"{phase}.json", {"jobs": jobs, "sweeps": sweeps})
            for job in jobs:
                case = job["case"]
                n = turn_count("batch", case)
                repeats = PILOT_SWEEPS if phase == "pilot" else sweeps[case]
                data = {r: sample(root / r, case, n, job["seed"], ROWS, repeats)
                        for r in job["order"]}
                consistent(data)
                check(all(s["cpu_start"] == s["cpu_stop"] == cpu for s in data.values()), job)
                print(json.dumps({"phase": phase, **job, "results": data}), file=raw, flush=True)
                common = data["E"]
                writer.writerow([phase, case, job["round"], job["seed"], job["order"], ROWS,
                                 common["attempts"], repeats, common["input_hash"],
                                 common["answer_hash"], *(sum(data[r]["timed_ns"]) for r in ROLES)])
                if phase == "pilot":
                    sweeps[case] = ceil(TARGET_NS / min(median(v["timed_ns"]) for v in data.values()))
    check(all(fingerprint(p) == sha for p, sha in files.items()), "diagnostic artifacts changed")
    results = score(path)
    save(root / "ratios.json", results)
    for case, ratios in results.items():
        print(case, *(f"{k} {r['median']:.4f} [{r['lower']:.4f}, {r['upper']:.4f}]"
                      for k, r in ratios.items()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", type=Path, help="verified full comparison")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--rescore", type=Path)
    args = parser.parse_args()
    if args.rescore:
        return print(json.dumps(score(args.rescore), indent=2))
    if args.base is None or args.output is None or args.cpu is None:
        parser.error("a new comparison requires --base, --output and --cpu")
    root = args.output.absolute()
    root.mkdir(parents=True)
    os.environ["DEBUGINFOD_URLS"] = ""
    prepare(args.base.absolute(), root)
    audit(root)
    original = os.sched_getaffinity(0)
    check(args.cpu in original, args.cpu)
    try:
        os.sched_setaffinity(0, {args.cpu})
        measure(root, args.cpu)
    finally:
        os.sched_setaffinity(0, original)


if __name__ == "__main__":
    main()
