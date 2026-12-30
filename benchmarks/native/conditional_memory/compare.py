"""Build and verify the developer opt-in, ordinary code and matched C++."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "record_reuse"))
import pairs
import measure
from costs import BATCH, PREVIOUS, check, inspect_host, linked
from variant_local import function_ir


SAMPLE = "ebi_7_samples_sample_2"
LATE = "ebi_4_late_read_2"
PRESS = "ebi_5_press_run_4"
EXPORTS = {"samples": {SAMPLE}, "late": {LATE}, "press": {PRESS, "ebi_5_press_batch_4"}}
FILES = {s: measure.ROOT / f"tests/conditional_memory/{s}.ebi" for s in EXPORTS}
FIELDS = ("cpu_start rows input_hash answer_hash permutation_hash runs first_ns warmup_ns "
          "cpu_stop").split()
CELLS = [f"{kind}/{order}" for kind in ("overwrite", "single", "sample", "late", "press", "call")
         for order in ("original", "grouped", "placebo", "alternating")
         if order != "alternating" or kind not in ("overwrite", "single")]
CELLS.extend(["guard/original", "early/original"])


def sources():
    paths = [*FILES.values(), *sorted(p for p in HERE.iterdir()
                                     if p.suffix in (".cpp", ".py", ".hpp"))]
    return {str(p.relative_to(measure.ROOT)): measure.fingerprint(p) for p in paths}


def ordered(directory, cell, seed, sweeps, roles, cpu=None, perf=False):
    kind, order = cell.split("/")
    mode = "boundary" if kind in ("single", "call") else "batch"
    group = {}
    for role in roles:
        host = directory / mode / role / ("count-host" if perf else "order-host")
        argv = [str(host), kind, order, str(seed), str(sweeps)]
        if perf:
            # Keep perf_event_open unprivileged, even inside a root-owned workspace.
            if os.geteuid() == 0:
                argv = ["setpriv", "--reuid=nobody", "--regid=nogroup", "--clear-groups",
                        "--bounding-set=-all", "--inh-caps=-all", "--ambient-caps=-all",
                        "--no-new-privs", *argv]
            proc = subprocess.run(argv, capture_output=True, text=True, timeout=120)
            check(proc.returncode == 0, (argv, proc.stderr))
            command, raw = {"argv": argv}, proc.stdout
        else:
            command, raw = measure.execute(*argv)
        values = list(map(int, raw.split()))
        fields = dict(zip(FIELDS, values[:len(FIELDS)], strict=True))
        times = values[len(FIELDS):]
        if cpu is not None:
            check(fields["cpu_start"] == fields["cpu_stop"] == cpu, fields)
        check(fields["rows"] == pairs.ROWS and len(times) == sweeps and all(t > 0 for t in times), raw)
        check(all((fields[k] > 0) == bool(sweeps) for k in ("first_ns", "warmup_ns")), fields)
        runs = fields["runs"]
        if order == "grouped":
            check(1 < runs <= (256 if kind == "overwrite" else 2), fields)
        elif order == "alternating":
            check(runs == pairs.ROWS, fields)
        else:
            check(256 < runs <= pairs.ROWS, fields)
        item = group[role] = {**fields, "timed_ns": times, "command": command}
        if perf:
            records = []
            for line in proc.stderr.splitlines():
                tag, first, last, enabled, running, cycles, insns, branches, misses = line.split()
                check(tag == "PERF" and int(first) == int(last) == cpu and
                      0 < int(running) == int(enabled), line)
                records.append([int(x) for x in (enabled, running, cycles, insns, branches, misses)])
            check(len(records) == sweeps, proc.stderr)
            item["perf"] = records
    keys = ("input_hash", "answer_hash", "permutation_hash", "runs")
    check(len({tuple(item[k] for k in keys) for item in group.values()}) == 1, (cell, seed))
    return group


def normalized(text):
    text = re.sub(r", !ebi\.unpredictable !\d+", "", text)
    return re.sub(r"^!\d+ = distinct !\{\}$", "", text, flags=re.M).strip()


def table_build(directory, tools):
    # Keep all of the storage, ABI, host and machine checks from RS05. The
    # explicit marker is the only source difference from the older compiler.
    active = SimpleNamespace(baseline=None, pre_policy=None)
    original = measure.program()
    actual = "replace_group(T, Which =:= 1, Next)"
    check(original.count(actual) == 1, actual)
    marked = original.replace(actual, "replace_group(T, ebi:unpredictable(Which =:= 1), Next)")
    roles, builds, commands = measure.build(active, directory, tools, text=marked)
    for role in ("baseline", "alternative"):
        if role not in tools:
            continue
        prior = directory / ("mirror-" + role)
        prior.mkdir()
        text = original if role == "baseline" else marked
        _, old, previous = measure.build(active, prior, {**tools, "candidate": tools[role]}, text=text)
        commands.extend(previous)
        roles.append(role)
        for name in ("host.o", "trace.o"):
            check((prior / name).read_bytes() == (directory / name).read_bytes(), name)
        for mode in measure.COUNTS:
            for name in ("reuse.o", "host", "trace"):
                rel = Path(mode) / "cpp" / name
                check((prior / rel).read_bytes() == (directory / rel).read_bytes(), rel)
            other = directory / mode / role
            shutil.copytree(prior / mode / "candidate", other)
            builds[f"{mode}/{role}"] = old[f"{mode}/candidate"]
            current = directory / mode / "candidate"
            entries = measure.contract(other, "candidate")
            for entry in entries.values():
                path, line, column = entry["source"].rsplit(":", 2)
                check(Path(path) == prior / "reuse.ebi", path)
                entry["source"] = f"{directory / 'reuse.ebi'}:{line}:{column}"
            check(entries == measure.contract(current, "candidate"), mode)
            before, after = [(p / "reuse.before.ll").read_text() for p in (other, current)]
            check(before.strip() == normalized(after)
                  if role == "baseline" else before == after, (role, mode))
    keys = ("workload", "count", "attempts", "status", "hits", "insertions", "cross_group_hits",
            "published_bytes", "row", "seed")
    for mode in measure.COUNTS:
        paths = [builds[f"{mode}/{role}"]["paths"] for role in roles]
        for row in zip(*paths, strict=True):
            check(len({tuple(path[k] for k in keys) for path in row}) == 1, row)
    return roles, builds, commands


def entry_signature(dest):
    abi = json.loads(dest.with_suffix(".abi.json").read_text())
    return [{k: v for k, v in entry.items() if k != "source"}
            for entry in abi["entries"] if entry["visibility"] == "external"]


def raw_source(folder, stem, marked):
    if stem == "reuse":
        return folder / "reuse.ebi"
    path = folder / (stem + ".ebi")
    data = FILES[stem].read_text()
    path.write_text(data if marked else data.replace("ebi:unpredictable(Left)", "Left"))
    return path


def build_hosts(directory, tools, roles, commands):
    def run(*cmd):
        command, out = measure.execute(*cmd)
        commands.append(command)
        return out

    cxx, tool = tools["cxx"], tools["objdump"]
    shared, caller, counted = (directory / name for name in ("shared.o", "order.o", "count.o"))
    # Rename only the unused main symbol in the previous benchmark driver.
    run(tools["objcopy"], "--redefine-sym=main=original_main", directory / "host.o", shared)
    flags = [cxx, *measure.FLAGS, "-I", measure.HERE, "-I", measure.FIXTURES, "-c", HERE / "order.cpp"]
    run(*flags, "-o", caller)
    run(*flags, "-DEBI_COUNT_EVENTS", "-o", counted)
    sizes = {}
    for mode in measure.COUNTS:
        direct = mode == "boundary"
        options = ["--no-inline"] if direct else []
        for role in roles:
            folder = directory / mode / role
            main = directory / mode / "candidate"
            source_dir = directory / "mirror-baseline" if role == "baseline" else directory
            table = folder / "reuse.o"
            objects, exports = [table], {}
            if role == "cpp":
                exports[table] = {BATCH, PREVIOUS}
            for stem in FILES:
                dest = folder / (stem + ".o")
                objects.append(dest)
                if role == "cpp":
                    extra = ["-DREUSE_NO_INLINE"] if direct else []
                    filename = "sample.cpp" if stem == "samples" else stem + ".cpp"
                    run(cxx, *measure.FLAGS, *extra, "-c", HERE / filename, "-o", dest)
                    exports[dest] = EXPORTS[stem]
                else:
                    source = raw_source(source_dir, stem, role != "baseline")
                    args = [tools[role], "build", source, "-O3", *options]
                    run(*args, "--emit-llvm", "--opt-report", "-o", folder)
                    run(*args, "-o", folder / "plain")
                    check(dest.read_bytes() == (folder / "plain" / dest.name).read_bytes(), dest)
                    check(entry_signature(dest) == entry_signature(main / dest.name), dest)
                    before = dest.with_suffix(".before.ll").read_text()
                    counterpart = (main / (stem + ".before.ll")).read_text()
                    check((before.strip() == normalized(counterpart)) if role == "baseline"
                          else before == counterpart, dest)
                    ir = dest.with_suffix(".ll").read_text()
                    if stem == "samples":
                        body = function_ir(ir, SAMPLE)
                        check(body.count("load i32,") == (2 if role == "baseline" else 1), body)
                    if stem == "late" and not direct:
                        body = function_ir(ir, LATE)
                        check(body.count("load i32,") == (1 if role == "candidate" else 2), body)
                    if stem == "press" and direct:
                        [writer] = re.findall(r"^define .*?@(ebi_5_press_commit_3\.local\.\d+)\(", ir, re.M)
                        body = function_ir(ir, writer)
                        check(body.count("store ") == (6 if role == "baseline" else 3), body)
                check("*UND*" not in run(tool, "-t", dest), dest)
            if role == "baseline":
                # Unmarked inputs must retain the older compiler's exact code.
                for obj in objects:
                    source = raw_source(source_dir, obj.stem, False)
                    for version in ("candidate", "alternative"):
                        if version in tools:
                            path = folder / ("unmarked-" + version)
                            run(tools[version], "build", source, "-O3", *options, "--emit-llvm",
                                "-o", path)
                            for suffix in (".o", ".before.ll", ".ll"):
                                target = obj.with_suffix(suffix)
                                check(target.read_bytes() == (path / target.name).read_bytes(), target)
            for code in objects:
                sections = run(tool, "-h", code)
                size = int(re.search(r"\s+\.text\s+([\da-f]+)\s", sections)[1], 16)
                sizes[f"{mode}/{role}/{code.name}"] = size
                (folder / (code.name + ".asm")).write_text(run(tool, "-d", "--no-show-raw-insn", code))
            for runner, name in ((caller, "order"), (counted, "count")):
                host = folder / (name + "-host")
                run(cxx, *measure.LINK, shared, *objects, runner, "-o", host)
                linked(tool, host, objects, exports=exports)
                names = ["run_batch", "run_previous", "run_sample", "run_late", "run_press",
                         SAMPLE, LATE, PRESS]
                assembly = run(tool, "-d", "--no-show-raw-insn",
                               "--disassemble-symbols=" + ",".join(names), host)
                (folder / (name + ".asm")).write_text(assembly)
                inspect_host(assembly)
                for alt, kernel in (("run_sample", SAMPLE), ("run_late", LATE), ("run_press", PRESS)):
                    inspect_host(assembly.replace("run_batch", "unused").replace(alt, "run_batch")
                                 .replace(kernel, BATCH))
    return sizes


def prepare(args, directory):
    objdump = Path(shutil.which(args.objdump)).absolute()
    sibling = objdump.with_name(objdump.name.replace("objdump", "objcopy"))
    tools = {"objdump": objdump, "objcopy": sibling if sibling.exists() else "objcopy",
             "cxx": args.cxx, "candidate": args.ebi}
    if args.baseline:
        tools["baseline"] = args.baseline
    if args.alternative:
        tools["alternative"] = args.alternative
    tools = {k: Path(shutil.which(str(p))).absolute() for k, p in tools.items()}
    versions = {k: {"path": str(p), "version": measure.execute(p, "--version")[1].strip(),
                    **measure.fingerprint(p)} for k, p in tools.items()}
    check("clang version 21.1." in versions["cxx"]["version"] and
          "LLVM version 21.1." in versions["objdump"]["version"], "expected LLVM 21.1")

    roles, builds, commands = table_build(directory, tools)
    sizes = build_hosts(directory, tools, roles, commands)
    verified = {}
    for cell in pairs.CELLS:
        mode, case = cell.split("/")
        n = measure.turn_count(mode, case)
        cases = {role: measure.sample(directory / mode / role, case, n, measure.SEED, pairs.ROWS, 0)
                 for role in roles}
        measure.consistent(cases)
        verified[cell] = cases
    controls = {cell: ordered(directory, cell, measure.SEED, 0, roles) for cell in CELLS}
    for cell, group in controls.items():
        if cell.startswith("overwrite/"):
            primary = verified["batch/overwrite"]["candidate"]
            check(all(primary[k] == group["candidate"][k] for k in ("input_hash", "answer_hash")), cell)
    source = measure.provenance()
    source["baseline"] = "be2f98b4863a245b4d28b1c1f821a16a0657e727"
    files = {str(p.relative_to(directory)): measure.fingerprint(p)
             for p in sorted(directory.rglob("*")) if p.is_file()}
    measure.save(directory / "verified.json",
                 {"sources": measure.sources(), "supplement": sources(), "tools": versions,
                  "roles": roles, "builds": builds, "commands": commands, "correctness": verified,
                  "controls": controls, "artifacts": files, "source": source, "command": sys.argv,
                  "text_bytes": sizes})
    print(f"Verified {len(builds)} linked builds, {len(verified)} workloads, {len(controls)} controls")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ebi", required=True)
    parser.add_argument("--baseline", help="no-gc compiler built from be2f98b")
    parser.add_argument("--alternative", help="isolated early-normalization compiler")
    parser.add_argument("--cxx", default="clang++-21")
    parser.add_argument("--objdump", default="llvm-objdump-21")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--smoke", action="store_true")
    args = parser.parse_args()
    if (args.smoke == bool(args.baseline) or (not args.smoke and not args.output) or
            (args.smoke and args.alternative)):
        parser.error("supply --smoke or both --baseline and --output")
    os.environ["DEBUGINFOD_URLS"] = ""
    if args.output:
        args.output.mkdir(parents=True)
        prepare(args, args.output.absolute())
    else:
        with TemporaryDirectory() as tmp:
            prepare(args, Path(tmp))


if __name__ == "__main__":
    main()
