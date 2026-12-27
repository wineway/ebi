"""TH4/SU6. Replay a linked batch from source without modifying it."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
from tempfile import TemporaryDirectory

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("ebi", type=Path)
parser.add_argument("runtime", type=Path)
parser.add_argument("--proof", action="store_true")
config = parser.parse_args()
EBI, RUNTIME = config.ebi.resolve(), config.runtime.resolve()
CASES = Path(__file__).resolve().parent / "heap_updates"
FLAGS = ("--emit-interface", "--emit-llvm", "--emit-asm", "--layout-report",
         "--opt-report", "--allocation-report")
LINK = ("--link-runtime", RUNTIME)
BAD = "E_LINK_ARTIFACT:"
OK = "(read-only, sealed image loaded, future_loads=unbound)"


def invoke(*args, error=None, **env):
    run_env = os.environ.copy()
    if not config.proof:
        run_env["EBI_ROCQ"] = str(root / "missing")
    run_env.update(env)
    proc = subprocess.run([EBI, *args], cwd=root, text=True, capture_output=True,
                          timeout=180 if config.proof else 90, env=run_env)
    if proc.returncode != int(bool(error)) or (error and error not in proc.stderr):
        raise AssertionError((args, proc.returncode, error, proc.stdout[-300:], proc.stderr[-700:]))
    if error:
        assert "verified linked batch" not in proc.stdout, proc.stdout[-300:]
    return proc.stdout


def snapshot(folder):
    # A read-only check cannot republish even exactly matching bytes.
    entries = {}
    for p in (folder, *folder.rglob("*")):
        info = p.lstat()
        data = (os.readlink(p) if p.is_symlink() else
                hashlib.sha256(p.read_bytes()).digest() if p.is_file() else None)
        entries[p.relative_to(folder)] = (info.st_ino, info.st_mtime_ns, info.st_mode, data)
    return entries


def replay(folder, *args, error=None, **env):
    initial = snapshot(folder)
    out = invoke("build", *args, "--verify-only", "-o", folder, error=error, **env)
    if not error:
        assert out.rstrip().endswith(OK), out[-300:]
    assert snapshot(folder) == initial, args


def options():
    src = root / "move_set.ebi"
    folder = root / "absent" / "no-batch"
    for action in ("check", "verify"):
        invoke(action, src, "--verify-only", *LINK, error="--verify-only requires build")
    invoke("build", src, "--verify-only", error="requires build with --link-runtime")
    invoke("build", src, *LINK, "--verify-only", "--verify-only", error="duplicate option")
    invoke("build", src, *LINK, "--verify-only", "--model", error="--model requires verify")
    invoke("build", src, *LINK, "--verify-only", "--emit-interface", "--verify-memory", "x",
           error="cannot be combined with --emit-interface")
    invoke("build", src, *LINK, "-o", folder, "--verify-only", error=BAD)
    assert not folder.parent.exists()
    assert "--verify-only" in invoke("--help")


def matrix():
    folder = root / "versions"
    source = root / "record_replace.ebi"
    for n in range(4):
        args = (source, *LINK, f"-O{n}", *FLAGS)
        invoke("build", *args, "-o", folder)
        replay(folder, *args, "--dump-core", "--no-normalization-cache")
        replay(folder, source, *LINK, *FLAGS, f"-O{(n+1)%4}", error=BAD)
    (folder / "notes").write_text("unrelated")
    replay(folder, *args)
    replay(folder, *args[:-1], error=BAD)
    replay(folder, *args, "--no-loop-versioning", error=BAD)
    replay(folder, *args, "--no-partial-specialization", error=BAD)
    replay(folder, *(a for a in args if a != "--emit-interface"), error=BAD)
    replay(folder, *args, TMPDIR=str(folder), error="temporary directory must be outside")
    wrong = root / "wrong.a"
    wrong.write_bytes(b"wrong")
    replay(folder, source, "--link-runtime", wrong, "-O3", *FLAGS, error="E_RUNTIME_BINDING")
    other = root / "batch-alias"
    other.symlink_to(folder, target_is_directory=True)
    invoke("build", *args, "--verify-only", "-o", other, error=BAD)
    parent_alias = root / "parent-alias"
    parent_alias.symlink_to(root, target_is_directory=True)
    invoke("build", *args, "--verify-only", "-o", parent_alias / folder.name, error=BAD)
    # A lexical collapse of ".." across a directory symlink can otherwise
    # verify a different output directory from the one the user supplied.
    nested = folder / "inside"
    nested.mkdir()
    (root / "alias").symlink_to(nested, target_is_directory=True)
    invoke("build", *args, "--verify-only", "-o", "alias/../versions", error=BAD)
    invoke("build", *args, "--verify-only", "-o", "absent/../versions", error=BAD)
    for path in (root / "external.v", root / "never-created" / "Model.v"):
        replay(folder, *args, "--emit-rocq", path, error="model inside the batch")
        assert not path.exists()
    # Failure to produce a fresh model cannot write even a requested in-batch file.
    model = folder / "Model.v"
    model.write_text("preserve this")
    replay(folder, *args, "--emit-rocq", model, error="no verified definitions")
    for item in sorted(folder.glob("record_replace.*")):
        original = item.read_bytes()
        item.write_bytes(original + b"extra")
        replay(folder, *args, error=BAD)
        item.unlink()
        replay(folder, *args, error=BAD)
        target = root / ("copy-" + item.name)
        target.write_bytes(original)
        item.symlink_to(target)
        replay(folder, *args, error=BAD)
        item.unlink()
        target.rename(item)
    shared = folder / "record_replace.so"
    saved = shared.rename(root / shared.name)
    os.mkfifo(shared)
    replay(folder, *args, error=BAD)
    shared.unlink()
    saved.rename(shared)
    replay(folder, *args)
    print("Replayed four linked levels, checked every companion and preserved directory contents")


def dependencies():
    # Neither comments nor these declarations affect the emitted instructions.
    # Independent replay must still bind their bytes, even without an interface.
    src = root / "move_set.ebi"
    src.write_bytes(b'-include("outer.hrl").\n' + src.read_bytes())
    (root / "outer.hrl").write_text('-include("inner.hrl").\n')
    leaf = root / "inner.hrl"
    leaf.write_text('-include("outer.hrl").\n-spec hints:f() -> atom().\n')
    dest = root / "dependencies"
    invoke("build", src, *LINK, "-o", dest)
    abi = json.loads((dest / "move_set.abi.json").read_bytes())
    assert len(abi["link_inputs_sha256"]) == 64
    other = root / "copy of archive.a"
    shutil.copyfile(RUNTIME, other)
    replay(dest, src.name, "--link-runtime", other, "--backend", "llvm", "-O2")
    for path in (src, leaf):
        original = path.read_bytes()
        path.write_bytes(original + b"% changed\n")
        replay(dest, src, *LINK, error=BAD)
        path.write_bytes(original)
    # An extra native companion for this module cannot be silently retired.
    stale = dest / "move_set.ll"
    stale.write_text("stale")
    replay(dest, src, *LINK, error="E_OUTPUT_COLLISION")
    stale.unlink()
    package = dest / "move_set.ebii"
    package.write_bytes(b"not a retained package")
    replay(dest, src, *LINK, error="E_INTERFACE:")
    package.unlink()
    replay(dest, src, *LINK)
    print("Replayed transitive headers, effective options and retained interface checks")


def locked():
    # Signal from --dump-core follows the last source read. Restore the original
    # header before releasing the publisher lock, preserving only the mismatch
    # in the actual source snapshot used to build this verification request.
    dest, leaf = root / "dependencies", root / "inner.hrl"
    original = leaf.read_bytes()
    leaf.write_bytes(original + b"% racing change\n")
    old = snapshot(dest)
    fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        args = [EBI, "build", root / "move_set.ebi", *LINK, "-o", dest, "--verify-only", "--dump-core"]
        with subprocess.Popen(args, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
            try:
                assert select.select([child.stdout], [], [], 45)[0] and child.stdout.read(1)
                leaf.write_bytes(original)
                try:
                    child.communicate(timeout=1)
                except subprocess.TimeoutExpired:
                    pass
                else:
                    raise AssertionError("recheck finished while publisher held the lock")
                fcntl.flock(fd, fcntl.LOCK_UN)
                out, err = child.communicate(timeout=60)
                assert child.returncode == 1 and BAD.encode() in err, (out[-300:], err[-500:])
            finally:
                if child.poll() is None:
                    child.kill()
    finally:
        os.close(fd)
    assert snapshot(dest) == old
    replay(dest, root / "move_set.ebi", *LINK)
    print("Rechecked the exact sources originally loaded before the publisher lock")


def source_paths():
    # Both ".." steps traverse directory links. Local includes still resolve
    # beside the input filename, even when the file itself is a symlink.
    files, headers, origin = root / "files", root / "headers", root / "origin"
    for directory, name in ((files, "src-link"), (headers, "header-link")):
        (directory / "child").mkdir(parents=True)
        (root / name).symlink_to(directory / "child", target_is_directory=True)
    origin.mkdir()
    source = origin / "move_set.ebi"
    source.write_bytes(b'-include("local.hrl").\n-include("required.hrl").\n' +
                       (CASES / source.name).read_bytes())
    (files / source.name).symlink_to(source)
    (files / "local.hrl").write_text("-spec details:value() -> atom().\n")
    (headers / "required.hrl").write_text("-spec details:other() -> atom().\n")
    (origin / "local.hrl").write_text("wrong input directory")
    (root / "required.hrl").write_text("wrong search directory")
    dest, plain = root / "resolved", root / "ordinary"
    args = ("src-link/../move_set.ebi", "-I", "header-link/..", "--emit-interface")
    invoke("build", *args, *LINK, "-o", dest)
    replay(dest, files / source.name, "-I", headers, "--emit-interface", *LINK)
    invoke("check", *args, "-o", plain)
    assert (dest / "move_set.ebii").read_bytes() == (plain / "move_set.ebii").read_bytes()
    replay(dest, "missing/../files/move_set.ebi", *args[1:], *LINK, error="input file not found")
    replay(dest, args[0], "-I", "missing/../headers", "--emit-interface", *LINK,
           error="cannot find .hrl interface")
    print("Replayed physical input directories and preserved checked package bytes")


def proof_model():
    dest = root / "checked-model"
    model = dest / "proof" / "Model.v"
    args = (CASES / "move_set.ebi", CASES.parent / "verification/cases/plus_r.ebi",
            *LINK, "--emit-rocq", model)
    invoke("build", *args, "-o", dest)
    replay(dest, *args, EBI_ROCQ=str(root / "missing"), error="E_ROCQ_TOOL")
    replay(dest, *args)
    alias = dest / "alias"
    alias.symlink_to(model.parent, target_is_directory=True)
    replay(dest, *args[:-1], alias / model.name, error="model inside the batch")
    alias.unlink()
    model.write_bytes(model.read_bytes() + b"\n(* changed *)\n")
    replay(dest, *args, error=BAD)
    print("Rechecked the proof and compared the published Rocq model without overwriting it")


with TemporaryDirectory(prefix="ebi-linked-recheck-") as temp:
    root = Path(temp)
    if config.proof:
        proof_model()
    else:
        for name in ("move_set.ebi", "record_replace.ebi"):
            shutil.copyfile(CASES / name, root / name)
        options()
        matrix()
        dependencies()
        locked()
        source_paths()
