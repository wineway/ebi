"""RI5, M04/M05. Separate the arithmetic result, Iris contract and native publication."""

import argparse
import hashlib
from itertools import count
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
CASES = HERE / "rocq"
MODULES = ("local_size", "local_size_gap")
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path)
parser.add_argument("--proof-only", action="store_true", help="verify without native resources")
parser.add_argument("--out", type=Path, help="save commands, diagnostics and models in a new directory")
options = parser.parse_args()
EBI = options.compiler.resolve()
steps = count(1)
if options.out:
    options.out.mkdir(parents=True)


def record(p, reject, env):
    # Keep each invocation separate. Several tests deliberately change a
    # fixture under the same name or attempt to replace the same release.
    dest = options.out / f"{next(steps):02d}"
    dest.mkdir()
    (dest / "stdout").write_bytes(p.stdout)
    (dest / "stderr").write_bytes(p.stderr)
    hashes = {}
    for path in sorted(work.rglob("*")):
        if path.suffix not in {".ebi", ".memory", ".v", ".o", ".json"}:
            continue
        relative = path.relative_to(work)
        hashes[str(relative)] = hashlib.sha256(path.read_bytes()).hexdigest()
        if path.suffix != ".o":
            (dest / relative).parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(path, dest / relative)
    tools = ("EBI_ROCQ", "EBI_ROCQCHK")
    data = {"command": list(map(str, p.args)), "cwd": str(work),
            "tools": {k: env.get(k, os.getenv(k)) for k in tools},
            "returncode": p.returncode, "expected_error": reject, "sha256": hashes}
    (dest / "command.json").write_text(json.dumps(data, indent=2) + "\n")


def run(*cmd, reject=None, **env):
    p = subprocess.run(cmd, cwd=work, env={**os.environ, **env}, capture_output=True,
                       timeout=300)
    if options.out:
        record(p, reject, env)
    stdout, stderr = p.stdout.decode(), p.stderr.decode()
    if (p.returncode != int(reject is not None) or (reject and reject not in stderr)
            or any(s in stderr for s in ("Sanitizer", "internal error", "runtime error:"))):
        raise AssertionError((cmd, p.returncode, reject, stdout[-1200:], stderr[-2000:]))
    if reject and ("verified goal #" in stdout or "verified memory" in stdout):
        raise AssertionError(("evidence published on failure", stdout))
    return stderr if reject else stdout


def original_contracts():
    """Both programs prove the same numeric obligation despite different alloc operands."""
    models = []
    for module in MODULES:
        model = module + ".v"
        core = run(EBI, "verify", module + ".ebi", "--emit-rocq", model, "--dump-core", "--dump-runtime")
        assert "Acquire resource=1 value=8 ebi_mem:alloc" in core, core
        assert "Drop resource=1 value=10 scope-exit" in core, core
        assert "effect now={drop,resource}" in core, core
        assert "ebi:add(N, 1) = ebi:add(N, 1)" in core, core
        assert core.count("verified goal #1 by ebi_goal_1") == 1, core
        assert "verified memory" not in core, core
        text = (work / model).read_text()
        assert "EbiReserve" not in text and "From iris." not in text
        models.append(text)
    assert models[0] == models[1], "the purely arithmetic models of the two programs differ"
    print("PASS Rocq identical numeric obligations, both accepted without an Iris contract")


def invalid_requests():
    # None of these requests may get as far as invoking the proof tools.
    cli = ("--prover", "rocq", "--verify-memory")
    src = work / "local_size.ebi"
    body = src.read_text()
    valid = (work / "local_size.memory").read_text()
    bad = work / "bad.memory"
    disabled = {"EBI_ROCQ": "/missing/rocq", "EBI_ROCQCHK": "/missing/rocqchk"}
    for manifest in ("", valid + valid, valid + "Axiom extra : False.\n",
                     valid.replace("reserve-v1", "unknown"),
                     valid.replace("local_size:", "foreign:"),
                     valid.replace(":reserve/1", ":absent/1"),
                     valid.replace("reserve/1", "reserve/2"),
                     valid.replace("6:10", "6:24"),
                     valid.replace("6:10", "0:10"),
                     valid.replace("6:10", "6:4294967306")):
        bad.write_text(manifest)
        run(EBI, "check", src.name, *cli, bad.name, reject="E_MEMORY_MANIFEST", **disabled)
    run(EBI, "check", src.name, *cli, "missing.memory", reject="E_MEMORY_MANIFEST", **disabled)
    run(EBI, "build", src.name, *cli, "local_size.memory", "--emit-interface",
        "-o", "offline", reject="E_ROCQ_TOOL", **disabled)
    assert not (work / "offline").exists()
    # A colliding model must not destroy the manifest, even with a valid .v suffix.
    (work / "request.v").write_text(valid)
    run(EBI, "check", src.name, *cli, "request.v", "--emit-rocq", "request.v",
        reject="E_OUTPUT_COLLISION", **disabled)
    assert (work / "request.v").read_text() == valid
    # Legal Ebi outside the first template, including a lost error reason.
    for variant in (
            body.replace("-> {error,R}", "-> {error,enomem}"),
            body.replace("{ok,_B} -> {ok,C}", "{ok,B} -> ebi_mem:free(B), {ok,C}"),
            body.replace("-> {ok,C}", '-> io:format("called"), {ok,C}'),
            body.replace("reserve(N) ->", "reserve(N) when N >= 0 ->")):
        src.write_text(variant)
        err = run(EBI, "check", src.name, *cli, "local_size.memory",
                  reject="E_MEMORY_UNSUPPORTED", **disabled)
        assert src.name + ":" in err, err
    src.write_text(body)
    print("PASS invalid manifests, mismatched sites, unmodeled operations and option conflicts")


def formula(path, requested, reported="v2"):
    # Read the actual contract from the translation. The actual and reported
    # operands come from distinct source nodes even when they have equal values.
    text = path.read_text()
    statement = (r"Theorem ebi_memory_reserve\s*:\s*forall n : nat,\s*"
                 r"let v2 := \(ebi_add n 1\) in\s*"
                 rf"EbiReserve.valid n {requested} {reported} 1 8 true 1\.")
    assert len(re.findall(statement, text)) == 1, text[-1000:]
    assert "apply EbiReserve.certify" in text, text[-500:]


def proof():
    invalid_requests()
    original_contracts()
    batch = work / "release"
    model = batch / "Reserve.v"

    def inventory():
        return {p.relative_to(batch): p.read_bytes() for p in batch.rglob("*") if p.is_file()}

    def publish(module, target, reject=None):
        operation = "verify" if options.proof_only else "build"
        output = [] if options.proof_only else ["-o", batch]
        if options.proof_only:
            batch.mkdir(exist_ok=True)
            # Standalone failed models are diagnostic output, independent
            # of the batch rollback exercised when the runtime is present.
            if reject and target == model:
                target = work / "Rejected.v"
        return run(EBI, operation, module + ".ebi", "--verify-memory", module + ".memory",
                   "--dump-core", "--dump-runtime", "--emit-rocq", target, *output, reject=reject)

    core = publish("local_size", model)
    report = ("rocq verified memory reserve-v1 local_size:reserve/1 by ebi_memory_reserve "
              "allocation=local_size.ebi:6:10 value=8 resource=1 success=10 failure=16 drop=1")
    assert core.count(report) == 1, core
    assert "rocq verified goal #1 by ebi_goal_1" in core, core
    line = re.search(r"rocq kernel ebi_memory_reserve line=(\d+) "
                     r"source=local_size\.ebi:6:10 axioms=\[\]", core)
    assert line and "ebi_memory_reserve" in model.read_text().splitlines()[int(line[1]) - 1], core
    assert "cleanup scope v10 resource=1" in core, core
    assert "memory obligation local_size:reserve/1 forall n : nat," in core, core
    assert "EbiReserve.valid n v2 v2 1 8 true 1" in core, core
    assert "memory scope single-local-allocation quota=logical" in core, core
    formula(model, "v2")
    saved = inventory()
    expected = {"Reserve.v"}
    if not options.proof_only:
        expected.update({"local_size.o", "local_size.abi.json"})
        abi = json.loads(saved[Path("local_size.abi.json")])
        assert [(o["action"], o["value_id"]) for o in abi["ownership"]] == [
            ("acquire", 8), ("drop", 10)]
    assert {str(p) for p in saved} == expected, saved.keys()
    print("PASS checked allocation, actual capacity, success cleanup and failure path")

    # Outside the release the failing source model is available for diagnosis.
    failed = work / "Failed.v"
    err = publish("local_size_gap", failed, "E_MEMORY_PROOF")
    assert "local_size_gap.ebi:6:10" in err, err
    assert "EbiReserve.valid n n v2 1 8 true 1" in err, err
    formula(failed, "n")
    assert inventory() == saved

    # With no arithmetic goal the same mismatch must still fail, including
    # when replacing a previously verified module and its in-batch model.
    src = work / "local_size.ebi"
    gap = src.read_text().replace("alloc(C)", "alloc(N)")
    plain = gap.replace("ebi:nat(N)", "non_neg_integer()").replace(
        "ebi:nat(ebi:add(N,1))", "non_neg_integer()")
    src.write_text(plain)
    result = run(EBI, "verify", src.name, "--prover", "rocq", EBI_ROCQ="/missing/rocq")
    assert "no dependent obligations" in result, result
    err = publish("local_size", model, "E_MEMORY_PROOF")
    assert "local_size.ebi:6:10" in err, err
    assert "memory obligation local_size:reserve/1" in err, err
    assert inventory() == saved
    print("PASS shorter allocation rejected with and without pure obligations, batch unchanged")

    # Conversely the allocation itself can be correct while the result lies.
    # Keep the general signature so that only the memory contract can fail.
    src.write_text(plain.replace("alloc(N)", "alloc(C)").replace("-> {ok,C}", "-> {ok,N}"))
    wrong_report = work / "WrongReport.v"
    err = publish("local_size", wrong_report, "E_MEMORY_PROOF")
    assert "local_size.ebi:6:10" in err, err
    formula(wrong_report, "v2", "n")
    assert inventory() == saved
    print("PASS correct capacity with a wrong return value rejected, batch unchanged")

    # A memory-only *success* must use the actual new site and new branch IDs.
    # Keep the operand order visible even though the two sums are equal.
    (work / "alternate.ebi").write_text("""-module(alternate).
-export([allocate/1]).
-spec allocate(non_neg_integer()) -> {ok,non_neg_integer()} | {error,atom()}.
allocate(N) ->
    case ebi_mem:alloc(N+1) of
        {error,R} -> {error,R};
        {ok,_B} -> {ok,1+N}
    end.
""")
    (work / "alternate.memory").write_text("reserve-v1 alternate:allocate/1 5:10")
    out = run(EBI, "verify", "alternate.ebi", "--prover", "rocq", "--verify-memory",
              "alternate.memory", "--emit-rocq", "Alternate.v", "--dump-core")
    assert "verified goal #" not in out and "verified with Rocq 9.2 + Iris" in out, out
    assert ("rocq verified memory reserve-v1 alternate:allocate/1 by ebi_memory_reserve "
            "allocation=alternate.ebi:5:10 value=3 resource=1 success=13 failure=7 drop=1") in out, out
    text = (work / "Alternate.v").read_text()
    assert "EbiReserve.valid n (ebi_add n 1) (ebi_add 1 n) 1 3 true 1" in text, text[-900:]
    print("PASS memory-only theorem, reversed branches and distinct equivalent expressions")


with TemporaryDirectory(prefix="ebi-rocq-reserve-") as directory:
    work = Path(directory)
    for name in MODULES:
        for ext in (".ebi", ".memory"):
            shutil.copy(CASES / (name + ext), work)
    proof()
