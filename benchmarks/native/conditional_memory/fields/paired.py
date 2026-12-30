"""Exercise the retained entry and a mixed-width slice in adversarial input orders."""

import argparse
import gzip
import json
import os
from pathlib import Path
import random
import re
import shutil
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from compare import check, entry_signature, measure, ordered
from variant_local import function_ir
from costs import BATCH, PREVIOUS, inspect_host, linked
from schedule.stereo import order_template
from time_pairs import jobs, pairs, verify


SOURCE = measure.ROOT / "tests/conditional_memory/tracks.ebi"
FAMILIES = {"table": (["baseline", "candidate", "cpp"], ("peel", "steady", "early")),
            "slice": (["baseline", "candidate"], ("track", "short"))}
CELLS = {f"{name}/{order}": group for group, (_, names) in FAMILIES.items() for name in names
         for order in ("original", "grouped", "alternating", "placebo")}


def prepare(root, primary):
    info, before = verify(primary)
    tools = info["tools"]
    root.mkdir(parents=True)
    (root / "ordered.hpp").write_text(order_template())
    host = HERE / "driver.cpp"
    run = measure.execute
    cxx, tool = tools["cxx"]["path"], tools["objdump"]["path"]
    for group, (roles, _) in FAMILIES.items():
        table = group == "table"
        callers = {}
        for image in ("order-host", "count-host"):
            flags = [] if table else ["-DTRACKS"]
            if image == "count-host":
                flags.append("-DEBI_COUNT_EVENTS")
            callers[image] = root / f"{group}-{image}.o"
            run(cxx, *measure.FLAGS, "-I", root, "-I", HERE.parent, "-I", measure.HERE,
                "-I", measure.FIXTURES, *flags, "-c", host, "-o", callers[image])
        symbols = {}
        for role in roles:
            dest = root / group / "batch" / role
            if table:
                dest.mkdir(parents=True)
                obj = dest / "reuse.o"
                base = primary / "batch" / role
                shutil.copyfile(base / obj.name, obj)
                if role != "cpp":
                    ref = primary / "mirror-baseline/batch/candidate" if role == "baseline" else base
                    shutil.copyfile(ref / "reuse.abi.json", dest / "reuse.abi.json")
                caller = [primary / "shared.o"]
            else:
                run(tools[role]["path"], "build", SOURCE, "-O3", "--emit-llvm", "-o", dest)
                obj = dest / "tracks.o"
                caller = []
            if role != "cpp":
                symbols[role] = entry_signature(obj)
                if not table:
                    symbols[role] = (symbols[role], obj.with_suffix(".before.ll").read_bytes())
                    body = function_ir(obj.with_suffix(".ll").read_text(), "ebi_6_tracks_track_3")
                    check(len(re.findall(r" = load i(?:16|32), ptr ", body)) ==
                          (3 if role == "candidate" else 6), body)
            for image, runner in callers.items():
                binary = dest / image
                run(cxx, *measure.LINK, *caller, runner, obj, "-o", binary)
                linked(tool, binary, [obj], exports={obj: {BATCH, PREVIOUS}} if role == "cpp" else None)
                _, asm = run(tool, "-d", "--no-show-raw-insn", binary)
                if table:
                    inspect_host(asm)
                else:
                    body = asm.split("<run_track>:\n")[1].split("\n\n")[0]
                    targets = re.findall(r"\bcallq?\s+0x[0-9a-f]+ <([^>]+)>", body)
                    check(len(targets) == 3 and targets[0] == targets[2] and
                          "steady_clock" in targets[0] and targets[1] == "ebi_6_tracks_track_3", body)
        check(symbols["baseline"] == symbols["candidate"], group)
    for cell, group in CELLS.items():
        ordered(root / group, cell, measure.SEED, 0, FAMILIES[group][0])
    check(verify(primary)[1] == before, "changed primary inputs")
    return {str(p): measure.fingerprint(p) for p in
            [SOURCE, host, Path(__file__), *sorted(root.rglob("*"))] if p.is_file()}


def schedule(phase):
    rng = random.Random(pairs.SEEDS[phase] + 593307)
    for row in jobs(phase, ["candidate", "cpp", "baseline"]):
        if row["cell"] != "batch/retained":
            continue
        for cell in rng.sample(list(CELLS), len(CELLS)):
            roles = FAMILIES[CELLS[cell]][0]
            yield {**row, "cell": cell, "order": rng.sample(roles, len(roles))}


def replay(root, cpu, counters=False):
    os.sched_setaffinity(0, {cpu})
    for phase in (["counters"] if counters else ["initial", "retest"]):
        with gzip.open(root / (phase + ".jsonl.gz"), "xt") as log:
            for job in schedule("initial" if counters else phase):
                cell = job["cell"]
                values = ordered(root / CELLS[cell], cell, job["seed"], 5 if counters else 64,
                                 job["order"], cpu, counters)
                print(json.dumps({**job, "results": values}), file=log)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--primary", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--counters", action="store_true")
    args = parser.parse_args()
    if args.cpu is None and args.counters:
        parser.error("--counters requires --cpu")
    root = args.output.resolve()
    records = prepare(root, args.primary.resolve())
    measure.save(root / "verified.json", records)
    if args.cpu is not None:
        replay(root, args.cpu)
        if args.counters:
            replay(root, args.cpu, True)
        for name, expected in records.items():
            check(measure.fingerprint(Path(name)) == expected, name)


if __name__ == "__main__":
    main()
