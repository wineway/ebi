"""Install or verify the pinned Linux amd64 batch prover in an isolated directory."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile


LOCK = json.loads(Path(__file__).with_name("toolchain.lock.json").read_text())
OCAML = Path("usr/lib/x86_64-linux-gnu/ocaml") / LOCK["versions"]["ocaml"]
CONTRIB = Path("dist") / OCAML / "coq/user-contrib"
APPS = ("rocq", "rocqchk")
MEMORY = ("iris", "stdpp")


def sha256(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def download(urls, dest, digest, size):
    for url in urls:
        print(f"Fetching {url}", file=sys.stderr, flush=True)
        cmd = ["curl", "-q", "--fail", "--silent", "--show-error", "--location",
               "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "15",
               "--max-time", "240", "--retry", "2", "--retry-all-errors",
               "--max-filesize", str(size), "--output", dest, url]
        if subprocess.run(cmd).returncode == 0 and sha256(dest) == digest:
            return
        dest.unlink(missing_ok=True)
    raise ValueError(f"could not download a verified copy of {dest.name}")


def extract(deb, dest):
    # Copy only regular files needed to run and inspect the native batch tools.
    # Do not run package hooks, follow archive links or modify the system prefix.
    programs = {Path("usr/bin") / name for name in (*APPS, "ocamlfind")}
    with subprocess.Popen(["dpkg-deb", "--fsys-tarfile", deb], stdout=subprocess.PIPE) as proc:
        with tarfile.open(fileobj=proc.stdout, mode="r|") as stream:
            for member in stream:
                rel = Path(member.name)
                if not member.isfile() or rel.is_absolute() or ".." in rel.parts:
                    continue
                if rel not in programs and not (
                    rel.is_relative_to(OCAML) and
                    (rel.suffix in (".cmxs", ".vo", ".so", ".v") or
                     rel.name in ("META", "rocqworker"))
                ):
                    continue
                path = dest / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                with path.open("xb") as out:
                    shutil.copyfileobj(stream.extractfile(member), out)
                path.chmod(member.mode & 0o755)
        proc.stdout.read()
        if proc.wait():
            raise ValueError(f"failed to unpack {deb.name}")


def launcher(app):
    # Remove inherited Rocq, OCaml and user-specific library search paths.
    return f"""#!/bin/sh
set -eu
base=$(CDPATH= cd -- "${{0%/*}}/../dist/usr" && pwd -P)
o="$base/{OCAML.relative_to("usr")}"
exec /usr/bin/env -i HOME=/nonexistent LANG=C.UTF-8 PATH="$base/bin:/usr/bin:/bin" \\
    OCAMLFIND_CONF=/dev/null OCAMLPATH="$o" OCAMLLIB="$o" \\
    ROCQLIB="$o/coq" ROCQRUNTIMELIB="$o/rocq-runtime" "$base/bin/{app}" "$@"
"""


def fingerprints(root):
    # Pin the whole search trees. Checking a list of expected files alone
    # would not detect additional modules capable of shadowing a dependency.
    trees = {name: hashlib.sha256() for name in ("pure", *MEMORY)}
    for top in ("bin", "dist"):
        if not stat.S_ISDIR((root / top).lstat().st_mode):
            raise ValueError(f"expected a directory at {root / top}")
        for path in sorted((root / top).rglob("*")):
            mode = path.lstat().st_mode
            if stat.S_ISDIR(mode):
                continue
            if not stat.S_ISREG(mode):
                raise ValueError(f"unexpected file type at {path}")
            rel = path.relative_to(root)
            group = next((n for n in MEMORY if rel.is_relative_to(CONTRIB / n)), "pure")
            trees[group].update(f"{stat.S_IMODE(mode):o} {sha256(path)} {rel}\n".encode())
    empty = hashlib.sha256().digest()
    return {k: v.hexdigest() for k, v in trees.items() if v.digest() != empty}


def verify(root, pure):
    trees = fingerprints(root)
    expected = LOCK["trees"]
    if pure and set(trees) == {"pure"}:
        expected = {"pure": expected["pure"]}
    if trees != expected:
        changed = [n for n in expected if trees.get(n) != expected[n]]
        raise ValueError(f"toolchain mismatch in {', '.join(changed)} under {root}")
    # Run only after checking the executables, workers, wrappers and libraries.
    for app, banner in LOCK["banners"].items():
        p = subprocess.run([root / "bin" / app, "--version"], timeout=15, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=True)
        if p.stdout.strip() != banner:
            raise ValueError(f"unexpected {app} version {p.stdout!r}")
    versions = {k: v for k, v in LOCK["versions"].items() if k not in MEMORY or k in trees}
    return {"root": str(root), "versions": versions, "trees": trees}


def install(root, pure, archives):
    root.parent.mkdir(parents=True, exist_ok=True)
    if root.exists() and (not root.is_dir() or any(root.iterdir())):
        return verify(root, pure)
    with tempfile.TemporaryDirectory(dir=root.parent, prefix=".rocq-") as tmp:
        staging = Path(tmp) / "toolchain"
        for row in LOCK["packages"]:
            if pure and row["name"] in ("libcoq-iris", "libcoq-stdpp"):
                continue
            name = Path(row["path"]).name
            if archives:
                deb = archives / name
                if sha256(deb) != row["sha256"]:
                    raise ValueError(f"wrong SHA-256 for {deb}")
            else:
                deb = Path(tmp) / name
                urls = [base + row["path"] for base in LOCK["mirrors"]]
                download(urls, deb, row["sha256"], row["size"])
            extract(deb, staging / "dist")
            if not archives:
                deb.unlink()
        (staging / "bin").mkdir()
        for app in APPS:
            path = staging / "bin" / app
            path.write_text(launcher(app))
            path.chmod(0o755)
        verify(staging, pure)
        staging.rename(root)
    return verify(root, pure)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for action in ("install", "verify"):
        cmd = commands.add_parser(action)
        cmd.add_argument("directory", type=Path)
        cmd.add_argument("--pure", action="store_true", help="allow a toolchain without Iris and std++")
        if action == "install":
            cmd.add_argument("--archives", type=Path, help="read all pinned .deb files here offline")
    args = parser.parse_args()
    root = args.directory.resolve()
    if os.pathsep in str(root):
        raise ValueError("the tool directory must not contain the OCaml search path separator")
    if args.command == "install":
        report = install(root, args.pure, args.archives)
    else:
        report = verify(root, args.pure)
    print(json.dumps(report, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, tarfile.TarError, subprocess.SubprocessError) as error:
        sys.exit(f"Rocq toolchain error: {error}")
