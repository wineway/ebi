"""M08–M09. Reproduce, interrupt and recover a staged compiler release."""

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import stat
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from check import load_cases, require, sha
from milestone import digest, write_json


HERE = Path(__file__).resolve().parent
TOOLS = HERE.parents[1] / "tools/rocq"
PROFILES = ("plain", "pure", "iris")
SCHEMA = "ebi-ri8-ri9-1"
PLAIN = b"-module(plain).\n-export([main/0]).\n-spec main() -> u32().\nmain() -> 42.\n"
EXTRA = PLAIN.replace(b"plain", b"replacement").replace(b"42.", b"43.")
TIMEOUT = 1800


def inputs(profile):
    if profile == "plain":
        return {"plain.ebi": PLAIN}
    sources = {"plus_auto.ebi": load_cases()["plus_auto"]["source"].encode()}
    if profile == "iris":
        fixtures = {
            "local_size.ebi": "b07caacdd36bbdc5ced2d055c0572aaf33001e734fabe27d3b02c36dcd5dc914",
            "local_size.memory": "c76f6f9ee20478aaea8a9baccdb4168ed977fc652bfa6ff6fab66c4f50e77540",
        }
        for name, expected in fixtures.items():
            sources[name] = (HERE.parent / "rocq" / name).read_bytes()
            require(sha(sources[name]) == expected, f"changed reserve fixture {name}")
    return sources


def manifest(files):
    return {name: {"bytes": len(data), "sha256": sha(data)} for name, data in sorted(files.items())}


def read_tree(root, blocked=False, flat=False):
    """Read data only. Refuse redirects, shared files and nonregular entries."""
    def failed(error):
        raise error

    require(stat.S_ISDIR(root.lstat().st_mode), f"expected directory {root}")
    files = {}
    # The fixed fixtures fit comfortably within these bounds, including all
    # .vo files. Limit reads from a supplied archive before parsing its report.
    budget = 32 * 1024 * 1024
    for folder, dirs, names, fd in os.fwalk(root, follow_symlinks=False, onerror=failed):
        require(not flat or not dirs, "unexpected directory in a flat package")
        require(len(Path(folder).relative_to(root).parts) <= 4, "archive nesting limit")
        for name in dirs:
            require(stat.S_ISDIR(os.stat(name, dir_fd=fd, follow_symlinks=False).st_mode),
                    f"invalid directory {name}")
        for name in names:
            rel = (Path(folder) / name).relative_to(root).as_posix()
            info = os.stat(name, dir_fd=fd, follow_symlinks=False)
            if blocked and rel == "stop" and stat.S_ISFIFO(info.st_mode):
                continue
            require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1, f"unexpected file {rel}")
            budget -= info.st_size
            require(budget >= 0 and len(files) < 1024, "archive size limit")
            with os.fdopen(os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK,
                                   dir_fd=fd), "rb") as f:
                require(os.path.samestat(info, os.fstat(f.fileno())), f"changed file {rel}")
                files[rel] = f.read(info.st_size + 1)
                require(len(files[rel]) == info.st_size and
                        os.fstat(f.fileno()).st_ctime_ns == info.st_ctime_ns, f"changed data {rel}")
    return files


def copy_data(dest, files):
    dest.mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        require(name == Path(name).name and name not in ("", ".", ".."), f"invalid member {name}")
        with (dest / name).open("xb") as f:
            f.write(data)


def tool_lock(profile):
    if profile == "plain":
        return {}
    lock = json.loads((TOOLS / "toolchain.lock.json").read_bytes())
    trees = lock["trees"]
    versions = lock["versions"]
    if profile == "pure":
        trees = {"pure": trees["pure"]}
        versions = {k: v for k, v in versions.items() if k not in ("iris", "stdpp")}
    return dict(trees=trees, versions=versions, banners=lock["banners"])


def toolchain_module():
    if str(TOOLS) not in sys.path:
        sys.path.insert(0, str(TOOLS))
    import toolchain
    return toolchain


def pure_toolchain(root, isolated):
    """Use only Rocq even when the configured installation includes Iris."""
    tools = toolchain_module()
    trees = tools.fingerprints(root)
    pure = tool_lock("pure")["trees"]
    if trees == pure:
        return root
    require(trees == tool_lock("iris")["trees"], "toolchain mismatch for pure")

    def omit_memory(directory, names):
        return tools.MEMORY if Path(directory) == root / tools.CONTRIB else ()

    require(not isolated.is_relative_to(root), "toolchain copy must be isolated")
    for top in ("bin", "dist"):
        shutil.copytree(root / top, isolated / top, symlinks=True, ignore=omit_memory)
    require(tools.fingerprints(isolated) == pure, "incorrect isolated Rocq tree")
    return isolated


def dependencies(compiler, profile, root):
    require(compiler.is_file() and os.access(compiler, os.X_OK), "missing compiler")
    tools = tool_lock(profile)
    if tools:
        # Verify the installed files, wrappers and search trees before executing anything.
        require(toolchain_module().fingerprints(root) == tools["trees"],
                f"toolchain mismatch for {profile}")
    return dict(compiler=dict(bytes=compiler.stat().st_size, sha256=digest(compiler)),
                host=[platform.system(), platform.machine()], tools=tools)


def negatives(profile):
    error = {"plain": "plain.ebi:4:11: error: type mismatch",
             "pure": "plus_auto.ebi:6:17: error: E_REFL:",
             "iris": "local_size.ebi:6:10: error: E_MEMORY_PROOF:"}[profile]
    result = {"bad-default": error, "bad-explicit": error,
              "no-tools": "E_ROCQ_TOOL:", "interface": "E_INTERFACE:",
              "collision": "E_OUTPUT_COLLISION:", "backend": "unknown backend unavailable",
              "prover": "unknown prover unavailable", "blocked": "cannot preserve special file"}
    if profile == "pure":
        result["no-iris"] = ("E_ROCQ_LIBRARY: cannot load proof libraries "
                             "(memory verification requires Iris and std++)")
    return result


def steps(profile):
    for mode in ("cold", "warm"):
        for action in ("check", "verify", "build"):
            yield f"{mode}-{action}"
    yield from negatives(profile)
    yield "recover-build"


def recipe(profile, name, baseline):
    """Only local recipes supply command arguments and source mutations."""
    data = inputs(profile)
    mode, _, action = name.partition("-")
    negative = name in negatives(profile)
    if negative:
        action = "build"
    interface = Path(next(iter(data))).with_suffix(".ebii").name
    if mode == "bad":
        file, original, wrong = {
            "plain": ("plain.ebi", b"42.", b"bad."),
            "pure": ("plus_auto.ebi", b"ebi:auto()", b"ebi:refl()"),
            "iris": ("local_size.ebi", b"alloc(C)", b"alloc(N)"),
        }[profile]
        data[file] = data[file].replace(original, wrong)
    elif name == "blocked":
        data = {"replacement.ebi": EXTRA}
    elif name == "no-tools" and profile == "plain":
        data = inputs("pure")
    elif name == "no-iris":
        data = inputs("iris")
    args = [action, *(file for file in data if file.endswith(".ebi")), "--dump-core", "--dump-runtime"]
    if mode == "warm" or name == "bad-explicit":
        args += ["--prover", "rocq"]
        if action == "build":
            args += ["--backend", "llvm"]
    if action != "verify":
        args += ["--emit-interface", "-o", "batch"]
    if action == "build":
        args += ["--emit-llvm"]
    if name == "recover-build":
        args += ["--require-interface", f"saved/{interface}"]
    elif "local_size.memory" in data:
        args += ["--verify-memory", "local_size.memory"]
    if name == "interface":
        args += ["--require-interface", "broken.ebii"]
        data["broken.ebii"] = b"EBI-INTERFACE 999\n" + baseline[interface].split(b"\n", 1)[1]
    elif name in ("prover", "backend"):
        args += ["--" + name, "unavailable"]
    elif name == "collision":
        args += ["--emit-rocq", next(iter(data))]
    elif not negative and profile != "plain":
        if action == "verify":
            args += ["--model", "--emit-rocq", "Model.v"]
        else:
            args += ["--emit-rocq", "batch/Model.v"]
    elif mode == "bad" and profile != "plain":
        args += ["--emit-rocq", "Rejected.v"]
    return data, args


def wrapper(root):
    # Executed only from this run's private temporary directory. Keep the
    # real .vo files as data for comparing each trace with its input.
    code = f"""#!{sys.executable} -IB
import os, shutil, sys
from pathlib import Path
sys.path.insert(0, {str(HERE)!r})
from milestone import record_tool
tool = Path(sys.argv[0]).name
directory = Path(os.environ['TRACE_DIR'])
with (directory / 'order.txt').open('a') as stream:
    print(tool, *sys.argv[1:], file=stream)
try:
    record_tool(tool, sys.argv[1:])
finally:
    if sys.argv[1] == 'compile':
        obj = Path(sys.argv[-1]).with_suffix('.vo')
        if obj.is_file():
            shutil.copyfile(obj, directory / obj.name)
"""
    for tool in ("rocq", "rocqchk"):
        path = root / tool
        path.write_text(code)
        path.chmod(0o700)


def measured(command, work, env, log):
    # wait4 reports this child and its descendants, independent of earlier steps.
    start = time.monotonic()
    with (log / "stdout.txt").open("wb") as out, (log / "stderr.txt").open("wb") as err:
        with subprocess.Popen(command, cwd=work, env=env, stdout=out, stderr=err,
                              start_new_session=True) as proc:
            while True:
                pid, status, usage = os.wait4(proc.pid, os.WNOHANG)
                if pid:
                    proc.returncode = os.waitstatus_to_exitcode(status)
                    break
                if time.monotonic() - start > TIMEOUT:
                    os.killpg(proc.pid, signal.SIGKILL)
                    raise subprocess.TimeoutExpired(command, TIMEOUT)
                time.sleep(0.01)
    return dict(command=command, exit=proc.returncode, seconds=round(time.monotonic() - start, 4),
                cpu_seconds=round(usage.ru_utime + usage.ru_stime, 4), max_rss_kib=usage.ru_maxrss)


def run_step(args, tmp, out, name, baseline, seed, restored):
    profile = args.profile
    label, _, action = name.partition("-")
    error = negatives(profile).get(name)
    data, flags = recipe(profile, name, baseline)
    work, log = tmp / name, out / "steps" / name
    if label == "recover":
        sources, previous = restored
        require(sources == data and previous == baseline, "archive mismatch")
        data = sources
        copy_data(work / "saved", previous)
    copy_data(work, data)
    log.mkdir(parents=True)
    if error:
        copy_data(log / "inputs", data)
    batch = work / "batch"
    if seed:
        copy_data(batch, seed)
    if name == "blocked":
        os.mkfifo(batch / "stop")
    cache = tmp / "state" / (action if label in ("cold", "warm") else name)
    if label == "warm":
        require(cache.is_dir(), "missing cold cache")
    else:
        cache.mkdir(parents=True)
    temp, tools = work / "tmp", log / "tools"
    temp.mkdir()
    tools.mkdir()
    env = dict(PATH="/usr/bin:/bin", LANG="C.UTF-8", HOME=str(cache), TMPDIR=str(temp),
               XDG_CACHE_HOME=str(cache), EBI_ROCQ_TIMEOUT_MS="900000", TRACE_DIR=str(tools))
    for tool in ("rocq", "rocqchk"):
        env["EBI_" + tool.upper()] = str(tmp / ("absent" if name == "no-tools" else tool))
        if args.toolchain:
            env["TRACE_" + tool.upper()] = str(args.toolchain / "bin" / tool)
    record = measured([str(args.compiler), *flags], work, env, log)
    after = read_tree(batch, blocked=name == "blocked", flat=True) if batch.exists() else {}
    record.update(before=manifest(seed), after=manifest(after),
                  cache="retained" if label == "warm" else "fresh")
    write_json(log / "command.json", record)
    stdout = (log / "stdout.txt").read_text()
    stderr = (log / "stderr.txt").read_text()
    require(record["exit"] == int(bool(error)) and (error in stderr if error else not stderr),
            (name, record["exit"], stderr[-1800:], stdout[-300:]))
    require(all((work / f).read_bytes() == value for f, value in data.items()), f"{name}: input changed")
    if error:
        require(seed == after, f"{name}: previous batch changed")
        if name == "blocked":
            require((batch / "stop").is_fifo(), "interruption marker disappeared")
        if (work / "Rejected.v").exists():
            shutil.copyfile(work / "Rejected.v", log / "Rejected.v")
    elif action == "verify" and profile != "plain":
        shutil.copyfile(work / "Model.v", log / "Model.v")
    elif label == "recover":
        require(read_tree(work / "saved", flat=True) == previous == after,
                "recovery produced a mixed batch")
    print(f"{profile} {name} {record['seconds']:.3f}s {record['max_rss_kib']} KiB", flush=True)
    return after


def capture(args, tmp, dest):
    deps = dependencies(args.compiler, args.profile, args.toolchain)
    restored = summary = None
    if args.restore:
        from release_check import take, validate
        prior = read_tree(args.restore)
        summary = validate(prior)
        require(summary["profile"] == args.profile and summary["dependencies"] == deps,
                "restore requires the recorded profile, compiler, target and toolchain")
        restored = take(prior, "inputs"), take(prior, "batch")
    dest.mkdir(parents=True)
    wrapper(tmp)
    copy_data(dest / "inputs", inputs(args.profile))
    if args.toolchain:
        shutil.copyfile(TOOLS / "toolchain.lock.json", dest / "toolchain.lock.json")
    outputs = {}
    for name in steps(args.profile):
        mode, _, action = name.partition("-")
        baseline = outputs.get("cold-build", {})
        if mode == "recover":
            require(dependencies(args.compiler, args.profile, args.toolchain) == deps,
                    "changed dependencies before recovery")
            # Only pass saved data to Ebi after making an independent build
            # with local sources and comparing the complete release bytewise.
            saved = read_tree(dest / "inputs", flat=True), read_tree(dest / "batch", flat=True)
            require(restored is None or restored == saved, "prior release differs from the fresh build")
            restored = restored or saved
        seed = baseline if name in negatives(args.profile) else (
            outputs["cold-" + action] if mode == "warm" else {})
        outputs[name] = run_step(args, tmp, dest, name, baseline, seed, restored)
        if name == "cold-build":
            copy_data(dest / "batch", outputs[name])
        if mode == "warm":
            require(outputs[name] == seed, f"explicit {action} changed artifacts")
    require(dependencies(args.compiler, args.profile, args.toolchain) == deps, "changed dependencies")
    from release_check import finish
    finish(dest, args.profile, deps, summary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path, help="independently supplied Ebi executable")
    parser.add_argument("--profile", choices=PROFILES, required=True)
    parser.add_argument("--toolchain", type=Path, metavar="DIR",
                        help="locked Rocq installation, including Iris for the iris profile")
    parser.add_argument("--out", type=Path, help="new directory for evidence and artifacts")
    parser.add_argument("--restore", type=Path, help="previous capture for independent replay")
    args = parser.parse_args()
    if (args.toolchain is None) != (args.profile == "plain"):
        parser.error("use --toolchain only for pure and iris, where it is required")
    args.compiler = args.compiler.resolve(strict=True)
    if args.toolchain:
        args.toolchain = args.toolchain.resolve(strict=True)
    if args.restore:
        require(not args.restore.is_symlink(), "expected an isolated archive directory")
        args.restore = args.restore.resolve(strict=True)
        for path in (args.compiler, args.toolchain, HERE, TOOLS):
            require(not path or not path.is_relative_to(args.restore), "archived tools are forbidden")
    if args.out:
        require(not os.path.lexists(args.out), "--out requires a new directory")
        args.out = args.out.resolve()
        for path in (args.restore, args.toolchain):
            require(not path or not args.out.is_relative_to(path), "output must be isolated")
    with TemporaryDirectory(prefix="ebi-release-") as directory:
        tmp = Path(directory)
        if args.profile == "pure":
            args.toolchain = pure_toolchain(args.toolchain, tmp / "pure")
        capture(args, tmp, args.out or tmp / "capture")


if __name__ == "__main__":
    try:
        main()
    except (AssertionError, OSError, ValueError, KeyError, TypeError, IndexError, AttributeError,
            OverflowError, RecursionError, subprocess.TimeoutExpired) as e:
        sys.exit(f"release check failed: {e}")
