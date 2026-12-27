"""RI7. Replay total callback definitions and execute the actual imported entries."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import run_scalar
from llvm_host import check
from repair.check import evidence


EBI = Path(sys.argv[1]).resolve()
os.environ["EBI_CXX"] = sys.argv[2]
CASES = Path(__file__).resolve().parent / "rocq"
LIBRARY = "library/dispatch.ebii"
CLIENT = "dispatch_client.ebi"
SOURCE = "dispatch.ebi"
ARGS = ("--dump-core", "--dump-runtime", "--emit-llvm")
DRIVER = """#include <cstdint>
#include <cstdio>
using Nat = unsigned __int128;
extern "C" uint32_t ebi_15_dispatch_client_main_0(Nat*);
extern "C" uint32_t ebi_8_dispatch_ordinary_0(Nat*);
int main() {
    Nat a = 0, b = 0;
    if (ebi_15_dispatch_client_main_0(&a) || a != 42 ||
        ebi_8_dispatch_ordinary_0(&b) || b != 33) return 1;
    std::printf("%u %u", unsigned(a), unsigned(b));
}
"""


def run(root, *args, error=None, **env):
    r = subprocess.run([EBI, *args], cwd=root, capture_output=True, text=True, timeout=360,
                       env={**os.environ, **env})
    check(r.returncode == int(error is not None) and (not error or error in r.stderr)
          and not re.search("Sanitizer|runtime error:|internal error|terminate called", r.stderr),
          (args, error, r.returncode, r.stdout[-500:], r.stderr[-1000:]))
    return r.stdout


def transcript(core, model, imported):
    check(evidence(core, model) == {"1": "ef_dispatch__delta__1", "2": "ef_dispatch__delta__1",
                                    "3": "ef_dispatch__checked__0"}, core[-1200:])
    check(core.count("  rocq verified total ") == 7, core[-1200:])
    check(model.count("(p_1 tt)") == 2 and "(fun (_ : unit) => ef_dispatch__seed__0)" in model,
          model[-1500:])
    if imported:
        prefix = f"interface dispatch rechecked {LIBRARY} modules=1\n"
        check(core.startswith(prefix) and f"source={LIBRARY}/dispatch.ebi:10:1" in core, core[:300])
        core = core[len(prefix):].replace(LIBRARY + "/", "")
    core = re.sub(r"^normalization-cache .+\n", "", core, flags=re.M)
    runtime = core.split("runtime-core entry=dispatch_client ", 1)[1]
    calls = re.findall(r" apply :: non_neg_integer\(\) value=(\d+)", runtime)
    check(len(calls) == len(set(calls)) == 4 and
          f"value#{calls[3]} <= value#{calls[2]}" in core, runtime)
    return core


def execute(root, out, library):
    client = out / "dispatch_client.abi.json"
    abi = json.loads(client.read_text())
    entries = {e["function"]: e["visibility"] for e in abi["entries"]}
    check(entries["dispatch:checked/0"] == "internal" and
          entries["dispatch:ordinary/0"] == "internal" and
          entries["dispatch_client:main/0"] == "external", entries)
    before = (out / "dispatch_client.before.ll").read_text()
    check(before.count("call i32 @ebi_8_dispatch_seed_0(") == 3 and
          before.count("call i32 @ebi_8_dispatch_inc_1(") == 4 and
          "call i32 @ebi_8_dispatch_checked_0(" in before and
          "call i32 @ebi_8_dispatch_ordinary_0(" in before, before)
    values = run_scalar(root, [out / "dispatch_client.o", library / "dispatch.o"], DRIVER)
    check(values == "42 33", values)


def main(root):
    for name in (SOURCE, CLIENT):
        (root / name).write_bytes((CASES / name).read_bytes())
    direct = root / "direct"
    output = run(root, "build", CLIENT, SOURCE, *ARGS, "--emit-rocq", "direct.v", "-O0",
                 "--no-inline", "-o", direct)
    model = (root / "direct.v").read_text()
    trace = transcript(output, model, False)
    execute(root, direct, direct)
    run(root, "build", SOURCE, "-o", "library", "--emit-interface")
    (root / SOURCE).unlink()
    package = root / LIBRARY
    original = package.read_bytes()
    check(original.startswith(b"EBI-INTERFACE 2\n"), original[:48])
    imported = (CLIENT, "-I", "library")
    value = run(root, "verify", *imported, "--model", "--no-normalization-cache")
    check(value.strip() == "42", value)
    for level in range(4):
        output = root / f"O{level}"
        flags = (["--no-inline"] if level in (0, 3) else []) + (
            ["--no-normalization-cache"] if level % 2 else [])
        replay = run(root, "build", *imported, *ARGS, f"-O{level}", *flags, "-o", output,
                     "--emit-rocq", output / "dispatch.v")
        check((output / "dispatch.v").read_text() == model, f"model mismatch at O{level}")
        check(transcript(replay, model, True) == trace, f"Core mismatch at O{level}")
        # The consumer rebuilds every member from the embedded source.
        # Its private copy is sufficient for the checked entry. Exercise
        # the ordinary API via both the rebuilt object and the producer.
        execute(root, output, output)
        execute(root, output, root / "library")
        print(f"PASS O{level} checked and ordinary callbacks, model 42, native 42 and 33", flush=True)

    # A stale premise inside a private function can invalidate the singleton
    # result of a public checked entry even with all public types unchanged.
    saved = {p: p.read_bytes() for p in output.iterdir()}
    package.write_bytes(original.replace(b"seed() -> 7.", b"seed() -> 8."))
    run(root, "build", *imported, "-o", output,
        error=f"{LIBRARY}/dispatch.ebi:19:45: error: E_INDEX_EVIDENCE:")
    package.write_bytes(original)
    run(root, "build", *imported, "-o", output, error="E_ROCQ_TOOL",
        EBI_ROCQ=str(root / "missing"))
    check({p: p.read_bytes() for p in output.iterdir()} == saved, "damaged release")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-callback-interface-") as work:
        main(Path(work))
