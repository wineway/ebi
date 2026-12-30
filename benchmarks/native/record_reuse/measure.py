"""Build matched native record updates and verify the entire workload before timing."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from costs import BATCH, PREVIOUS, COUNTS, WORKLOADS, check, costs


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
FIXTURES = ROOT / "tests/record_reuse"
FLAGS = ("-std=c++20", "-O3", "-march=x86-64", "-fno-lto", "-fno-fast-math",
         "-ffp-contract=off", "-Wall", "-Wextra", "-Werror")
LINK = ("-fno-lto", "-no-pie", "-Wl,-z,now")
SEED = 1346387
FIELDS = ("cpu_start cpu_stop rows input_hash answer_hash hits inserted crossed failures "
          "prepare_ns initialize_ns oracle_ns verify_ns first_ns warmup_ns").split()


def fingerprint(path):
    return {"bytes": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def sources():
    paths = [p for p in HERE.iterdir() if p.suffix in (".cpp", ".py", ".hpp", ".in")]
    paths += [FIXTURES / name for name in ("live.ebi", "table_oracle.hpp", "trace.hpp")]
    paths += [ROOT / "tests" / name for name in ("record_reuse_machine.py", "llvm_host.py",
                                                "llvm_entry_contracts.py", "llvm_cpu_dispatch.py",
                                                "variant_local.py")]
    return {str(path.relative_to(ROOT)): fingerprint(path) for path in sorted(paths)}


def save(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n")


def execute(*args):
    argv = list(map(str, args))
    start = time.perf_counter_ns()
    proc = subprocess.run(argv, capture_output=True, text=True, timeout=120)
    elapsed = time.perf_counter_ns() - start
    check(proc.returncode == 0, (argv, proc.returncode, proc.stdout[-500:], proc.stderr[-1500:]))
    return {"argv": argv, "wall_ns": elapsed}, proc.stdout


def turn_count(mode, workload):
    return 0 if workload == "abi" else 8 if workload == "early" else COUNTS[mode]


def expected_counts(workload, n, rows):
    attempted = rows * (1 if workload == "early" else n)
    failures = rows if workload in ("full", "early") else 0
    inserted = attempted // 2 if workload == "mixed" else 0
    crossed = attempted if workload == "cross" else 0
    return {"attempts": attempted, "successful": attempted - failures,
            "hits": attempted - inserted - failures, "inserted": inserted,
            "failures": failures, "crossed": crossed}


def sample(folder, workload, n, seed, rows, sweeps):
    cmd, raw = execute(folder / "host", workload, n, seed, rows, sweeps)
    fields = list(map(int, raw.split()))
    values = dict(zip(FIELDS, fields[:len(FIELDS)], strict=True))
    times = fields[len(FIELDS):]
    check(values["rows"] == rows and len(times) == sweeps and all(t > 0 for t in times), raw)
    counts = expected_counts(workload, n, rows)
    check(all(v == counts[k] for k, v in values.items() if k in counts), (workload, raw))
    for key in ("first_ns", "warmup_ns"):
        check(values[key] > 0 if sweeps else values[key] == 0, (key, values[key]))
    return {**values, **counts, "command": cmd, "timed_ns": times}


def consistent(samples):
    keys = ("rows", "input_hash", "answer_hash", "attempts", "hits", "inserted", "crossed",
            "failures", "successful")
    check(len({tuple(v[k] for k in keys) for v in samples.values()}) == 1, "mismatched work")


def contract(folder, role):
    abi = json.loads((folder / "reuse.abi.json").read_text())
    report = json.loads((folder / "reuse.opt.json").read_text())
    check(abi["cpu"] == "x86-64" and abi["target"] == "x86_64-unknown-linux-gnu"
          and abi["optimization"] == 3 and not abi["resource_context"] and not abi["runtime_imports"]
          and not abi.get("lto") and not abi.get("profile") and abi["status"]["ok"] == 0
          and abi["status"]["badarg"] == 2 and abi["error_atoms"]["full"] == -1, folder)
    entries = {e["symbol"]: e for e in abi["entries"] if e["visibility"] == "external"}
    check(set(entries) == {BATCH, PREVIOUS}, list(entries))
    for symbol, entry in entries.items():
        parameters = entry["parameters"]
        result = entry["payload"]
        check([p["bytes"] for p in parameters] == [1, 48, 8, 8] and
              parameters[1]["offsets"] == [0, 8, 16, 24, 32, 40], entry)
        expected = (48, parameters[1]["offsets"]) if symbol == BATCH else (96, [0, 48])
        check((result["bytes"], result["offsets"]) == expected, result)
    for suffix, sha in abi["companion_sha256"].items():
        check(fingerprint(folder / ("reuse" + suffix))["sha256"] == sha, suffix)
    selected = {item["symbol"] for item in report.get("record_reuse", [])}
    check(selected == ({BATCH} if role != "baseline" else set()), (folder, selected))
    return entries


def program():
    live = (FIXTURES / "live.ebi").read_text()
    helpers = live[live.index("-record(group,"):live.index("-spec empty()")].rstrip()
    return (HERE / "reuse.ebi.in").read_text().replace("%% TABLE_HELPERS", helpers)


def build(args, directory, tools, *, text=None):
    commands = []

    def run(*cmd):
        meta, stdout = execute(*cmd)
        commands.append(meta)
        return stdout

    source = directory / "reuse.ebi"
    source.write_text(program() if text is None else text)
    cxx = tools["cxx"]
    for name in ("host", "trace"):
        run(cxx, *FLAGS, "-I", FIXTURES, "-c", HERE / f"{name}.cpp", "-o", directory / f"{name}.o")

    roles = ["candidate", "cpp"] + (["baseline"] if args.baseline else [])
    if args.pre_policy:
        roles.append("pre_policy")
    records, abi = {}, None
    for mode in COUNTS:
        for role in roles:
            folder = directory / mode / role
            folder.mkdir(parents=True)
            obj = folder / "reuse.o"
            if role == "cpp":
                extra = ["-DREUSE_NO_INLINE"] if mode == "boundary" else []
                flags = [cxx, *FLAGS, *extra, HERE / "reference.cpp"]
                run(*flags, "-c", "-o", obj)
                compile_ns = commands[-1]["wall_ns"]
                run(*flags, "-S", "-emit-llvm", "-o", folder / "reuse.ll")
                run(*flags, "-S", "-emit-llvm", "-Xclang", "-disable-llvm-passes",
                    "-o", folder / "reuse.before.ll")
            else:
                extra = ["--no-inline"] if mode == "boundary" else []
                flags = [tools[role], "build", source, "-O3", *extra]
                run(*flags, "-o", folder / "plain")
                compile_ns = commands[-1]["wall_ns"]
                run(*flags, "--emit-llvm", "--opt-report", "--allocation-report", "-o", folder)
                check((folder / "plain/reuse.o").read_bytes() == obj.read_bytes(), folder)
                entries = contract(folder, role)
                if abi is None:
                    abi = entries
                check(entries == abi, f"changed public ABI in {folder}")
            for name in ("trace", "host"):
                run(cxx, *LINK, directory / f"{name}.o", obj, "-o", folder / name)
            link_ns = commands[-1]["wall_ns"]
            measurements = costs(run, tools["objdump"], folder, mode, role)
            records[f"{mode}/{role}"] = {"compile_ns": compile_ns, "link_ns": link_ns,
                                         "object_bytes": obj.stat().st_size, **measurements}
    return roles, records, commands


def provenance():
    source = {"baseline": "f25a79be1579bc063dcff2718bad7f4ca9e37592", "command": sys.argv}
    if shutil.which("git"):
        for key, cmd in (("head", ["rev-parse", "HEAD"]),
                         ("changes", ["status", "--porcelain", "--untracked-files=all"])):
            result = subprocess.run(["git", "--no-optional-locks", *cmd], cwd=ROOT,
                                    text=True, capture_output=True, timeout=10)
            if result.returncode == 0:
                source[key] = result.stdout.strip().splitlines()
    return source


def prepare(args, directory):
    tools = {"cxx": args.cxx, "objdump": args.objdump, "candidate": args.ebi}
    if args.baseline:
        tools["baseline"] = args.baseline
    if args.pre_policy:
        tools["pre_policy"] = args.pre_policy
    tools = {name: Path(shutil.which(str(tool))).absolute() for name, tool in tools.items()}
    versions = {name: {"path": str(path), "version": execute(path, "--version")[1].strip(),
                       **fingerprint(path)} for name, path in tools.items()}
    check("clang version 21.1." in versions["cxx"]["version"] and
          "LLVM version 21.1." in versions["objdump"]["version"], "expected LLVM 21.1")
    roles, records, commands = build(args, directory, tools)
    verified = {}
    for mode in COUNTS:
        for case in (*WORKLOADS, "abi", "early"):
            n = turn_count(mode, case)
            cases = {name: sample(directory / mode / name, case, n, SEED, 512, 0)
                     for name in roles}
            consistent(cases)
            verified[f"{mode}/{case}"] = cases
    # Bind the trace and timed hosts to the same paired workloads, including the
    # order and shape of the extra mixed-insert and early-failure controls.
    controls = ("workload", "count", "attempts", "status", "hits", "insertions", "cross_group_hits",
                "published_bytes", "row", "seed")
    for mode in COUNTS:
        paths = [records[f"{mode}/{role}"]["paths"] for role in roles]
        for cases in zip(*paths, strict=True):
            check(len({tuple(path[key] for key in controls) for path in cases}) == 1, "trace mismatch")
    files = {str(p.relative_to(directory)): fingerprint(p) for p in sorted(directory.rglob("*"))
             if p.is_file()}
    save(directory / "verified.json", {"sources": sources(), "tools": versions, "builds": records,
                                      "commands": commands, "correctness": verified,
                                      "artifacts": files, "roles": roles, "source": provenance()})
    print(f"Verified {len(records)} linked builds and {len(verified)} paired controls")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ebi", required=True)
    parser.add_argument("--baseline", help="previous no-gc compiler, built from f25a79b")
    parser.add_argument("--pre-policy", help="verified Ebi compiler before helper placement changes")
    parser.add_argument("--cxx", default="clang++-21")
    parser.add_argument("--objdump", default="llvm-objdump-21")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--smoke", action="store_true", help="check the candidate and C++ only")
    args = parser.parse_args()
    if args.smoke and (args.baseline or args.pre_policy):
        parser.error("--smoke uses only the candidate and C++")
    if not args.smoke and (not args.baseline or not args.output):
        parser.error("the complete comparison requires --baseline and --output")
    os.environ["DEBUGINFOD_URLS"] = ""
    if args.output:
        args.output = args.output.absolute()
        args.output.mkdir(parents=True)
        prepare(args, args.output)
    else:
        with TemporaryDirectory(prefix="ebi-reuse-") as directory:
            prepare(args, Path(directory))


if __name__ == "__main__":
    main()
