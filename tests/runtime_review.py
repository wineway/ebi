"""Exercise production runtime review without changing an existing build."""

from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
CLANG = "/usr/bin/clang++-21"
AR = "/usr/bin/llvm-ar-21"


def run(*args):
    p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    assert p.returncode == 0, (args, p.stdout)


def digest(data):
    return hashlib.sha256(data).hexdigest()


@contextmanager
def replaced(path, changed):
    # A stale timestamp must not let an earlier positive review survive.
    before = path.read_bytes()
    stamp = path.stat().st_mtime_ns
    assert before != changed
    try:
        path.write_bytes(changed)
        os.utime(path, ns=(stamp, stamp))
        yield
    finally:
        path.write_bytes(before)
        os.utime(path, ns=(stamp, stamp))


class Project:
    def __init__(self, work):
        self.src = work / "project"
        self.build = work / "build"
        for directory in ("cmake", "src"):
            shutil.copytree(ROOT / directory, self.src / directory)
        shutil.copy(ROOT / "CMakeLists.txt", self.src)

    @property
    def archive(self):
        return self.build / "src/runtime/libebi_runtime.a"

    @property
    def identity(self):
        return self.build / "src/llvm/runtime_identity.hpp"

    def configure(self, gc, mode="Release", flags="", launcher="", cxx=CLANG):
        self.gc = gc
        run("cmake", "-G", "Ninja", "-S", self.src, "-B", self.build,
            "-DBUILD_TESTING=OFF", "-DCMAKE_CXX_COMPILER=" + cxx,
            "-DCMAKE_BUILD_TYPE=" + mode, "-DEBI_ENABLE_GC=" + gc,
            "-DCMAKE_CXX_FLAGS=" + flags, "-DCMAKE_CXX_COMPILER_LAUNCHER=" + launcher)

    def review(self, rejection=""):
        run("cmake", "--build", self.build, "--target", "ebi_runtime_identity", "-j2")
        header = self.identity.read_text()
        fields = dict(re.findall(r'char (\w+)\[\] = "([^"]*)";', header))
        actual = self.archive.read_bytes()
        assert "#define EBI_UPDATE_REVIEW_V1 1" in header
        assert fields["runtime"] == digest(actual) and f"size = {len(actual)};" in header
        if rejection:
            assert "bool reviewedUpdates = false;" in header, header
            assert rejection in fields["reviewFailure"], header
            assert not fields["reviewedSource"] and not fields["reviewedProfile"], header
            return
        assert "bool reviewedUpdates = true;" in header and not fields["reviewFailure"], header
        assert re.fullmatch("[0-9a-f]{64}", fields["reviewedSource"])
        for feature in ("clang++-21", "Release", "-O3", "EBI_ENABLE_GC=" + self.gc):
            assert feature in fields["reviewedProfile"]
        return fields["reviewedSource"]


def archives(project, work, reviewed):
    # A second implementation exports the original ABI version and even has
    # the right member name. It must not gain review status on a rebuild.
    wrong = work / "runtime.cpp.o"
    stub = work / "wrong.cpp"
    stub.write_text('extern "C" unsigned ebi_rt_abi_version() { return 1; }\n')
    run(CLANG, "-c", stub, "-o", wrong)
    copy = work / "other.a"
    objects = project.archive.parent / "CMakeFiles/ebi_runtime.dir"
    shutil.copy(project.archive, copy)
    run(AR, "r", copy, wrong)
    # Neither an altered member nor a matching change to the build-local
    # reference cache can substitute a new implementation.
    cache = project.build / "CMakeFiles/ebi-runtime-review" / reviewed
    cached = cache / digest((objects / "runtime.cpp.o").read_bytes())
    with replaced(project.archive, copy.read_bytes()), replaced(cached, wrong.read_bytes()):
        project.review("production member")
        assert digest(cached.read_bytes()) == cached.name
    shutil.copy(project.archive, copy)
    run(AR, "q", copy, wrong)
    with replaced(project.archive, copy.read_bytes()):
        project.review("extra production")
    copy.unlink()
    run(AR, "rcs", copy, objects / "stack.cpp.o", objects / "runtime.cpp.o",
        objects / "mailbox.cpp.o", objects / "views.cpp.o")
    with replaced(project.archive, copy.read_bytes()):
        project.review("order")
    changed = bytearray(project.archive.read_bytes())
    changed[80] ^= 1  # symbol index only, no member instruction changed
    with replaced(project.archive, changed):
        project.review("index")


def check(work):
    project = Project(work)
    project.configure("ON")
    on = project.review()
    original = project.archive.read_bytes()
    stamp = project.identity.stat().st_mtime_ns
    assert project.review() == on and project.identity.stat().st_mtime_ns == stamp
    archives(project, work, on)
    assert project.review() == on

    # Even a header-only mutation with identical machine code needs review.
    runtime = project.src / "src/runtime"
    for name in ("ebi_runtime.h", "initialized.hpp", "cell_format.hpp", "cells.hpp",
                 "tests/ebi_runtime_test.h",
                 "stack_internal.hpp", "mailbox_internal.hpp", "views_internal.hpp",
                 "ebi_views.h", "ebi_mailbox.h", "views.cpp", "stack.cpp", "mailbox.cpp"):
        path = runtime / name
        with replaced(path, path.read_bytes() + b"\n"):
            project.review("source " + name)
    body = runtime / "runtime.cpp"
    with replaced(body, body.read_bytes().replace(b"entry.commit(offset, n);", b"/* skipped */")):
        project.review("source runtime.cpp")
    shadow = runtime / "tests/ebi_runtime.h"
    shadow.write_text('#include "../ebi_runtime.h"\n')
    project.review("dependency set")
    shadow.unlink()
    commands = project.build / "compile_commands.json"
    with replaced(commands, commands.read_bytes().replace(b"-O3 ", b"-DUNKNOWN=1 -O3 ")):
        project.review("compile arguments")
    review = project.src / "cmake/RuntimeReview.json"
    manifest = json.loads(review.read_bytes())
    del manifest["tools"][CLANG]
    with replaced(review, json.dumps(manifest).encode()):
        project.review("manifest")
    assert project.review() == on

    project.configure("ON", flags="-DUNUSED_FLAG=1")
    project.review("configuration")
    assert project.archive.read_bytes() == original
    project.configure("ON", launcher="/usr/bin/env")
    project.review("configuration")
    project.configure("OFF")
    off = project.review()
    assert off != on
    with replaced(project.archive, original):
        project.review("production member")
    project.configure("OFF", mode="Debug")
    project.review("configuration")
    if shutil.which("g++"):
        project.build = work / "gcc"
        project.configure("OFF", cxx=shutil.which("g++"))
        project.review("configuration")


if __name__ == "__main__":
    tools = json.loads((ROOT / "cmake/RuntimeReview.json").read_bytes())["tools"]
    if not shutil.which("ninja") or any(not Path(path).is_file() or
                                       digest(Path(path).read_bytes()) != expected
                                       for path, expected in tools.items()):
        print("SKIP runtime review requires the pinned Linux x86-64 toolchain and Ninja")
        raise SystemExit(77)
    with tempfile.TemporaryDirectory(prefix="ebi-runtime-review-") as directory:
        check(Path(directory))
    print("PASS production reproductions, source and archive replacements, flags and fallback builds")
