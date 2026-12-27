"""Check native selection, frontend packages and transactional publication."""

import contextlib
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor, wait

EBI = str(Path(sys.argv[1]).resolve(strict=True))
REPO = Path(__file__).resolve().parents[1]


def command(*args, error=None):
    # Ordinary code must also build on a machine without the proof toolchain.
    options = {**os.environ, "EBI_ROCQ": str(root / "missing-rocq"),
               "EBI_ROCQCHK": str(root / "missing-rocqchk")}
    result = subprocess.run([EBI, *args], cwd=root, env=options, capture_output=True,
                            text=True, timeout=45)
    if error is None:
        if result.returncode:
            raise AssertionError((args, result.stdout, result.stderr))
    else:
        if result.returncode != 1 or error not in result.stderr:
            raise AssertionError((args, error, result.returncode, result.stdout, result.stderr))
    return result.stdout.strip()


def snapshot(path):
    return {p.relative_to(path): p.read_bytes() if p.is_file() else None
            for p in path.rglob("*")}


def source(folder, module, value):
    file = folder / f"{module}.ebi"
    file.write_text(f"-module({module}).\n-export([main/0]).\n"
                    f"-spec main() -> u32().\nmain() -> {value}.\n")
    return file


@contextlib.contextmanager
def read_batch(folder):
    """Pin one directory generation while opening several independent files."""
    fd = os.open(folder.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(fd, fcntl.LOCK_SH)
        yield snapshot(folder)
    finally:
        os.close(fd)


def selection():
    demo = source(root, "demo", 42)
    default = root / "out"
    command("check", demo)
    assert command("verify", demo) == "checked (no dependent obligations)"
    assert not default.exists()
    command("build", demo)
    expected = snapshot(default)
    assert set(expected) == {Path("demo.o"), Path("demo.abi.json")}
    assert expected[Path("demo.o")].startswith(b"\x7fELF")
    abi = json.loads(expected[Path("demo.abi.json")])
    assert abi["module"] == "demo" and abi["target"] == "x86_64-unknown-linux-gnu"
    assert [entry["function"] for entry in abi["entries"]] == ["demo:main/0"]

    explicit = root / "explicit"
    selectors = ["--backend", "llvm", "--prover", "rocq", "--llvm-target", "linux-x86_64"]
    command("build", demo, *selectors, "-O2", "-o", explicit)
    assert snapshot(explicit) == expected

    reports = ["--emit-llvm", "--emit-asm", "--layout-report", "--allocation-report",
               "--opt-report", "--emit-interface"]
    full = root / "full"
    command("build", demo, *reports, "-o", full)
    generated = snapshot(full)
    assert set(generated) == {Path("demo." + ext) for ext in
                              ("o", "abi.json", "ebii", "before.ll", "ll", "s", "layout.json",
                               "allocation.json", "opt.json")}
    command("build", demo, *selectors, *reports, "-o", explicit)
    assert snapshot(explicit) == generated

    library = root / "lib"
    command("check", demo, "--emit-interface", "-o", library)
    assert snapshot(library) == {Path("demo.ebii"): generated[Path("demo.ebii")]}
    command("check", demo, "--emit-interface", "-o", full, error="E_OUTPUT_COLLISION")
    assert snapshot(full) == generated

    # Option validation precedes any source I/O or creation of a release.
    absent = root / "unpublished"
    for opts, reason in (
        (["--backend", "unknown"], "unknown backend"),
        (["--prover", "unknown"], "unknown prover"),
        (["--llvm-target", "unknown"], "unknown LLVM target"),
        (["--prover", "rocq", "--prover", "rocq"], "duplicate option"),
        (["--backend", "llvm", "--backend", "llvm"], "duplicate option"),
        (["--entry", "main"], "--entry requires --model"),
        (["--emit-rocq", "wrong.txt"], "--emit-rocq requires a .v file"),
        (["--model"], "--model requires verify"),
        (["--unknown"], "unknown option"),
    ):
        command("build", "missing.ebi", *opts, "-o", absent, error=reason)
    command("verify", demo, "--emit-interface", error="--emit-interface requires check or build")
    command("check", demo, "--emit-asm", error="requires build")
    command("build", demo, "-O0", "-O3", "-o", absent, error="E_LLVM_OPTION")
    assert not absent.exists()

    proof = root / "proof.ebi"
    proof.write_text("-module(proof).\n-export([main/0]).\n-total([main/0]).\n"
                     "-spec main() -> ebi:nat(42).\nmain() -> 42.\n")
    command("build", proof, "--emit-rocq", default / "Model.v", error="E_ROCQ_TOOL")
    assert snapshot(default) == expected
    runtime = os.getenv("EBI_TEST_RUNTIME")
    if runtime in ("0", "1"):
        # No allocation, slice construction or store is visible in this
        # module. The checked parameter alone requires a handle context.
        inspect = root / "inspectbyte.ebi"
        inspect.write_text("-module(inspectbyte).\n-export_ebi([first/1]).\n"
                           "-spec first(borrow_mut(slice(1,u8()))) -> u8().\n"
                           "first(S) -> ebi_slice:get(S,0).\n")
        if runtime == "0":
            command("build", inspect, "-o", absent,
                    error="native resources require EBI_ENABLE_RUNTIME=ON")
            assert not absent.exists()
        else:
            views = root / "views"
            command("build", inspect, "-o", views, "--no-inline", "-O0")
            abi = json.loads((views / "inspectbyte.abi.json").read_bytes())
            assert abi["abi"].endswith("+resources-v1")
            assert "ebi_rt_v1_load_u8" in abi["runtime_imports"]
            assert abi["entries"][0]["visibility"] == "internal"
        code = (REPO / "spec" / "06-regions.md").read_text().split("-module(points).", 1)[1]
        (root / "points.ebi").write_text("-module(points)." + code.split("```", 1)[0])
        if runtime == "0":
            command("build", "points.ebi", "-o", absent,
                    error="E_TARGET_CAPABILITY: llvm/linux-x86_64 stack requires EBI_ENABLE_RUNTIME=ON")
            assert not absent.exists()
        else:
            stack = root / "stack"
            command("build", "points.ebi", "-o", stack)
            assert set(snapshot(stack)) == {Path("points.o"), Path("points.abi.json")}


def transactional_updates():
    out = root / "multi"
    out.mkdir()
    (out / "sentinel").write_text("keep this")
    private = out / "private"
    private.mkdir(mode=0o700)
    (private / "sentinel").write_text("private")
    (private / "alias").symlink_to("sentinel")
    first = source(root, "first", 1)
    second = source(root, "second", 1)
    args = ["build", first, second, "-o", out]
    command(*args)
    previous = snapshot(out)
    assert set(previous) == {Path(name) for name in ("first.o", "second.o", "first.abi.json",
                            "second.abi.json", "sentinel",
                            "private", "private/sentinel", "private/alias")}
    assert private.stat().st_mode & 0o777 == 0o700
    assert (private / "alias").readlink() == Path("sentinel")
    source(root, "first", 2)
    source(root, "second", 2)

    # Simulate a failed second destination and verify the first never changes.
    (out / "second.o").unlink()
    (out / "second.o").mkdir()
    blocked = snapshot(out)
    command(*args, error="non-regular artifact")
    assert snapshot(out) == blocked
    (out / "second.o").rmdir()
    (out / "second.o").symlink_to("sentinel")
    command(*args, error="non-regular artifact")
    assert (out / "second.o").readlink() == Path("sentinel")
    assert (out / "sentinel").read_text() == "keep this"
    (out / "second.o").unlink()
    (out / "second.o").write_bytes(previous[Path("second.o")])
    command(*args)
    updated = snapshot(out)
    assert updated[Path("sentinel")] == b"keep this"
    assert all(updated[Path(name)] != previous[Path(name)]
               for name in ["first.o", "second.o"])

    # Concurrent publishers share the parent directory lock with readers.
    # Each individual snapshot must match a complete checked generation.
    source(root, "first", 1)
    source(root, "second", 1)
    with ThreadPoolExecutor(max_workers=2) as pool:
        with read_batch(out) as pinned:
            workers = [pool.submit(command, *args) for _ in range(2)]
            assert pinned == updated
        while any(not w.done() for w in workers):
            with read_batch(out) as version:
                assert version in (previous, updated)
            wait(workers, timeout=0.02)
        for worker in workers:
            worker.result()
    assert snapshot(out) == previous
    assert not list(root.glob("ebi.*")), "stale staging directory"


with tempfile.TemporaryDirectory(prefix="ebi-targets-") as tmp:
    root = Path(tmp)
    selection()
    transactional_updates()
    print("LLVM defaults, option checks, packages and atomic publication passed")
