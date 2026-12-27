"""Capture the two RI milestone paths using the unmodified Ebi and Rocq commands."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import resource
import shutil
import subprocess
import sys
import tempfile
import time


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def write_json(path, data):
    path.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n")


def record_tool(tool, args):
    """Pass through real tool results, keeping a source and an object digest."""
    out = Path(os.environ["TRACE_DIR"])
    binary = os.environ["TRACE_" + tool.upper()]
    source = Path(args[-1])
    tag = tool
    if args == ["--version"]:
        tag += "-version"
    elif tool == "rocq":
        tag = source.stem
        shutil.copyfile(source, out / source.name)
    start = time.monotonic()
    r = subprocess.run([binary, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    data = dict(tool=tool, args=args, exit=r.returncode, seconds=round(time.monotonic()-start, 3),
                cpu_seconds=round(usage.ru_utime+usage.ru_stime, 3), max_rss_kib=usage.ru_maxrss)
    if source.suffix == ".v":
        if source.with_suffix(".vo").is_file():
            data["object_sha256"] = digest(source.with_suffix(".vo"))
        data["source_sha256"] = digest(source)
    write_json(out / (tag + ".json"), data)
    (out / (tag + ".log")).write_bytes(r.stdout)
    sys.stdout.buffer.write(r.stdout)
    sys.exit(r.returncode)


def snapshot(path):
    return {str(f.relative_to(path)): digest(f) for f in path.rglob("*") if f.is_file()}


def capture(ebi, out, temp):
    tests = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    for tool in ("rocq", "rocqchk"):
        path = temp / tool
        path.write_text("#!" + sys.executable + "\n" + Path(__file__).read_text())
        path.chmod(0o755)
        key = "EBI_" + tool.upper()
        env["TRACE_" + tool.upper()] = str(Path(os.environ[key]).resolve())
        env[key] = str(path)
    batch = temp / "batch"
    checks = [
        ("plus_r", None), ("plus_l", "6:17: error: E_REFL"),
        ("plus_auto", None), ("one", "4:13: error: E_PROOF"),
        ("local_size", None), ("local_size_gap", "6:10: error: E_MEMORY_PROOF"),
    ]
    results = {}
    for name, expected in checks:
        work = out / name
        work.mkdir()
        env["TRACE_DIR"] = str(work)
        memory = name.startswith("local_size")
        sources = tests / ("rocq" if memory else "verification/cases")
        filename = name + ".ebi"
        shutil.copyfile(sources / filename, work / filename)
        args = ["build", filename, "--prover", "rocq", "--dump-core", "--dump-runtime",
                "--emit-rocq", "Model.v", "-o", str(batch)]
        if memory:
            manifest = name + ".memory"
            shutil.copyfile(sources / manifest, work / manifest)
            args.extend(["--verify-memory", manifest])
        before = snapshot(batch)
        start = time.monotonic()
        r = subprocess.run([ebi, *args], cwd=work, env=env, text=True,
                           capture_output=True, timeout=600)
        after = snapshot(batch)
        result = dict(command=args, exit=r.returncode, seconds=round(time.monotonic()-start, 3),
                      batch_before=before, batch_after=after, diagnostic=expected)
        write_json(work / "command.json", result)
        (work / "core.txt").write_text(r.stdout)
        (work / "diagnostics.txt").write_text(r.stderr)
        generated, = work.glob("EbiModel_*.v")
        if (digest(generated) != digest(work / "Model.v") or "  goal #1 " not in r.stdout
                or r.returncode != int(bool(expected))):
            raise AssertionError((name, r.returncode, r.stdout[-600:], r.stderr[-900:]))
        if expected:
            if (not before or before != after or expected not in r.stderr or "verified goal" in r.stdout
                    or "runtime-core" in r.stdout or (work / "rocqchk.log").exists()):
                raise AssertionError(("unexpected publication or diagnostic", name, r.stderr))
        else:
            audit, = work.glob("EbiAudit_*.log")
            report = audit.read_text()
            checked = (work / "rocqchk.log").read_text()
            if (not report.endswith("EBI_AUDIT_DONE\n")
                    or report.count("Closed under the global context") != r.stdout.count("rocq kernel ")
                    or "* Axioms: <none>" not in checked or checked.count("<none>") != 4
                    or "rocq verified goal #1" not in r.stdout or name + ".o" not in after
                    or name + ".abi.json" not in after
                    or memory != ("rocq verified memory reserve-v1" in r.stdout)):
                raise AssertionError(("missing audit", name, report, checked))
        results[name] = result
        print("PASS", name, expected or "verified", result["seconds"], flush=True)
    write_json(out / "report.json", dict(compiler_sha256=digest(ebi), cases=results,
                                        files=snapshot(out)))


if __name__ == "__main__":
    name = Path(sys.argv[0]).name
    if name in ("rocq", "rocqchk"):
        record_tool(name, sys.argv[1:])
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("compiler", type=Path)
        parser.add_argument("--out", type=Path, required=True)
        args = parser.parse_args()
        args.out.mkdir(parents=True, exist_ok=False)
        with tempfile.TemporaryDirectory(prefix="ebi-evidence-") as directory:
            capture(args.compiler.resolve(), args.out.resolve(), Path(directory))
