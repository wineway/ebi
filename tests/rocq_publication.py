"""M03/M08/M09. Report locations, model staging and native batch rollback."""

from pathlib import Path
import os
import subprocess
import sys
from tempfile import TemporaryDirectory


EBI = Path(sys.argv[1]).resolve()
CASES = Path(__file__).resolve().parent / "verification" / "cases"


def invoke(*args, error=None, **env):
    result = subprocess.run([EBI, *args], cwd=root, env={**os.environ, **env},
                            text=True, capture_output=True, timeout=240)
    if (result.returncode != int(error is not None)
            or (error is not None and (error not in result.stderr or "verified with " in result.stdout))
            or any(marker in result.stderr for marker in
                   ("Sanitizer", "internal error", "runtime error:", "terminate called"))):
        raise AssertionError((args, error, result.returncode, result.stdout[-500:], result.stderr[-800:]))
    return result.stdout


def snapshot():
    return {p.relative_to(batch): p.read_bytes() for p in batch.rglob("*") if p.is_file()}


def check_options():
    help_text = invoke("--help")
    for name in ("--prover", "--emit-rocq", "--verify-memory", "EBI_ROCQ", "EBI_ROCQCHK",
                 "EBI_ROCQ_TIMEOUT_MS"):
        assert name in help_text
    manifest = root / "contract.v"
    manifest.write_text("must not be overwritten")
    invoke("check", right, "--prover", "unknown", error="unknown prover")
    invoke("check", right, "--prover", "rocq", "--prover", "rocq", error="duplicate option")
    invoke("check", right, "--emit-rocq", error="missing value")
    invoke("check", right, "--emit-rocq", "first.v", "--emit-rocq", "second.v", error="duplicate option")
    invoke("check", right, "--emit-rocq", "model.txt", error=".v file")
    invoke("build", right, "--verify-memory", manifest, "--emit-interface",
           "-o", batch, error="--verify-memory cannot be combined with --emit-interface")
    invoke("verify", right, "--verify-memory", manifest, "--emit-rocq", manifest, error="E_OUTPUT_COLLISION")
    assert manifest.read_text() == "must not be overwritten"
    assert not batch.exists() and not (root / "first.v").exists()
    invoke("build", right, "-o", ".", "--emit-rocq", "model.v", error="dedicated output directory")
    assert not (root / "model.v").exists()

    # No proof obligations and no explicit model request. Both implicit and
    # explicit selection work even when no prover or checker can be run.
    plain = root / "plain.ebi"
    plain.write_text("-module(plain).\n-export([f/0]).\n-spec f() -> u32().\nf() -> 1.\n")
    tools = dict(EBI_ROCQ="/missing/rocq", EBI_ROCQCHK="/missing/rocqchk")
    for selection in ([], ["--prover", "rocq"]):
        status = invoke("verify", plain, *selection, **tools)
        assert "no dependent obligations" in status, status
        invoke("build", plain, *selection, "-o", root / "plain", **tools)
        assert (root / "plain/plain.o").stat().st_size > 0
        invoke("verify", right, *selection, error="E_ROCQ_TOOL", **tools)


def check_collisions():
    alias = root / "alias.v"
    external = root / "old.v"
    external.write_text("old model")
    alias.symlink_to(external)
    invoke("verify", right, "--emit-rocq", alias, error="E_OUTPUT_COLLISION")
    assert external.read_text() == "old model" and alias.is_symlink()
    alias.unlink()
    redirect = batch / "redirect.v"
    redirect.symlink_to(external)
    invoke("build", right, "-o", batch, "--emit-rocq", redirect, error="E_OUTPUT_COLLISION")
    assert external.read_text() == "old model" and redirect.is_symlink()
    redirect.unlink()

    # Discovery can read inputs which are absent from the command line.
    deps = root / "deps"
    deps.mkdir()
    header = deps / "remote.hrl"
    header.write_text("-spec remote:value() -> integer().\n")
    helper = deps / "helper.ebi"
    helper.write_text("-module(helper).\n-export([f/0]).\n-spec f() -> integer().\nf() -> 1.\n")
    consumer = root / "client" / "client.ebi"
    consumer.parent.mkdir()
    consumer.write_text('-module(client).\n-include("remote.hrl").\nf() -> helper:f().\n')
    for dep in (helper, header):
        original = dep.read_bytes()
        alias.hardlink_to(dep)
        for action in ("verify", "build"):
            invoke(action, consumer, "-I", deps, "--emit-rocq", alias, error="E_OUTPUT_COLLISION")
        assert dep.read_bytes() == original
        alias.unlink()

    consumer.write_text("-module(client).\nf() -> plus_r:main().\n")
    library = batch / "plus_r.ebii"
    alias.hardlink_to(library)
    invoke("verify", consumer, "-I", batch, "--emit-rocq", alias, error="E_OUTPUT_COLLISION")
    invoke("verify", right, "--require-interface", library, "--emit-rocq", alias,
           error="E_OUTPUT_COLLISION")
    alias.unlink()
    for file in (right, library, batch / "plus_r.o", batch / "plus_r.abi.json"):
        original = file.read_bytes()
        alias.hardlink_to(file)
        invoke("build", right, "-o", batch, "--emit-rocq", alias, error="E_OUTPUT_COLLISION")
        assert file.read_bytes() == original
        alias.unlink()


with TemporaryDirectory(prefix="ebi-rocq-publish-") as directory:
    root = Path(directory)
    batch = root / "release"
    right = root / "plus_r.ebi"
    right.write_bytes((CASES / right.name).read_bytes())
    left = root / "plus_l.ebi"
    left.write_bytes((CASES / left.name).read_bytes())
    rocq = batch / "models" / "Model.v"
    options = ("--emit-rocq", rocq, "--emit-interface", "-o", batch)
    check_options()
    invoke("build", left, *options, error="E_REFL")
    invoke("build", right, *options, error="E_ROCQ_TOOL", EBI_ROCQCHK="/missing/rocqchk")
    assert not batch.exists()
    invoke("build", right, *options)
    for suffix in (".o", ".abi.json", ".ebii"):
        assert (batch / ("plus_r" + suffix)).stat().st_size > 0
    assert "(ebi_add k_N 0)" in rocq.read_text()
    (batch / "notes").write_text("preserved")
    previous = snapshot()
    check_collisions()
    assert snapshot() == previous

    result = invoke("verify", right, "--model", "--dump-core", "--dump-runtime")
    assert result.splitlines()[0] == "42" and "verified with " not in result, result
    typed, runtime = result.split("runtime-core entry=")
    assert "  rocq kernel " in typed and "plus_zero" not in runtime
    direct = root / "direct.v"
    status = invoke("verify", right, "--prover", "rocq", "--emit-rocq", direct)
    assert status.startswith("verified with Rocq "), status
    assert direct.read_bytes() == rocq.read_bytes()
    failed = root / "rejected.v"
    rejected = invoke("build", left, "--emit-rocq", failed, "-o", batch,
                      "--dump-core", "--dump-runtime", error="E_REFL")
    assert "unverified obligations" in rejected and "runtime-core" not in rejected
    assert "(ebi_add 0 k_N)" in failed.read_text() and failed.read_bytes() != direct.read_bytes()
    assert snapshot() == previous

    right.write_text(right.read_text().replace("42.", "43."))
    for args, err, env in [
        ((left, *options), "E_REFL", {}),
        ((right, *options), "E_ROCQ_TOOL", {"EBI_ROCQCHK": "/missing/rocqchk"}),
        ((right, "--emit-rocq", batch / "plus_r.o" / "Model.v", "-o", batch),
         "E_OUTPUT_COLLISION", {}),
    ]:
        invoke("build", *args, error=err, **env)
        assert snapshot() == previous
    invoke("build", right, *options)
    assert rocq.read_bytes() != previous[rocq.relative_to(batch)]
    assert (batch / "plus_r.o").read_bytes() != previous[Path("plus_r.o")]
    assert (batch / "plus_r.ebii").read_bytes() != previous[Path("plus_r.ebii")]
    assert (batch / "notes").read_text() == "preserved"
    assert not any(p.suffix in {".vo", ".glob", ".vos", ".vok"} for p in batch.rglob("*"))
    print("PASS M03/M08/M09 Rocq model, interface and LLVM batch publication and rollback")
