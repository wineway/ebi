"""R03. A handwritten result hint cannot authorize an index or erase a call."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import require, run_scalar

HERE = Path(__file__).resolve().parent
CASES = HERE / "repair/cases"
DATA = HERE / "llvm_host_integer"
HOST = ("--host-integer", "ext:pos/0")
SYMBOL = "ebi_host_integer_v1_3_ext_pos_0"


def exercise(root, dest, name):
    abi = json.loads((dest / f"{name}.abi.json").read_text())
    calls = abi["host_calls"]
    require(abi["abi"].endswith("+host-integer-v1") and
            not abi["runtime_imports"] and not abi["resource_context"], abi["abi"])
    require(len(calls) == len(set(c["value_id"] for c in calls)) ==
            {"feed": 3, "project": 2}.get(name, 1), calls)
    for call in calls:
        require(call["target"] == "ext:pos/0" and call["abi"] == "host-integer-v1" and
                call["payload"] == "i128" and call["failure"] == "abi_mismatch" and
                call["symbol"] == SYMBOL and f"{name}.ebi:" in call["source"], call)
    before = (dest / f"{name}.before.ll").read_text()
    require(before.count("call i32 @" + SYMBOL + "(") == len(calls), before)
    entry = "main" if name in ("guarded", "precise") else "choose"
    row, = (r for r in abi["entries"] if r["function"] == f"{name}:{entry}/0")
    require(row["visibility"] == "external" and row["payload"]["bytes"] == 4, row)
    macros = {"ENTRY": row["symbol"], "BADARG": abi["status"]["badarg"],
              "ABI_MISMATCH": abi["status"]["abi_mismatch"], name.upper(): 1,
              "SITES": 4 if name == "project" else 1}
    for atom in ("ok", "bad_index", "correct"):
        if atom in abi["atoms"]:
            macros[atom.upper()] = abi["atoms"][atom]
    if name != "feed":
        lookup, = (x for x in abi["operations"] if x["operation"] == "bounded list lookup")
        require(lookup["elements"] == (3 if name == "project" else 1) and
                lookup["index"] != lookup["value_id"], lookup)
    code = "".join(f"#define {k} {v}\n" for k, v in macros.items())
    actual = run_scalar(root, [dest / f"{name}.o"], code + (DATA / "driver.cpp").read_text())
    require(actual == "ok", actual)


def run(root, *args, error=None, offline=False):
    env = dict(os.environ)
    if offline:
        env.update(EBI_ROCQ="/missing/rocq", EBI_ROCQCHK="/missing/rocqchk")
    r = subprocess.run([sys.argv[1], *args], text=True, capture_output=True, cwd=root, env=env,
                       timeout=320)
    require(r.returncode == int(error is not None) and (not error or error in r.stderr)
            and not re.search("Sanitizer|runtime error:|internal error|terminate called", r.stderr),
            (args, error, r.returncode, r.stdout[-500:], r.stderr[-700:]))


def negative(root):
    run(root, "check", "feed.ebi", *HOST, error="--host-integer requires build")
    run(root, "build", "feed.ebi", *HOST, *HOST, error="duplicate option")
    run(root, "build", "feed.ebi", error="unverified external function")
    for name in ("ext:pos/1", "ext::pos/0", "Bad:pos/0", "ext:bad-name/0", ":f/0", "ext:/0"):
        run(root, "build", "feed.ebi", "--host-integer", name, error="E_LLVM_OPTION")
    run(root, "build", "feed.ebi", "--host-integer", "other:pos/0",
        error="unverified external function")
    run(root, "build", "feed.ebi", *HOST, "--link-runtime", "no", error="E_LLVM_OPTION")
    (root / "own.ebi").write_text("-module(own).\n-export([pos/0]).\n"
                                  "-spec pos() -> integer().\npos() -> 5.\n")
    run(root, "build", "own.ebi", "--host-integer", "own:pos/0",
        error="must select a used external call")
    # The target option does not feed information back into the proof checker.
    for name in ("at", "atgeneral", "atwrap", "recheck"):
        file = name + ".ebi"
        (root / file).write_bytes((CASES / file).read_bytes())
        run(root, "build", file, *HOST, offline=True, error="E_UNTRUSTED_FACT")
    require(not (root / "out").exists(), "published a failed external call")


def recheck(root, dest):
    cmd = [Path(sys.argv[3]).resolve(), "feed.ebi", dest, "-O0", "--verify-host-integer", HOST[1]]

    def probe(error=None):
        proc = subprocess.run(cmd, text=True, capture_output=True, cwd=root, timeout=60)
        require(proc.returncode == int(error is not None) and (not error or error in proc.stderr),
                (proc.returncode, proc.stderr))

    probe()
    for name, old, new in (("feed.o", SYMBOL, SYMBOL.replace("pos", "neg")),
                           ("feed.abi.json", "host-integer-v1", "host-integer-v2"),
                           ("feed.before.ll", "i128", "i256")):
        path = dest / name
        original = path.read_bytes()
        require(old.encode() in original, name)
        path.write_bytes(original.replace(old.encode(), new.encode()))
        probe("E_LLVM_ARTIFACT")
        path.write_bytes(original)
    probe()


def main(root, kernel):
    for header in ("general.hrl", "ext.hrl"):
        (root / header).write_bytes((CASES / header).read_bytes())
    if not kernel:
        negative(root)
    for name in (("guarded", "precise", "project") if kernel else ("feed",)):
        source = name + ".ebi"
        (root / source).write_bytes(((CASES if name in ("guarded", "precise") else DATA)
                                     / source).read_bytes())
        for level in range(4):
            if name in ("guarded", "precise") and level == 2:
                continue  # The original regression suite checks these two at O2.
            dest = root / f"{name}-{level}"
            flags = ["--no-inline"] if level & 1 else []
            if kernel and level in (0, 3):
                flags += ["--no-normalization-cache"]
            run(root, "build", source, *HOST, *flags, "--emit-llvm", f"-O{level}", "-o", dest)
            exercise(root, dest, name)
            if name == "feed" and level == 0:
                recheck(root, dest)
            print(f"PASS {name} O{level} guard, call order and result-slot checks", flush=True)
        previous = {f: f.read_bytes() for f in dest.iterdir()}
        if name == "feed":
            run(root, "build", source, "-o", dest, error="unverified external")
        elif name == "project":
            # A different valid total function with the same signature
            # must not be compiled as a lookup based on that signature.
            text = (root / source).read_text()
            text = text.replace("lookup([_ | Rest], At) when At > 0 -> lookup(Rest, At - 1)",
                                "lookup([Head | _], At) when At > 0 -> Head")
            (root / source).write_text(text)
            run(root, "build", source, *HOST, "-o", dest, error="E_LLVM_UNSUPPORTED")
        require({f: f.read_bytes() for f in dest.iterdir()} == previous, "partial publication")


if __name__ == "__main__":
    sys.argv[1] = str(Path(sys.argv[1]).resolve())
    os.environ["EBI_CXX"] = sys.argv[2]
    with TemporaryDirectory(prefix="ebi-integer-import-") as temp:
        work = Path(temp)
        (work / "feed.ebi").write_bytes((DATA / "feed.ebi").read_bytes())
        main(work, "--proofs" in sys.argv)
