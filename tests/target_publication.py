"""U13/U16/U17. Check the whole staged batch and re-publish over an older one."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable

EBI, *PROBE = map(executable, sys.argv[1:])
RUNTIME = os.getenv("EBI_TEST_RUNTIME", "1") == "1"
CASES = Path(__file__).parent / "heap_updates"
FLAGS = ("--emit-llvm", "--emit-asm", "--layout-report", "--opt-report", "--allocation-report")
SUFFIXES = (".before.ll", ".ll", ".s", ".allocation.json", ".layout.json", ".opt.json")


def invoke(*args, error=None):
    p = subprocess.run(args, cwd=work, capture_output=True, text=True, timeout=90,
                       env=dict(os.environ, EBI_ROCQ=str(work / "absent")))
    if p.returncode != int(error is not None) or (error and error not in p.stderr):
        raise AssertionError((args, error, p.returncode, p.stderr[-1300:], p.stdout[-600:]))
    return p.stderr


def snapshot(folder):
    return {f.relative_to(folder): ("link", os.readlink(f)) if f.is_symlink() else f.read_bytes()
            for f in folder.rglob("*") if f.is_symlink() or f.is_file()}


def refused(folder, *args):
    previous = snapshot(folder)
    invoke(*args, error="E_OUTPUT_COLLISION")
    assert snapshot(folder) == previous, args


def link_options():
    target = work / "unsupported"
    target.mkdir()
    (target / "keep").write_bytes(b"existing release")
    before = snapshot(target)
    opts = ("move_set.ebi", "--link-runtime", "missing.a", "-o", target)
    invoke(EBI, "check", "--backend", "llvm", *opts, error="--link-runtime requires build")
    invoke(EBI, "build", "--link-runtime", "other.a", *opts, error="duplicate option --link-runtime")
    # The first unavailable layer depends on the configured build.
    error = invoke(EBI, "build", *opts, error="E_")
    assert invoke(EBI, "build", "--backend", "llvm", *opts, error="E_") == error
    expected = (("E_RUNTIME_BINDING:", "E_LINK_UNSUPPORTED:") if RUNTIME else
                ("E_LLVM_UNSUPPORTED:",))
    assert any(code in error for code in expected), error
    assert snapshot(target) == before
    print("PASS unsupported link options and missing runtime:", error.strip())


def model_collisions(folder, module):
    # The diagnostic path has a valid suffix, but names an existing artifact.
    alias = folder / "Misplaced.v"
    for suffix in (".ebii", ".o", ".abi.json", *SUFFIXES):
        target = folder / (module + suffix)
        assert target.is_file()
        alias.symlink_to(target.name)
        refused(folder, EBI, "check", "other.ebi", "--emit-rocq", alias)
        refused(folder, EBI, "build", "other.ebi", "-o", folder, "--emit-rocq", alias)
        alias.unlink()


def scalar():
    folder = work / "scalar"
    args = (EBI, "build", "other.ebi", "-o", folder, "--emit-interface")
    invoke(*args, *FLAGS)
    model_collisions(folder, "other")
    # Protect all sidecar classes even when a second module is published.
    first = snapshot(folder)
    invoke(EBI, "build", "standalone.ebi", "-o", folder)
    assert first.items() <= snapshot(folder).items()
    other = (folder / "standalone.o").read_bytes()
    for ext in SUFFIXES:
        path = folder / ("other" + ext)
        original = path.read_bytes()
        path.write_bytes(original + b"\n")
        refused(folder, *args)
        path.write_bytes(original)
    invoke(*args)
    assert all(not (folder / ("other" + ext)).exists() for ext in SUFFIXES)
    assert (folder / "standalone.o").read_bytes() == other
    print("PASS scalar sidecar ownership, edit refusal and retirement")


def batches():
    native = work / "native"
    args = (EBI, "build", "move_set.ebi", "-o", native, "--emit-interface")
    source.write_text(base)
    invoke(*args, "-O1", *FLAGS)
    abi = native / "move_set.abi.json"
    info = json.loads(abi.read_bytes())
    assert info["updates"][0]["result_source"] == "input"
    assert info["companion_sha256"] == {
        ext: hashlib.sha256((native / ("move_set" + ext)).read_bytes()).hexdigest()
        for ext in SUFFIXES
    }
    sentinel = native / "other.ll"
    sentinel.write_text("user data\n")
    model_collisions(native, "move_set")
    source.write_text(replacement)
    sidecar = native / "move_set.s"
    original = sidecar.read_bytes()
    sidecar.write_bytes(original + b"# edited\n")
    refused(native, *args, "-O2")
    sidecar.unlink()
    sidecar.symlink_to(sentinel)
    refused(native, *args, "-O2")
    sidecar.unlink()
    sidecar.write_bytes(original)
    # A previous report cannot designate an arbitrary path for removal.
    previous = abi.read_bytes()
    abi.unlink()
    refused(native, *args, "-O2")
    info["companion_sha256"]["../other.ll"] = hashlib.sha256(sentinel.read_bytes()).hexdigest()
    abi.write_text(json.dumps(info))
    invoke(*args, "-O2", "--layout-report")
    assert abi.read_bytes() != previous
    assert json.loads(abi.read_bytes())["updates"][0]["result_source"] == "fresh"
    assert set(json.loads(abi.read_bytes())["companion_sha256"]) == {".layout.json"}
    for suffix in SUFFIXES:
        assert (native / ("move_set" + suffix)).exists() == (suffix == ".layout.json")
    assert sentinel.read_text() == "user data\n"
    invoke(*args, "-O3")
    assert not (native / "move_set.layout.json").exists()
    assert sentinel.read_text() == "user data\n"
    print("PASS atomic batch refresh, collision refusal and retained user files")


def tamper(probe):
    for module, prefix in (("typed_sample", "E_CELL_ARTIFACT"), ("move_set", "E_UPDATE_ARTIFACT")):
        folder = work / ("inspect_" + module)
        command = (probe, CASES / (module + ".ebi"), folder, "-O1")
        invoke(*command)
        invoke(*command, "--verify-batch")
        for suffix in (".abi.json", *SUFFIXES):
            file = folder / (module + suffix)
            previous = file.read_bytes()
            file.write_bytes(previous + b"\n")
            reason = invoke(*command, "--verify-batch", error=prefix)
            assert file.name in reason, reason
            file.unlink()
            invoke(*command, "--verify-batch", error=prefix)
            file.write_bytes(previous)
        (folder / (module + ".abi.json")).unlink()
        invoke(*command, "--verify-only")
        print("PASS", module, "separate object probe and seven missing or modified companions")


with TemporaryDirectory(prefix="ebi-publication-") as tmp:
    work = Path(tmp)
    base = (CASES / "move_set.ebi").read_text()
    replacement = (CASES / "renewset.ebi").read_text().replace("renewset", "move_set")
    source = work / "move_set.ebi"
    source.write_text(base)
    (work / "other.ebi").write_text("-module(other).\n-export([main/0]).\n-spec main() -> u32().\nmain() -> 42.\n")
    (work / "standalone.ebi").write_text("-module(standalone). -export([f/0]). -spec f() -> u8(). f() -> 7.\n")
    link_options()
    scalar()
    if RUNTIME:
        batches()
    if PROBE:
        tamper(*PROBE)
