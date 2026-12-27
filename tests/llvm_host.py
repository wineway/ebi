"""Build and run a C++ host against the Ebi objects selected by CTest."""

from pathlib import Path
import shlex
import subprocess


def check(condition, detail):
    if not condition:
        raise AssertionError(detail)


class Host:
    def __init__(self, args, *, strict=False):
        self.ebi, self.cxx, runtime, sanitize, directory, *link = args
        self.runtime = Path(runtime)
        self.out = Path(directory)
        self.out.mkdir(exist_ok=True, parents=True)
        self.strict = strict
        self.sanitizers = (["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
                           if sanitize.upper() in {"1", "ON", "TRUE", "YES"} else [])
        self.link_flags = shlex.split(" ".join(link))

    def run(self, *args, error=None):
        """Require a clean exit or a specific diagnostic on a rejected input."""
        result = subprocess.run(args, capture_output=True, text=True, timeout=90)
        diagnostic = result.stderr
        rejected = error is not None
        check(result.returncode == int(rejected)
              and (error in diagnostic if rejected else not (self.strict and diagnostic))
              and "Sanitizer" not in diagnostic and "runtime error:" not in diagnostic,
              (args, result.returncode, result.stdout[-2000:], diagnostic[-4000:]))
        return diagnostic if rejected else result.stdout

    def compile(self, source, obj, *flags):
        include = Path(__file__).resolve().parents[1] / "src/runtime"
        self.run(self.cxx, "-std=c++20", "-O2", "-fno-lto", "-pthread", "-I", include,
                 *self.sanitizers, *flags, "-c", source, "-o", obj)

    def link(self, executable, *objects, flags=()):
        self.run(self.cxx, "-pthread", *objects, self.runtime, *flags, *self.sanitizers,
                 *self.link_flags, "-o", executable)
