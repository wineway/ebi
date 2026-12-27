"""Run independent Gallina counterexamples and check all their dependencies."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CHECKED = [
    "CONTEXT SUMMARY",
    "===============",
    "* Theory: Set is predicative",
    "* Theory: Rewrite rules are not allowed",
    "* Axioms: <none>",
    "* Constants/Inductives relying on type-in-type: <none>",
    "* Constants/Inductives relying on unsafe (co)fixpoints: <none>",
    "* Inductives whose positivity is assumed: <none>",
]


def execute(work, args, expected):
    r = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       cwd=work, text=True, timeout=300)
    print(" ".join(args), r.stdout, sep="\n", flush=True)
    if r.returncode or [s.strip() for s in r.stdout.splitlines() if s.strip()] != expected:
        raise AssertionError((args, r.returncode, expected, r.stdout))


def main(profile):
    models = {
        "pure": [("tests/verification/Counterexamples.v", 22)],
        "iris": [("src/rocq/Reserve.v", 0), ("tests/rocq/ReserveCases.v", 13)],
        "storage": [("src/rocq/Storage.v", 0), ("tests/rocq/StorageCases.v", 138)],
    }
    with tempfile.TemporaryDirectory(prefix="ebi-models-") as temp:
        for path, count in models[profile]:
            module = Path(path)
            dest = Path(temp) / module.name
            if module.name == "Storage.v":
                # The CLI and the model cases use the same permission library.
                permissions = ROOT / "src/rocq/ReadPermissions.v"
                dest.write_bytes(permissions.read_bytes() + b"\n" + (ROOT / path).read_bytes())
            else:
                shutil.copyfile(ROOT / path, dest)
            execute(temp, [os.environ["EBI_ROCQ"], "compile", "-q", module.name],
                    ["Closed under the global context"] * count)
        execute(temp, [os.environ["EBI_ROCQCHK"], "-silent", "-o", module.stem], CHECKED)


if __name__ == "__main__":
    main(sys.argv[1])
