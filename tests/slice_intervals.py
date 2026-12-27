"""Compare C03 loan decisions with the actual sets of bytes in a four-byte window."""

import itertools
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import require


WINDOW = 4
RANGES = [(start, end - start) for start in range(WINDOW + 1)
          for end in range(start, WINDOW + 1)]
MODES = ("", "_mut")


def occupied(interval):
    start, length = interval
    return set(range(start, start + length))


def view(name, source, delta, mode, interval):
    start, count = interval
    return f"{{ok,{name}}}=ebi_slice:checked_sub{mode}({source},{start+delta},{count}), "


def cases():
    root = "{ok,B}=heap:zalloc(8), "
    child = root + "{ok,P}=ebi_slice:checked_sub_mut(B,2,4), "
    # Use each loan after both have been established. Offset the entire
    # experiment by two bytes to distinguish absolute and relative positions.
    for a, b in itertools.product(RANGES, repeat=2):
        overlap = bool(occupied(a) & occupied(b))
        for source, delta, setup in (("B", 2, root), ("P", 0, child)):
            for first, second in itertools.product(MODES, repeat=2):
                left = view("L", source, delta, first, a)
                right = view("R", source, delta, second, b)
                yield not (overlap and (first or second)), (
                    setup + left + right + "ebi_slice:length(L)+ebi_slice:length(R)")
        for first, operation in itertools.product(MODES, ("read", "write")):
            left = view("L", "B", 2, first, a)
            data = b[1] if operation == "read" else "<<" + ",".join(["12"] * b[1]) + ">>"
            access = f"ebi_mem:{operation}(B,{b[0]+2},{data}), "
            yield not (overlap and (first or operation == "write")), (
                root + left + access + "ebi_slice:length(L)")
    # A checked index outside the parent touches no byte.
    for a, i, mode, op in itertools.product(RANGES, range(-1, WINDOW+2), MODES, ("at", "put")):
        left = view("L", "P", 0, mode, a)
        extra = ",123" if op == "put" else ""
        access = f"ebi_slice:{op}(P,{i}{extra}), "
        yield not (i in occupied(a) and (mode or op == "put")), (
            child + left + access + "ebi_slice:length(L)")


def main(ebi, work):
    env = dict(os.environ, EBI_ROCQ=str(work / "absent"), EBI_ROCQCHK=str(work / "absent"))
    source = work / "intervals.ebi"

    def check(items, accepted):
        text = "-module(intervals).\n" + "".join(
            f"-spec f{i}() -> integer().\nf{i}() -> {body}.\n" for i, body in items)
        source.write_text(text)
        result = subprocess.run([ebi, "check", source], cwd=work, env=env, timeout=30,
                                text=True, capture_output=True)
        require(result.returncode == int(not accepted) and
                (not result.stderr if accepted else "E_BORROW_CONFLICT:" in result.stderr),
                (text, result.returncode, result.stderr[-1000:]))

    # Batch successful inputs. Each counterexample must have its own verdict.
    valid, invalid = [], []
    for i, (accepted, body) in enumerate(cases()):
        (valid if accepted else invalid).append((i, body))
    require((len(valid), len(invalid)) == (2430, 690), (len(valid), len(invalid)))
    for i in range(0, len(valid), 64):
        check(valid[i:i+64], True)
    for pair in invalid:
        check([pair], False)
    print(f"PASS C03 byte sets: {len(valid)} accepted, {len(invalid)} conflicts")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-intervals-") as folder:
        main(Path(sys.argv[1]).resolve(), Path(folder))
