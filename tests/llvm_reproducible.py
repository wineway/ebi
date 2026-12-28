"""Compare native artifacts and replay the same publications across Ebi builds."""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import time


PROFILES = ("native", "gcc", "no-gc", "llvm", "asan")
NEEDS_RUNTIME = {"recursive_waits": "E_TARGET_CAPABILITY:",
                 "receive_failure": "E_LLVM_UNSUPPORTED:"}
PGO_SOURCES = (Path("tests/llvm_pgo/orders.ebi"), Path("tests/llvm_pgo/tariff.ebi"))


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def stamp(path):
    """Include directories so a transient replacement also changes the snapshot."""
    result = {}
    for item in (path, *sorted(path.rglob("*"))):
        info = item.lstat()
        data = os.readlink(item) if item.is_symlink() else digest(item) if item.is_file() else None
        result[item] = (info.st_ino, info.st_mtime_ns, info.st_mode, data)
    return result


def unchanged(path, before):
    after = stamp(path)
    changed = [str(p) for p in sorted(before.keys() | after.keys())
               if before.get(p) != after.get(p)]
    if changed:
        raise RuntimeError(f"read-only input or publication changed: {', '.join(changed)}")


def inventory(target, sources, options):
    suffixes = [".o", ".before.ll", ".ll", ".abi.json", ".opt.json"]
    if "--allocation-report" in options:
        suffixes.append(".allocation.json")
    if "--lto" in options:
        suffixes.append(".lto.bc")
    expected = {p.stem + suffix for p in sources for suffix in suffixes}
    if "--lto" in options:
        mode = options[options.index("--lto") + 1]
        expected.update(p.stem + ".lto.obj" for p in (sources if mode == "thin" else sources[:1]))
    found = {str(p.relative_to(target)) for p in target.rglob("*")}
    if found != expected:
        raise RuntimeError(f"incomplete batch {target}, missing {sorted(expected - found)}, "
                           f"unexpected {sorted(found - expected)}")
    for name in expected:
        file = target / name
        if file.is_symlink() or not file.is_file() or not file.stat().st_size:
            raise RuntimeError(f"expected a nonempty regular file at {file}")
    return {name: digest(target / name) for name in sorted(expected)}


def compare(reference, target, names):
    # Compare the original bytes directly. Digests in the JSON are for later use.
    mismatches = []
    for name in names:
        left, right = (reference / name).read_bytes(), (target / name).read_bytes()
        if left != right:
            offset = next((i for i, (a, b) in enumerate(zip(left, right)) if a != b),
                          min(len(left), len(right)))
            mismatches.append(f"{name} at byte {offset} ({len(left)} vs {len(right)} bytes)")
    if mismatches:
        raise RuntimeError(f"artifact mismatch between {reference} and {target}\n" +
                           "\n".join(mismatches))


class Comparison:
    def __init__(self, work, runtime, binaries, log):
        self.work = work
        self.runtime = runtime
        self.binaries = binaries
        self.log = log
        self.results = {}

    def run(self, *args, errors=(), **env):
        argv = list(map(str, args))
        command = shlex.join([f"{k}={v}" for k, v in env.items()] + argv)
        print(f"$ {command}", file=self.log, flush=True)
        start = time.perf_counter_ns()
        proc = subprocess.run(argv, capture_output=True, text=True, timeout=900,
                              env={**os.environ, **env})
        elapsed = time.perf_counter_ns() - start
        print(f"exit={proc.returncode} wall_ns={elapsed}", file=self.log)
        print(proc.stdout, proc.stderr, sep="", file=self.log, flush=True)
        missing = [s for s in errors if s not in proc.stderr]
        if (proc.returncode != int(bool(errors)) or missing or
                re.search(r"Sanitizer|runtime error:|LLVM ERROR|internal error", proc.stderr)):
            detail = f" missing diagnostics {missing}" if missing else ""
            raise RuntimeError(f"{command}\nexit={proc.returncode}{detail}\n"
                               f"{proc.stdout[-600:]}{proc.stderr[-2000:]}")
        return proc.stdout

    def replay(self, exe, sources, options, target, errors=()):
        before = stamp(target)
        try:
            text = self.run(exe, "build", *sources, *options, "-o", target, "--verify-only",
                            errors=errors)
        finally:
            unchanged(target, before)
        kind = "LTO" if "--lto" in options else "profile"
        prefix = f"verified {kind} batch {sources[0].stem} (read-only"
        if not errors and not text.startswith(prefix):
            raise RuntimeError(f"{exe} did not confirm read-only verification of {target}: {text}")

    def batch(self, label, sources, flags=(), replay=False):
        options = ["-O3", "--emit-llvm", "--opt-report", *map(str, flags)]
        first = self.work / label / "native"
        original = {p: stamp(p) for p in sources}
        entry = self.results[label] = {
            "inputs": {str(p): digest(p) for p in sources}, "options": options,
            "outputs": {}, "readonly": [], "rejected": [],
        }
        for profile, exe in self.binaries.items():
            target = self.work / label / profile
            if profile == "llvm" and label in NEEDS_RUNTIME:
                self.run(exe, "build", *sources, *options, "-o", target,
                         errors=(NEEDS_RUNTIME[label], "EBI_ENABLE_RUNTIME=ON"))
                if target.exists() and any(target.iterdir()):
                    raise RuntimeError(f"runtime rejection left a partial batch in {target}")
                entry["rejected"].append(profile)
            else:
                self.run(exe, "build", *sources, *options, "-o", target)
                entry["outputs"][profile] = inventory(target, sources, options)
                if target != first:
                    compare(first, target, entry["outputs"]["native"])
                if replay:
                    self.replay(exe, sources, options, first)
                    entry["readonly"].append(profile)
            for path, snapshot in original.items():
                unchanged(path, snapshot)

        if label == "thin-dispatch":
            # A second compiler must also reject mismatched options and a
            # missing member. Damage only a disposable copy of the group.
            second = next(exe for p, exe in self.binaries.items() if p != "native")
            error = ("E_LINK_ARTIFACT",)
            self.replay(second, sources, [*options, "--no-inline"], first, error)
            with TemporaryDirectory(dir=self.work) as folder:
                partial = Path(folder) / "incomplete"
                shutil.copytree(first, partial, ignore=shutil.ignore_patterns("peer.lto.bc"))
                self.replay(second, sources, options, partial, error)
        print(label, len(entry["outputs"]), "compilers", len(entry["outputs"]["native"]),
              "files each,", len(entry["readonly"]), "read-only checks", flush=True)
        return first

    def pgo(self, mode, dispatch_sources=None):
        name = mode or "ordinary"
        flags = ["--lto", mode] if mode else []
        host = self.work / "host.o"
        sources = dispatch_sources or PGO_SOURCES
        if dispatch_sources:
            name += "-dispatch"
            flags.extend(["--cpu", "dispatch"])
            host = self.work / "dispatch.o"
        trained = self.batch("generate-" + name, sources, [*flags, "--profile-generate"], True)
        raw = self.work / (name + ".profraw")
        indexed = self.work / (name + ".profdata")

        def execute(batch, training):
            products = sorted(batch.glob("*.lto.obj" if mode else "*.o"))
            exe = self.work / (name + ("-training" if training else "-evaluation"))
            link = ["-Wl,-u,__llvm_profile_runtime", self.runtime] if training else []
            self.run("clang++-21", "-fno-lto", host, *products, *link, "-o", exe)
            profile = raw if training else self.work / (name + "-unexpected.profraw")
            if dispatch_sources:
                abi = json.loads((batch / "bounded.abi.json").read_text())
                text = self.run(exe, 2, abi["atoms"]["overflow"], LLVM_PROFILE_FILE=str(profile))
                # The native driver independently checks CPUID and the OS register mask.
                valid = re.fullmatch(r"host=([012]) wide=\1 bounded=\1", text.strip())
            else:
                action = "train" if training else "evaluate"
                text = self.run(exe, action, LLVM_PROFILE_FILE=str(profile))
                valid = text.strip().isdigit() and int(text) > 0
            if not valid or profile.exists() != training:
                raise RuntimeError(f"unexpected host output or profile for {exe}: {text!r}")

        execute(trained, True)
        self.run("llvm-profdata-21", "merge", raw, "-o", indexed)
        before = stamp(indexed)
        evaluated = self.batch("use-" + name, sources, [*flags, "--profile-use", indexed], True)
        unchanged(indexed, before)
        self.results["use-" + name]["profile_sha256"] = digest(indexed)
        execute(evaluated, False)

    def check(self):
        tools = {p: {"path": str(exe), "sha256": digest(exe),
                     "version": self.run(exe, "--version").strip()}
                 for p, exe in self.binaries.items()}
        source = Path("docs/index-specialization.md").read_text()
        example = re.search(r"```erlang\n(.*?)```", source, re.S)
        if not example or "-total([dot/2]).\n" not in example[1]:
            raise RuntimeError("expected the weights example in docs/index-specialization.md")
        # Exercise ordinary coverage proofs on the same indexed clauses.
        weights = self.work / "weights.ebi"
        weights.write_text(example[1].replace("-total([dot/2]).\n", ""))
        self.batch("specialization", [weights], ["--no-inline"])
        self.batch("entry", [Path("tests/llvm_entry_helpers/routes.ebi")],
                   ["--no-inline", "--no-gc-budget", "4096", "--allocation-report"])
        self.batch("entry-peer", [Path("tests/llvm_entry_helpers", m + ".ebi")
                                  for m in ("supplier", "invoice")],
                   ["--no-inline", "--no-gc-budget", "4096", "--allocation-report"])
        dynamic = Path("tests/placement/sequences_dynamic.ebi")
        self.batch("fused", [dynamic])
        self.batch("staged", [dynamic], ["--no-sequence-fusion"])
        for name in NEEDS_RUNTIME:
            self.batch(name, [Path("tests/llvm_recursive_waits", name + ".ebi")], ["--no-inline"])
        self.batch("dispatch", [Path("benchmarks/ebi/bench_sum.ebi")], ["--cpu", "dispatch"])
        group = [Path("tests/llvm_lto_dispatch", m + ".ebi")
                 for m in ("wide", "peer", "bounded", "proxy")]
        for mode in ("thin", "full"):
            self.batch(mode + "-dispatch", group, ["--cpu", "dispatch", "--lto", mode], True)
        self.run("clang++-21", "-O3", "-std=c++20", "-fno-lto", "-c", "tests/llvm_pgo/host.cpp",
                 "-o", self.work / "host.o")
        self.run("clang++-21", "-O2", "-std=c++20", "-march=x86-64", "-fno-lto", "-fno-fast-math",
                 "-ffp-contract=off", "-c", "tests/llvm_lto_dispatch/driver.cpp",
                 "-o", self.work / "dispatch.o")
        for mode in (None, "thin", "full"):
            self.pgo(mode)
            self.pgo(mode, group)
        count = sum(len(r["outputs"]["native"]) for r in self.results.values())
        readonly = sum(len(r["readonly"]) for r in self.results.values())
        report = {"compilers": tools, "batches": self.results, "runtime": digest(self.runtime),
                  "files_per_compiler": count, "readonly": readonly}
        (self.work / "cross-builds.json").write_text(json.dumps(report, indent=2) + "\n")
        print("PASS", len(self.results), "batches,", count, "reference files,",
              readonly, "read-only checks")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--out", type=Path, required=True)
    cli.add_argument("--runtime", type=Path, required=True, help="LLVM 21 profile runtime archive")
    for profile in PROFILES:
        cli.add_argument("--" + profile, type=Path, required=profile == "native")
    args = cli.parse_args()
    binaries = {}
    for name in PROFILES:
        path = getattr(args, name.replace("-", "_"))
        if path:
            binaries[name] = path.resolve(strict=True)
    if len(binaries) < 2:
        cli.error("supply --native and at least one other compiler build")
    runtime = args.runtime.resolve(strict=True)
    if not runtime.is_file():
        cli.error("--runtime must name the LLVM profile runtime archive")
    for tool in ("clang++-21", "llvm-profdata-21"):
        if not shutil.which(tool):
            cli.error(f"cannot find {tool} on PATH")
    work = args.out.resolve()
    work.mkdir(parents=True, exist_ok=True)
    if any(work.iterdir()):
        cli.error("--out must name a new or empty directory")
    if not Path("tests/llvm_pgo/host.cpp").is_file():
        cli.error("run this check from the Ebi repository root")
    with (work / "commands.log").open("w") as log:
        Comparison(work, runtime, binaries, log).check()


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        sys.exit(f"cross-build check failed: {error}")
