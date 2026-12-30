"""Pair two explicitly marked builds using the existing conditional access checks."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import compare
from compare import check, measure
from time_pairs import verify


def revision(label):
    if not re.fullmatch("[0-9a-f]{40}", label):
        raise argparse.ArgumentTypeError("expected a full lowercase Git object ID")
    return label


def marked(root, compiler, args):
    root.mkdir(parents=True)
    inputs = argparse.Namespace(ebi=compiler, cxx=args.cxx, objdump=args.objdump,
                                baseline=None, alternative=None)
    compare.prepare(inputs, root)
    report = json.loads((root / "verified.json").read_bytes())
    for name, digest in report["artifacts"].items():
        check(measure.fingerprint(root / name) == digest, name)
    return report


def prepare(args):
    os.environ["DEBUGINFOD_URLS"] = ""
    root = args.output.resolve()
    previous = root / "mirror-baseline"
    current = marked(root, args.ebi, args)
    prior = marked(previous, args.baseline, args)
    for name in ("sources", "supplement"):
        check(current[name] == prior[name], name)
    for name in ("cxx", "objdump", "objcopy"):
        check(current["tools"][name] == prior["tools"][name], name)
    for name in ("host.o", "trace.o", "order.o", "count.o"):
        check((previous / name).read_bytes() == (root / name).read_bytes(), name)

    # Each preparation ran its full oracle, including the actual linked
    # accesses. Require identical Ebi input and pre-optimization IR as well.
    for mode in measure.COUNTS:
        before, after = (p / mode / "candidate" for p in (previous, root))
        target = root / mode / "baseline"
        target.mkdir()
        for stem in ("reuse", *compare.FILES):
            source = stem + ".ebi"
            check((previous / source).read_bytes() == (root / source).read_bytes(), source)
            ir = stem + ".before.ll"
            check((before / ir).read_bytes() == (after / ir).read_bytes(), ir)
            obj = stem + ".o"
            check(compare.entry_signature(before / obj) == compare.entry_signature(after / obj), obj)
            shutil.copy2(before / obj, target / obj)
            current["text_bytes"][f"{mode}/baseline/{obj}"] = prior["text_bytes"][
                f"{mode}/candidate/{obj}"]
        for image in ("host", "trace", "order-host", "count-host"):
            other = Path(mode) / "cpp" / image
            check((previous / other).read_bytes() == (root / other).read_bytes(), other)
            shutil.copy2(before / image, target / image)
            check((before / image).read_bytes() == (target / image).read_bytes(), image)
        current["builds"][f"{mode}/baseline"] = prior["builds"][f"{mode}/candidate"]
    for name in ("correctness", "controls"):
        for case, rows in current[name].items():
            rows["baseline"] = prior[name][case]["candidate"]
            for key in ("rows", "input_hash", "answer_hash"):
                check(len({entry[key] for entry in rows.values()}) == 1, (case, key))

    current["source"]["baseline"] = args.baseline_commit
    current["source"]["preparer"] = measure.fingerprint(Path(__file__))
    current["roles"].append("baseline")
    current["tools"]["baseline"] = prior["tools"]["candidate"]
    current["commands"].extend(prior["commands"])
    current["artifacts"] = {str(p.relative_to(root)): measure.fingerprint(p)
                            for p in sorted(root.rglob("*"))
                            if p.is_file() and p != root / "verified.json"}
    measure.save(root / "verified.json", current)
    print("Paired marked builds", verify(root)[1]["sha256"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", required=True, help="baseline no-gc compiler")
    parser.add_argument("--baseline-commit", type=revision,
                        default="c50f0ce1a4edc9a4f9daae2a7cfb21202c1b866e",
                        help="source label only, no checkout or verification")
    parser.add_argument("--ebi", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cxx", default="clang++-21")
    parser.add_argument("--objdump", default="llvm-objdump-21")
    prepare(parser.parse_args())
