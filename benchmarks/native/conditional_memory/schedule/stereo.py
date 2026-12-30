"""Build and replay the paired non-table slice control in a fresh directory."""

import argparse
import gzip
import json
import os
from pathlib import Path
import random
import re
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from compare import check, entry_signature, measure, ordered
from time_pairs import jobs, pairs


SOURCE = measure.ROOT / "tests/conditional_memory/stereo.ebi"
CELLS = [f"{case}/{pattern}" for case in ("stereo", "phase", "bypass")
         for pattern in ("original", "grouped", "alternating", "placebo")]
ROLES = ["baseline", "candidate"]


def order_template():
    # Reuse the measured order.cpp runner without linking the unrelated kernels.
    text = (HERE.parent / "order.cpp").read_text()
    begin, shared, end = 'extern "C" Ns run_batch(', "struct Digest {", "int main(int argc"
    for anchor in (begin, shared, end):
        check(text.count(anchor) == 1, anchor)
    check(text.index(begin) < text.index(shared) < text.index(end), "order.cpp layout")
    return text[:text.index(begin)] + text[text.index(shared):text.index(end)]


def prepare(root, tools):
    root.mkdir(parents=True)
    (root / "ordered.hpp").write_text(order_template())
    run = measure.execute
    for image in ("order-host", "count-host"):
        flags = ["-DEBI_COUNT_EVENTS"] if image == "count-host" else []
        run("clang++-21", *measure.FLAGS, "-I", root, "-I", HERE.parent,
            "-I", measure.HERE, "-I", measure.FIXTURES, *flags,
            "-c", HERE / "stereo-host.cpp", "-o", root / (image + ".o"))

    reference = {}
    for role, compiler in zip(ROLES, tools, strict=True):
        dest = root / "batch" / role
        run(compiler, "build", SOURCE, "-O3", "--emit-llvm", "-o", dest)
        obj = dest / "stereo.o"
        check(("xor i8 " in (dest / "stereo.ll").read_text()) == (role == "candidate"), role)
        identity = {"abi": entry_signature(obj), "input": (dest / "stereo.before.ll").read_bytes()}
        for image in ("order-host", "count-host"):
            run("clang++-21", *measure.LINK, root / (image + ".o"), obj, "-o", dest / image)
            _, assembly = run("llvm-objdump-21", "-d", dest / image)
            # Match both entry addresses, and all instructions of the caller.
            identity[image] = (re.search(r"^.+ <run_stereo>:\n(?:[^\n]+\n)+", assembly, re.M)[0],
                               re.search(r"^.+ <ebi_6_stereo_read_6>:$", assembly, re.M)[0])
        if reference:
            check(identity == reference, "ABI, lowering, layout or caller changed")
        reference = identity
    for cell in CELLS:
        ordered(root, cell, measure.SEED, 0, ROLES)
    paths = [SOURCE, HERE / "stereo-host.cpp", *tools, *sorted(root.rglob("*"))]
    return {str(path): measure.fingerprint(path) for path in paths if path.is_file()}


def schedule(phase):
    # Keep the order driver's slice seeds and independently shuffle both compilers.
    rng = random.Random(pairs.SEEDS[phase] + 760861)
    for job in jobs(phase, ["candidate", "cpp", "baseline"]):
        if job["cell"] == "sample/original":
            for cell in rng.sample(CELLS, len(CELLS)):
                yield {**job, "cell": cell, "order": rng.sample(ROLES, len(ROLES))}


def replay(root, cpu, counters):
    os.sched_setaffinity(0, {cpu})
    phases = ["initial", "retest"]
    if counters:
        phases.append("counters")
    for phase in phases:
        counting = phase == "counters"
        with gzip.open(root / (phase + ".jsonl.gz"), "xt") as log:
            for job in schedule("initial" if counting else phase):
                values = ordered(root, job["cell"], job["seed"], 5 if counting else 96,
                                 job["order"], cpu, counting)
                print(json.dumps({**job, "results": values}), file=log)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--ebi", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cpu", type=int, help="run the paired measurements on this CPU")
    parser.add_argument("--counters", action="store_true")
    args = parser.parse_args()
    if args.counters and args.cpu is None:
        parser.error("--counters requires --cpu")
    root = args.output.resolve()
    verified = prepare(root, [args.baseline.resolve(), args.ebi.resolve()])
    measure.save(root / "verified.json", verified)
    if args.cpu is not None:
        replay(root, args.cpu, args.counters)
        for name, expected in verified.items():
            check(measure.fingerprint(Path(name)) == expected, name)


if __name__ == "__main__":
    main()
