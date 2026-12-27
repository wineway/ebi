"""Check the lock against the signed historical Debian package index."""

import argparse
import lzma
from pathlib import Path
import subprocess
import sys
import tempfile

from toolchain import LOCK, download, sha256


def check(condition, detail):
    if not condition:
        raise ValueError(detail)


def read_packages(path, expected):
    selected = {}
    with lzma.open(path, "rt", encoding="utf-8") as f:
        entry = {}
        for line in f:
            if line.strip():
                key, _, value = line.rstrip("\n").partition(": ")
                entry[key] = value
                continue
            name = entry.get("Package")
            if name in expected:
                check(name not in selected, f"duplicate package {name}")
                selected[name] = entry
            entry = {}
    check(selected.keys() == expected.keys(), f"missing {expected.keys() - selected.keys()}")
    return selected


def audit(work, local):
    index = LOCK["index"]
    bases = [url + "dists/" + index["suite"] + "/" for url in LOCK["mirrors"][:2]]

    def get(urls, digest, limit):
        name = Path(urls[0]).name
        if local:
            path = local / name
            check(sha256(path) == digest, f"wrong SHA-256 for {path}")
            return path
        path = work / name
        download(urls, path, digest, limit)
        return path

    ring = get([index["keyring"]], index["keyring_sha256"], 1 << 20)
    subprocess.run(["dpkg-deb", "--extract", ring, work / "keys"], check=True)
    keys = work / "keys/usr/share/keyrings/debian-archive-keyring.gpg"
    release = get([url + "InRelease" for url in bases], index["inrelease"], 1 << 20)
    report = subprocess.check_output(
        ["gpgv", "--keyring", keys, "--status-fd", "1", release], text=True
    )
    signers = {r.split()[-1] for r in report.splitlines() if r.startswith("[GNUPG:] VALIDSIG ")}
    check(signers == set(index["signers"]), "unexpected Debian archive signing keys")
    path = f"main/binary-{index['architecture']}/Packages.xz"
    signed = [r.split() for r in release.read_text().splitlines()
              if r.endswith(" " + path) and r.split()[0] == index["packages_xz"]]
    check(len(signed) == 1, "package index digest is missing from InRelease")
    archive = get([url + path for url in bases], index["packages_xz"], int(signed[0][1]))
    expected = {row["name"]: row for row in LOCK["packages"]}
    packages = read_packages(archive, expected)
    for name, row in expected.items():
        fields = packages[name]
        check(fields["Architecture"] == index["architecture"], f"wrong architecture for {name}")
        for label, key in (("Version", "version"), ("Filename", "path"),
                           ("Size", "size"), ("SHA256", "sha256")):
            check(fields[label] == str(row[key]), f"wrong {label} for {name}")
    chain = ["libcoq-iris", "libcoq-stdpp", "libcoq-stdlib", "libcoq-core"]
    for upper, lower in zip(chain, chain[1:]):
        dependency = packages[upper]["Depends"]
        check(dependency == packages[lower]["Provides"], f"incompatible {upper} and {lower}")
    print(f"Verified {len(expected)} pinned packages, {len(signers)} signers and library ABI chain")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--local", type=Path,
                        help="read the keyring .deb, InRelease and Packages.xz here offline")
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory(prefix="ebi-rocq-audit-") as directory:
            audit(Path(directory), args.local)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f"Rocq archive audit failed: {error}")
