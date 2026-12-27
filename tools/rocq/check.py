"""Exercise the RI2 installation checks without altering the installed files."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from toolchain import CONTRIB, LOCK, MEMORY, OCAML, install, verify


def reject(call, message, case):
    try:
        call()
    except ValueError as error:
        if message not in str(error):
            raise
        print(f"PASS rejected {case}")
        return
    raise ValueError(f"accepted {case}")


def mirror(src, dst, pure):
    for top in ("bin", "dist"):
        for path in (src / top).rglob("*"):
            rel = path.relative_to(src)
            if pure and any(rel.is_relative_to(CONTRIB / name) for name in MEMORY):
                continue
            if path.is_file():
                (dst / rel).parent.mkdir(parents=True, exist_ok=True)
                try:
                    os.link(path, dst / rel)
                except OSError as error:
                    raise ValueError(
                        "cannot hard-link the toolchain. Use --scratch with a writable "
                        "directory on the same file system and a user-owned installation"
                    ) from error


def missing_iris(src, work, compiler):
    # The first numeric goal is provable. The later missing Iris import
    # cannot be diagnosed as a failure at that earlier source position.
    pure = work / "without Iris"
    mirror(src, pure, True)
    env = dict(os.environ, EBI_ROCQ=str(pure / "bin/rocq"),
               EBI_ROCQCHK=str(pure / "bin/rocqchk"))
    case = Path(__file__).resolve().parents[2] / "tests/rocq/local_size.ebi"
    r = subprocess.run([compiler, "verify", case, "--prover", "rocq", "--verify-memory",
                        case.with_suffix(".memory"), "--dump-core"], cwd=work, env=env,
                       text=True, capture_output=True, timeout=300)
    if (r.returncode != 1 or "E_ROCQ_LIBRARY" not in r.stderr or "Iris" not in r.stderr
            or ": error: E_" in r.stderr or "verified goal" in r.stdout):
        raise ValueError(f"incorrect missing-library diagnostic: {r.stderr}")
    print("PASS missing Iris is a library error")


def check(src, work, pure):
    verify(src, pure)
    copy = work / "test copy"
    mirror(src, copy, pure)
    verify(copy, pure)
    if pure:
        reject(lambda: verify(copy, False), "mismatch in iris, stdpp", "missing memory libraries")

    lib = Path("dist") / OCAML
    targets = [
        (Path("bin/rocq"), "pure"),
        (Path("bin/rocqchk"), "pure"),
        (Path("dist/usr/bin/rocq"), "pure"),
        (Path("dist/usr/bin/rocqchk"), "pure"),
        (lib / "rocq-runtime/rocqworker", "pure"),
        (lib / "rocq-runtime/plugins/ltac/ltac_plugin.cmxs", "pure"),
        (lib / "coq/theories/Init/Prelude.vo", "pure"),
        (CONTRIB / "Stdlib/micromega/Lia.vo", "pure"),
    ]
    if not pure:
        targets.extend([
            (CONTRIB / "stdpp/base.vo", "stdpp"),
            (CONTRIB / "iris/program_logic/ownp.vo", "iris"),
        ])

    def verify_copy():
        verify(copy, pure)

    # Never open a hard link for writing. Replace only directory entries in
    # the temporary mirror. A bad launcher must be rejected before execution.
    for rel, group in targets:
        path = copy / rel
        scratch = work / "replacement"
        scratch.write_bytes(b"invalid\n")
        scratch.chmod(path.stat().st_mode & 0o777)
        scratch.replace(path)
        reject(verify_copy, f"mismatch in {group}", str(rel))
        path.unlink()
        os.link(src / rel, path)
    extra = copy / CONTRIB / "extra.vo"
    extra.write_bytes(b"unexpected module")
    reject(verify_copy, "mismatch in pure", "extra module")
    extra.unlink()
    extra.symlink_to(src / "bin/rocq")
    reject(verify_copy, "unexpected file type", "symbolic link")
    extra.unlink()

    archive = work / Path(LOCK["packages"][0]["path"]).name
    archive.write_bytes(b"broken package")
    target = work / "incomplete"
    reject(lambda: install(target, pure, work), "wrong SHA-256", "corrupted archive")
    if target.exists():
        raise ValueError("failed installation was published")
    verify_copy()
    verify(src, pure)
    print("PASS original installation and restored copy")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--pure", action="store_true", help="test without Iris or std++")
    parser.add_argument("--compiler", type=Path, help="also check Ebi's missing-library diagnostic")
    parser.add_argument("--scratch", type=Path,
                        help="writable directory on the toolchain file system")
    args = parser.parse_args()
    root = args.directory.resolve()
    try:
        parent = args.scratch.resolve() if args.scratch else root.parent
        if any(parent.is_relative_to(root / top) for top in ("bin", "dist")):
            raise ValueError("--scratch cannot be inside the checked library trees")
        with tempfile.TemporaryDirectory(dir=parent, prefix=".rocq-test-") as tmp:
            check(root, Path(tmp), args.pure)
            if args.compiler:
                missing_iris(root, Path(tmp), args.compiler.resolve())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f"Rocq toolchain test failed: {error}")
