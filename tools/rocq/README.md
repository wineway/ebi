# RI2 verification toolchain

Ebi uses [Rocq](../../docs/rocq.md) to verify source obligations. Memory contracts also require Iris. You can build ordinary programs without installing these tools if there are no outstanding proof obligations and you do not request a model.

## Versions and platform

| Component | Pinned version |
|---|---|
| [Rocq](https://rocq-prover.org/releases/9.2.0) and its checker | Debian `coq` 9.2.0+dfsg-4+b2. The tools report 9.2. |
| [Rocq standard library](https://opam.ocaml.org/packages/rocq-stdlib/rocq-stdlib.9.2.0/) | 9.2.0 |
| [Iris and std++](https://discourse.rocq-prover.org/t/iris-4-5-and-std-1-13-release/2971) | 4.5.0 and 1.13.0, respectively. Both are optional for pure proofs. |
| OCaml | 5.5.2, compiled into the native tools |

These instructions target Linux x86-64. The Debian packages require glibc 2.42 or later and GMP 6.3 or later. The setup has been tested on Ubuntu 26.04. You need Python 3.10 or later and `dpkg-deb`. Online downloads also require `curl` 7.71 or later. A full installation uses about 160 MiB and a pure proof installation about 122 MiB. An online installation keeps only one package at a time for extraction. The largest is about 42 MiB.

RI2 uses native tools, plugins, and compatible `.vo` files from the same [Debian snapshot](https://snapshot.debian.org/archive/debian/20261210T000000Z/). This pins the ABI precisely and saves the disk space and time needed to build OCaml and all dependencies from scratch with opam. You need neither opam nor a system-wide installation, and the setup leaves APT settings unchanged. The lockfile has yet to be validated on other platforms.

## Installation and verification

Run these commands from the Ebi repository root. Choose your own build directories if needed. You can install the two configurations separately.

```sh
python3 -B tools/rocq/toolchain.py install build/rocq
python3 -B tools/rocq/toolchain.py verify build/rocq
python3 -B tools/rocq/check.py build/rocq

python3 -B tools/rocq/toolchain.py install build/rocq-pure --pure
python3 -B tools/rocq/toolchain.py verify build/rocq-pure --pure
python3 -B tools/rocq/check.py build/rocq-pure --pure
```

`install` checks each package's SHA-256 digest against the [lockfile](toolchain.lock.json), then extracts only the required regular files from the package stream. It skips links and installation hooks. The two launchers allow only the bundled Rocq and OCaml search paths. The installer verifies the entire file tree and tool versions in a temporary directory before moving the installation into place. If the destination already contains files, the installer verifies the existing installation in place and leaves it unchanged on failure. Use a fresh directory when switching versions or upgrading from pure proofs to the full installation.

`verify` runs offline. Before launching the tools, it checks the file trees for pure proofs, Iris, and std++ separately. Each digest covers relative paths, permissions, and contents, including the launchers, native tools, plugins, and all `.vo` files. Any missing, extra, or modified file in a checked tree fails verification. On success, the command prints JSON containing the directory, versions, and tree digests. `verify --pure` allows a pure proof installation and still verifies the integrity of any additional proof libraries present.

`check.py` makes a separate copy using hard links and replaces individual directory entries in that copy. It checks that the verifier rejects each change and that the original installation remains intact. By default, the script works in the toolchain directory's parent regardless of the system `TMPDIR`. If the parent is read-only, use `--scratch DIR` to select a writable directory on the same file system. You need permission to create hard links to the files. `check.py --pure` excludes Iris and std++ and confirms that this configuration fails the full toolchain check.

## CMake and manual rechecking

```sh
cmake --preset rocq
cmake --build --preset rocq --parallel 4
ctest --preset rocq

cmake --preset iris
cmake --build --preset iris --parallel 4
ctest --preset iris
```

The `rocq` preset uses `build/rocq-pure` by default. The `iris` preset uses `build/rocq`. For a custom installation, add `-DEBI_ROCQ_ROOT=/absolute/path` to the configure command. Both builds require the LLVM development libraries. With the native runtime enabled, the test suite covers object linking, quotas, and cleanup. Run `python3 -B tools/rocq/check.py build/rocq --compiler build/ri-iris/ebi` to check the full installation separately and inspect compiler diagnostics when only the pure proof libraries remain.

`EBI_TEST_IRIS` also enables the pure proof tests. To recheck a source file manually, place it in a separate directory and run `rocq compile -q Example.v` and `rocqchk -silent -o Example` there. Use both executables from the installation's `bin/` directory. This keeps the tactic cache and artifacts local to each test. Toolchain verification establishes only that the tools match the lockfile. Ebi must still check every source obligation, compile complete `.vo` files, recheck all dependencies, and audit additional assumptions. See the [Rocq command reference](https://rocq-prover.org/doc/v9.2/refman/practical-tools/coq-commands.html).

## Source audit and offline rebuilds

The lockfile pins the Debian sid snapshot selected at 00:00 UTC on 2026-12-10, the fingerprints of two archive signing keys, and the hashes of the index and each package. The snapshot reproduces the existing versions. The installer tries Debian Snapshot, its Cloudflare mirror, and the Debian package pool in that order. Each source must supply files matching the same SHA-256 digests.

```sh
python3 -B tools/rocq/audit.py
python3 -B tools/rocq/audit.py --local /path/to/index
python3 -B tools/rocq/toolchain.py install build/rocq-offline --archives /path/to/debs
```

The first two commands demonstrate online and offline audits, respectively. Both require `gpgv`. The `audit.py` script first verifies the Debian archive keyring package supplied by Ubuntu. It then checks both Debian signatures, the package index, and the versions, paths, sizes, and checksums of all 11 packages. It also checks the chain of ABI dependencies linking Iris, std++, the standard library, and the Rocq kernel. The offline index directory must contain the `.deb` specified by `index.keyring` in the lockfile under its original name, along with `InRelease` and `Packages.xz`. For offline installation, put the `.deb` files listed under `packages` in one directory with their original filenames. A pure proof installation can omit `libcoq-iris` and `libcoq-stdpp`.
