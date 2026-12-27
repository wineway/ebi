"""M07. Compare the frozen source obligations with executable LLVM artifacts."""

from argparse import ArgumentParser
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
from tempfile import TemporaryDirectory
from time import monotonic

from check import check_result, expected_evidence, inspect_model, load_cases, require, sha


LEVELS = ("O0", "O1", "O2", "O3")
HOST = """#include <cstdint>
#include <cstdio>
using Word = unsigned __int128;
extern "C" uint32_t ENTRY(Word*);
int main() {
    Word slots[] = {97, ~Word(0), 113};
    if (ENTRY(&slots[1]) || slots[0] != 97 || slots[1] != 42 || slots[2] != 113)
        return 1;
    std::printf("%u\\n", static_cast<unsigned>(slots[1]));
}
"""


def snapshot(directory):
    """Record the entire batch, rejecting unexpected subdirectories and links."""
    require(directory.is_dir() and not directory.is_symlink(), f"missing batch {directory}")
    files = {}
    for path in sorted(directory.iterdir()):
        require(path.is_file() and not path.is_symlink(), f"unexpected batch entry {path}")
        files[path.name] = sha(path.read_bytes())
    return files


class Trial:
    def __init__(self, work, case, row, args):
        self.work = work
        self.case = case
        self.args = args
        self.file = row["module"] + ".ebi"
        self.commands = []

    def run(self, label, *args, expect=0):
        command = list(map(str, args))
        step = dict(command=command, stdout=label + ".stdout", stderr=label + ".stderr")
        self.commands.append(step)
        start = monotonic()
        with (self.work / step["stdout"]).open("wb") as out, \
                (self.work / step["stderr"]).open("wb") as err:
            result = subprocess.run(command, cwd=self.work, stdout=out, stderr=err, timeout=600)
        step.update(exit=result.returncode, seconds=round(monotonic() - start, 3))
        result.stdout = (self.work / step["stdout"]).read_text(encoding="utf-8")
        result.stderr = (self.work / step["stderr"]).read_text(encoding="utf-8")
        require(result.returncode == expect and not re.search(
            r"internal (?:compiler )?error|Sanitizer|runtime error:|terminate called",
            result.stdout + result.stderr, re.I),
            f"{label} exited {result.returncode}\n{result.stdout[-400:]}\n{result.stderr[-800:]}")
        return result

    def build(self, mode, output, label="build", expect=0):
        return self.run(label, self.args.compiler, "build", self.file, "-" + mode,
                        "--dump-core", "--dump-runtime", "--emit-llvm",
                        "--emit-rocq", output, "-o", "release", expect=expect)


def evidence(case, row, core, path):
    # Build and verify --model print the Core evidence without the plain
    # verify command's final provider banner. Check the actual claims directly.
    code = path.read_bytes()
    model = code.decode()
    inspect_model(case, row, model)
    original = [f"  goal #{i} {g}" for i, g in enumerate(row["goals"], 1)]
    require(re.findall(r"^  goal .*", core, re.M) == original, "changed source obligations")
    require(re.findall(r"^normalization-cache (\w+) ", core, re.M) == ["on"], "cache mode")
    sources, claims = expected_evidence(row)
    expected = []
    for name, loc in sorted(sources.items()):
        line, = [i for i, text in enumerate(model.splitlines(), 1)
                 if re.match(rf"^Definition {name}\b", text)]
        expected.append(f"  rocq kernel {name} line={line} source={loc} axioms=[]")
    expected.extend("  rocq verified " + claim for claim in claims)
    observed = re.findall(r"^  (?:rocq |kernel |verified (?:goal|total|memory) ).*", core, re.M)
    require(observed == expected, (observed, expected))
    return dict(model_sha256=sha(code), evidence=observed)


def erasure(row, core, runtime):
    module = row["module"]
    label, = re.findall(r"^-proof\(\[(\w+/\d+)]\)", row["source"], re.M)
    proof = module + ":" + label
    require(re.findall(r"^proof (\S+) .* \[erased]$", core, re.M) == [proof] and
            re.findall(r"^  .* -> (\S+) :: .* \[erased]$", core, re.M) == [proof],
            f"missing original proof or call {proof}")
    values = re.findall(r"^  (\S+\.ebi:\d+:\d+) 42 value=(\d+) :: 42$", core, re.M)
    require(len(values) == 1, f"expected one typed result, got {values}")
    loc, value = values[0]
    main = f"{module}:main/0"
    line = next(i for i, text in enumerate(row["source"].splitlines(), 1)
                if text.startswith("main() ->"))
    source = f"{module}.ebi:{line}:1"
    require(runtime.startswith(f"{module} wordBits=64\n") and
            re.findall(r"^  function (.*)", runtime, re.M) ==
            [f"{main} () -> non_neg_integer() {source}"], runtime)
    require(label.split("/")[0] not in runtime and runtime.count("body[") == 1 and
            not re.search(r"\b(?:proof|call|apply|erased)\b", runtime) and
            re.search(rf"^      body\[0] int 42 :: 42 value={value} .* {re.escape(loc)}$",
                      runtime, re.M) and f" return v{value} " in runtime, runtime)
    return proof, source


def execute(t, row, level):
    result = t.build(level, "release/Model.v")
    core, runtime = result.stdout.split("runtime-core entry=")
    module = row["module"]
    batch = t.work / "release"
    record = evidence(t.case, row, core, batch / "Model.v")
    proof, source = erasure(row, core, runtime)
    files = snapshot(batch)
    require(set(files) == {"Model.v", *(module + ext for ext in
                          (".o", ".abi.json", ".ll", ".before.ll"))}, files)
    abi = json.loads((batch / (module + ".abi.json")).read_text())
    symbol = f"ebi_{len(module)}_{module}_main_0"
    payload = dict(type="non_neg_integer()", bytes=16, alignment=16,
                   passing="caller-owned result slot")
    entry = dict(function=f"{module}:main/0", symbol=symbol, source=source, parameters=[],
                 visibility="external", payload=payload, tagged=False)
    obj = batch / (module + ".o")
    require(abi["abi"] == "ebi-test-v1" and abi["stage"] == "relocatable ELF" and
            abi["module"] == module and abi["entries"] == [entry] and
            abi["optimization"] == int(level[1]) and abi["status"]["ok"] == 0 and
            abi["calling_convention"] == "i32 status (ptr result, ...), System V x86-64" and
            not abi["runtime_imports"] and abi["object_bytes"] == obj.stat().st_size, abi)
    for suffix in (".before.ll", ".ll"):
        llvm = (batch / (module + suffix)).read_text()
        require(abi["companion_sha256"][suffix] == files[module + suffix] and
                re.findall(r"@([\w.]+)", llvm) == [symbol] and
                re.search(rf"^define [^@\n]*\bi32 @{symbol}\(ptr [^,\n]*%out\)", llvm, re.M) and
                "store i128 42, ptr %out" in llvm, llvm)
    symbols = t.run("symbols", t.args.nm, "--format=posix", obj).stdout.splitlines()
    require([line.split()[:2] for line in symbols] == [[symbol, "T"]], symbols)
    (t.work / "host.cpp").write_text(HOST.replace("ENTRY", symbol))
    t.run("link", t.args.cxx, "-std=c++20", "host.cpp", obj, "-o", "host")
    output = t.run("execute", "./host")
    require(output.stdout == "42\n" and not output.stderr, (output.stdout, output.stderr))
    return dict(**record, erased=proof, runtime_sha256=sha(runtime.encode()), entry=entry,
                artifacts=files, value=output.stdout.strip())


def reject(t, row, seed):
    # Start with an exact copy of a successfully executed batch. An external
    # diagnostic model lets M01 check even a failed translation. Requesting the
    # in-batch model again exercises rollback at the previously published path.
    batch = t.work / "release"
    shutil.copytree(seed, batch)
    before = snapshot(seed)
    require(before and snapshot(batch) == before, "incomplete rollback baseline")
    first = t.build("O3", "Rejected.v", "diagnostic", expect=1)
    require(snapshot(batch) == before, "diagnostic build changed the previous batch")
    code = (t.work / "Rejected.v").read_bytes()
    check_result(t.case, row, first, code, "on")
    require("runtime-core entry=" not in first.stdout, "lowered a rejected source")

    second = t.build("O3", "release/Model.v", "rollback", expect=1)
    require(snapshot(batch) == before, "rollback changed the previous batch")
    require(first.stdout == second.stdout, "rejection changed with an in-batch model")
    # No rejected model may be published here. Use the diagnostic translation
    # from the first run to check the same source obligations and diagnostics.
    check_result(t.case, row, second, code, "on")
    return dict(diagnostics=row["errors"], diagnostic_model_sha256=sha(code),
                previous_batch=before, preserved=True)


def attempt(case, row, mode, args, out, seed):
    work = out / case / mode
    t = Trial(work, case, row, args)
    try:
        work.mkdir(parents=True)
        source = work / t.file
        source.write_bytes(row["source"].encode())
        require(sha(source.read_bytes()) == row["sha256"], "changed original source")
        if mode == "rejected":
            record = reject(t, row, seed)
        elif mode == "model":
            result = t.run("model", args.compiler, "verify", t.file, "--model", "--dump-core",
                           "--emit-rocq", "Model.v")
            value, core = result.stdout.split("\n", 1)
            require(value == row["model"] == "42", f"wrong model value {value}")
            record = dict(value=value, **evidence(case, row, core, work / "Model.v"))
        else:
            record = execute(t, row, mode)
        return dict(commands=t.commands, **record)
    except Exception as exc:
        detail = f"{type(exc).__name__}: {exc}"
        print(f"FAIL {case} {mode} {detail}", flush=True)
        return dict(commands=t.commands, failure=detail)


def matrix(args, out):
    cases = load_cases()
    rejected = [name for name, row in cases.items() if "errors" in row]
    native = [name for name, row in cases.items()
              if name not in rejected and "-export([main/0])." in row["source"]]
    models = [name for name in native if "model" in cases[name]]
    require((len(native), len(models), len(rejected)) == (11, 7, 32), "changed case partition")
    records = {}
    for name, row in cases.items():
        scope = "build" if name in native else "rollback" if name in rejected else "M01 only"
        records[name] = dict(scope=scope, module=row["module"], source_sha256=row["sha256"],
                             goals=row["goals"], runs={})
    report = dict(status="running", compiler_sha256=sha(args.compiler.read_bytes()),
                  prover="rocq", levels=LEVELS,
                  scope="Scalar native results and erasure. M01 checks both cache modes "
                        "and the 11 accepted sources without a public entry.",
                  cases=records)

    def save():
        if args.out:
            (out / "report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")

    def run(pool, tasks, seed=None):
        futures = {pool.submit(attempt, name, cases[name], mode, args, out, seed): (name, mode)
                   for name, mode in tasks}
        for future in as_completed(futures):
            name, mode = futures[future]
            records[name]["runs"][mode] = future.result()
            save()

    with ThreadPoolExecutor(args.jobs) as pool:
        run(pool, [(name, mode) for mode in LEVELS for name in native] +
            [(name, "model") for name in models])
        seed = next((out / name / mode / "release" for mode in LEVELS for name in native
                     if "failure" not in records[name]["runs"][mode]), None)
        if seed:
            report["rollback_seed"] = str(seed.relative_to(out))
            run(pool, [(name, "rejected") for name in rejected], seed)
        else:
            report["rollback_failure"] = "No successful native batch to preserve"

    for name in native:
        runs = records[name]["runs"]
        if any("failure" in r for r in runs.values()):
            continue
        for mode, record in runs.items():
            fields = ["value", "model_sha256", "evidence"]
            if mode in LEVELS:
                fields += ["entry", "runtime_sha256", "erased"]
            for field in fields:
                if record[field] != runs["O0"][field]:
                    records[name]["failure"] = f"{field} differs between {mode} and O0"
    failed = [name for name, r in records.items() if "failure" in r or
              any("failure" in attempt for attempt in r["runs"].values())]
    report["status"] = "failed" if failed or not seed else "passed"
    save()
    if failed or not seed:
        raise SystemExit(f"M07 failed for {', '.join(failed)}")
    print("PASS M07 native: 44 linked executions returned 42, 7 model comparisons, "
          "32 rejected builds preserved the previous batch. 11 source-only cases remain in M01.")


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--out", type=Path, help="keep transcripts and artifacts in a new directory")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    args.compiler = args.compiler.resolve()
    args.cxx = shutil.which(os.environ.get("EBI_CXX", "clang++-21"))
    args.nm = shutil.which("llvm-nm-21") or shutil.which("llvm-nm") or shutil.which("nm")
    if not args.cxx or not args.nm:
        parser.error("set EBI_CXX to a C++ compiler and provide llvm-nm or nm")
    with TemporaryDirectory(prefix="ebi-m07-") as tmp:
        out = args.out.resolve() if args.out else Path(tmp)
        if args.out:
            out.mkdir(parents=True)
        matrix(args, out)


if __name__ == "__main__":
    main()
