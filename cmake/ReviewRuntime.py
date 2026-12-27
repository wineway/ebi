"""Reproduce the accepted production runtime for the SU5/SU6 update checks.

RuntimeReview.json is a reviewed input to the compiler. Changes to sources,
headers, tools or object code require another implementation review. Never
populate it from the archive being checked, even on a clean build.
"""

import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


CXX = "/usr/bin/clang++-21"
AR = "/usr/bin/llvm-ar-21"
RANLIB = "/usr/bin/llvm-ranlib-21"
FLAGS = "-O3 -DNDEBUG -std=gnu++20 -fPIC -Wall -Wextra -Wpedantic -Wshadow".split()
# Bind the complete review, including the set of required files. A partial
# manifest must not silently remove a tool or header from the check.
REVIEW = "0e8f66b9f33dc3bab50a99d9dd774726208d6be35c193815bd339438b8e5da87"


class Unreviewed(Exception):
    pass


def require(condition, reason):
    if not condition:
        raise Unreviewed(reason)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def run(directory, *command):
    return subprocess.run(command, cwd=directory, env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"},
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=True).stdout


def check_tools(checksums):
    for name, expected in checksums.items():
        h = hashlib.sha256()
        with open(name, "rb") as tool:
            for block in iter(lambda: tool.read(1024 * 1024), b""):
                h.update(block)
        require(h.hexdigest() == expected, f"unreviewed tool {name}")


def source_snapshot(source, destination, files):
    # Compile the bytes we checked, with only these project headers available.
    # A newly introduced header in an include directory cannot shadow a system
    # header in both the production and the reference compilation.
    h = hashlib.sha256(b"ebi-update-runtime-v1\n")
    for name, expected in sorted(files.items()):
        data = (source / name).read_bytes()
        require(digest(data) == expected, f"unreviewed runtime source {name}")
        h.update(f"{expected}  {name}\n".encode("ascii"))
        path = destination / name
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(data)
    return h.hexdigest()


def check_includes(source, units, defines, files):
    # A new forwarding header (for example tests/ebi_runtime.h) can change
    # include resolution while leaving every emitted instruction unchanged.
    # Use relative filenames so the build root never enters the dependency set.
    deps = run(source, CXX, "--no-default-config", *defines, "-I.", *FLAGS,
               "-MM", "-MT", "unit", *units).decode().replace("\\\n", " ")
    actual = set()
    for line in deps.splitlines():
        require(line.startswith("unit: "), "invalid project dependency list")
        actual.update(str(Path(name)) for name in shlex.split(line[6:]))
    require(actual == set(files), "unreviewed project dependency set")


def check_commands(build, source, objects, units, defines):
    # Also reject added switches that happen to leave the current object bytes
    # unchanged. The compilation database supplies no flags to the rebuild.
    pending = set(units)
    for entry in json.loads((build / "compile_commands.json").read_bytes()):
        directory = Path(entry["directory"])
        # Makefiles record output relative to the top-level build directory,
        # although the compiler command runs in a subdirectory.
        output = build / entry["output"]
        if not output.is_relative_to(objects):
            continue
        unit = Path(entry["file"]).name
        require(unit in pending and output == objects / (unit + ".o") and
                Path(entry["file"]) == source / unit, "unexpected production compilation")
        pending.remove(unit)
        args = shlex.split(entry["command"])
        prefix = [CXX, *defines, "-I" + str(source), *FLAGS]
        # CMake's Ninja module scan sometimes supplies an empty response file.
        # An arbitrary response file would hide compiler switches.
        if len(args) == len(prefix) + 5 and args[-5] == "@" + args[-3] + ".modmap":
            require((directory / args[-5][1:]).read_bytes() == b"", "nonempty module map")
            del args[-5]
        require(args[:-4] == prefix and args[-4] == "-o" and directory / args[-3] == output
                and args[-2:] == ["-c", str(source / unit)],
                f"unreviewed compile arguments for {unit}")
    require(not pending, "missing production compile command")


def members(data, names):
    # Only deterministic, non-thin GNU archives with one index and short names
    # are produced by this profile. Do not extract an untrusted archive.
    require(data.startswith(b"!<arch>\n"), "invalid production archive")
    cursor = 8
    for name in ["", *names]:
        header = data[cursor:cursor + 60]
        require(len(header) == 60 and header[:16] == (name + "/").encode().ljust(16)
                and header[58:] == b"\x60\n" and header[48:58].strip().isdigit(),
                "wrong archive member set or order")
        start = cursor + 60
        size = int(header[48:58])
        require(0 < size <= len(data) - start, "truncated production member")
        if name:
            yield name, data[start:start + size]
        cursor = start + size + (size & 1)
    require(cursor == len(data), "extra production archive member")


def reproduce(directory, cache, defines, expected, production):
    cache.mkdir(parents=True, exist_ok=True)
    for name, actual in members(production, expected):
        obj = directory / name
        # The cache is private to this build and only saves recompilation. Its
        # contents must still match the independent, fixed object fingerprint.
        previous = cache / expected[name]
        saved = previous.read_bytes() if previous.is_file() else b""
        if digest(saved) == expected[name]:
            obj.write_bytes(saved)
        else:
            run(directory, CXX, "--no-default-config", *defines, "-I" + str(directory), *FLAGS,
                "-o", name, "-c", str(obj.with_suffix("")))
            saved = obj.read_bytes()
            require(digest(saved) == expected[name], f"unreviewed reference code for {name}")
            copy = directory / "cache-entry"
            copy.write_bytes(saved)
            copy.replace(previous)
        require(actual == saved, f"production member differs from reference {name}")
    # Include the symbol index, headers, alignment and any trailing bytes.
    run(directory, AR, "qc", "reference.a", *expected)
    run(directory, RANLIB, "reference.a")
    require((directory / "reference.a").read_bytes() == production,
            "production archive index or headers differ from reference")


def review(source, build, objects, archive, pinned, gc):
    require(gc in {"OFF", "ON"}, "unknown GC configuration")
    data = Path(__file__).with_name("RuntimeReview.json").read_bytes()
    require(digest(data) == REVIEW, "unrecognized runtime review manifest")
    manifest = json.loads(data)
    files = manifest["sources"]
    defines = []
    units = ["runtime.cpp", "stack.cpp", "mailbox.cpp"]
    if gc == "ON":
        files.update(manifest["gc_sources"])
        defines.append("-DEBI_ENABLE_GC=1")
        units.append("views.cpp")
    check_commands(build, source, objects, units, defines)
    production = archive.read_bytes()
    require(digest(production) == pinned, "production archive changed during review")
    expected = {name + ".o": manifest["objects"][name + ".o"] for name in units}
    expected["runtime.cpp.o"] = expected["runtime.cpp.o"][gc]
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        reviewed = source_snapshot(source, Path(tmp), files)
        check_tools(manifest["tools"])
        check_includes(source, units, defines, files)
        cache = build / "CMakeFiles" / "ebi-runtime-review" / reviewed
        reproduce(Path(tmp), cache, defines, expected, production)
        return reviewed


if __name__ == "__main__":
    try:
        print(review(*map(Path, sys.argv[1:5]), *sys.argv[5:]))
    except Unreviewed as error:
        sys.exit(str(error))
    except (OSError, KeyError, TypeError, ValueError, subprocess.SubprocessError):
        sys.exit("could not reproduce the reviewed runtime with the fixed toolchain")
