"""Isolated frontend cases, proof transcripts and direct scalar ABI execution."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def executable(name):
    result = shutil.which(name)
    if not result:
        raise FileNotFoundError(f"Required executable missing or not executable: {name}")
    return str(Path(result).absolute())


class Suite:
    """Each command runs against isolated inputs. Keep the transcripts even on failure."""

    def __init__(self, args):
        self.args = args
        self.env = dict(os.environ)
        self.output = Path.cwd() / "Testing" / "ebi" / args.suite
        self.output.mkdir(parents=True, exist_ok=True)
        self.report = {"suite": args.suite, "tools": {}, "cases": []}

    def tools(self, *required):
        try:
            for name in required:
                program = executable(getattr(self.args, name))
                setattr(self, name, program)
                self.env["EBI" if name == "ebi" else "EBI_" + name.upper()] = program
                command = [program, "--version"]
                version = subprocess.check_output(command, text=True, env=self.env, timeout=15).strip()
                self.report["tools"][name] = {"path": program, "version": version}
                print(version)
        except (OSError, subprocess.SubprocessError) as error:
            self.report["failure"] = str(error)
            print(error, file=sys.stderr)
            return False
        return True

    @contextmanager
    def case(self, name, expected, *inputs):
        self.record = {"name": name, "expected": expected, "inputs": {}, "commands": []}
        self.report["cases"].append(self.record)
        with tempfile.TemporaryDirectory(prefix="ebi-test-") as work:
            self.work = Path(work)
            try:
                for path in inputs:
                    self.input(path.name, path.read_text(encoding="utf-8"))
            except OSError as error:
                self.record["failure"] = str(error)
                raise
            try:
                yield
            except (AssertionError, OSError, subprocess.SubprocessError) as error:
                self.record["failure"] = str(error)
                print("FAIL", name, error, file=sys.stderr)
            else:
                print("PASS", name)
            finally:
                target = self.output / f"{name}.v"
                if (self.work / "generated.v").exists():
                    shutil.copyfile(self.work / "generated.v", target)
                    self.record["rocq"] = target.name
                else:
                    target.unlink(missing_ok=True)
                if self.args.suite == "proofs":
                    log = self.output / f"{name}.log"
                    transcript = "".join(run.get("stdout", "") + run.get("stderr", "")
                                         for run in self.record["commands"])
                    log.write_text(transcript, encoding="utf-8")
                    self.record["transcript"] = log.name

    def input(self, filename, contents):
        self.record["inputs"][filename] = contents
        (self.work / filename).write_text(contents, encoding="utf-8")

    def run(self, *argv, status=0, timeout=300):
        command = [str(arg) for arg in argv]
        log = {"argv": command, "expected_status": status}
        self.record["commands"].append(log)
        proc = subprocess.run(command, cwd=self.work, env=self.env, capture_output=True,
                              text=True, timeout=timeout)
        log.update(status=proc.returncode, stdout=proc.stdout, stderr=proc.stderr)
        output = proc.stdout + proc.stderr
        require(proc.returncode == status, f"{command} exited {proc.returncode}\n{output}")
        require(not re.search(r"internal (?:compiler )?error|AddressSanitizer|runtime error:|"
                              r"cannot run |no such file|missing (?:input|module)|not found in path|"
                              r"terminate called|bad_optional_access|out_of_range",
                              output, re.I), output)
        return proc.stdout.strip() if status == 0 else output

    def save(self):
        cases = self.report["cases"]
        errors = sum("failure" in case for case in cases)
        self.report["passed"] = len(cases) - errors
        path = self.output / "report.json"
        path.write_text(json.dumps(self.report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        print(f"{len(cases) - errors}/{len(cases)} passed. Report in {path}")
        return 1 if errors or not cases or "failure" in self.report else 0


def artifacts(work):
    return sorted(str(path.relative_to(work)) for path in work.rglob("*")
                  if work / "out" in path.parents or path.suffix in {".o", ".ll", ".so", ".ebii", ".s"})


def run_scalar(root, objects, body):
    """Compile an independent C++ host, link actual AOT objects and run it."""
    with tempfile.TemporaryDirectory(prefix="scalar-", dir=root) as tmp:
        host = Path(tmp).resolve() / "host"
        source = host.with_suffix(".cpp")
        source.write_text(body, encoding="utf-8")
        compiler = os.environ.get("EBI_CXX", "clang++-21")
        subprocess.run([compiler, "-std=c++20", source, *objects, "-o", host],
                       cwd=root, check=True, timeout=90)
        return subprocess.check_output([host], cwd=root, text=True, timeout=30).strip()


def proof_enabled():
    """The full CTest profile supplies the pinned Rocq installation."""
    return os.environ.get("EBI_TEST_ROCQ", "OFF").upper() in {"ON", "1", "TRUE"}


def runtime_function(dump, name):
    """Extract one definition by fully qualified name from --dump-runtime."""
    marker = f"  function {name} "
    require(dump.count(marker) == 1, f"expected one {name} definition in runtime IR\n{dump}")
    return dump.split(marker, 1)[1].split("\n  function ", 1)[0]


def call_targets(dump, name):
    """Resolve specialized calls in a Runtime IR tree to the original Core declarations."""
    core, runtime = dump.split("runtime-core entry=")
    instances = {}
    for body in re.split(r"^runtime ", core, flags=re.M)[1:]:
        if declaration := re.search(r"^  instance (\S+)", body, re.M):
            instances[body.split()[0]] = declaration[1]
    targets = re.findall(r"\] call (\S+)(?: -> (\S+))?", runtime_function(runtime, name))
    return [instances.get(resolved, resolved or builtin) for builtin, resolved in targets]


def runtime_enabled(compiler):
    """Prefer CTest's explicit configuration, with a standalone CMake fallback."""
    enabled = os.environ.get("EBI_TEST_RUNTIME")
    if enabled is not None:
        return enabled.upper() in {"ON", "1", "TRUE"}
    cache = Path(compiler).resolve().parent / "CMakeCache.txt"
    return not cache.is_file() or "EBI_ENABLE_RUNTIME:BOOL=OFF" not in cache.read_text()
