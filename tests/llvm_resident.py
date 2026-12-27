"""Exercise compiled activation links with C++ allocation failures and segment growth."""

import json
from pathlib import Path
import sys

from llvm_frames import validate_frames
from llvm_host import Host, check

SOURCE = Path(__file__).resolve().with_suffix("")
DEPTH = 50


def chain():
    # Each caller returns a distinct scalar. Leave all callers active until
    # the innermost yield. The chain exceeds the first 4096-byte segment.
    name = "deep"
    for i in range(DEPTH):
        target = f"level_{i + 1}"
        yield f"-spec {name}(byte()) -> 0..{255 + DEPTH - i}."
        yield f"{name}(X) -> A = {target}(X), A + 1."
        name = target
    yield f"-spec {name}(byte()) -> byte()."
    yield f"{name}(X) -> erlang:yield(), X."


def main():
    ebi, cxx, runtime, faults, sanitize, directory, *flags = sys.argv[1:]
    host = Host([ebi, cxx, runtime, sanitize, directory, *flags])
    work = host.out
    source = work / "resident.ebi"
    source.write_text((SOURCE / "resident.ebi.in").read_text() + "\n" + "\n".join(chain()) + "\n")
    host.compile(SOURCE.parents[1] / "src/runtime/tests/invoke_allocations.cpp", work / "wrap.o")
    for kind in ("production", "faults"):
        defines = ["-DEBI_RT_TESTING"] if kind == "faults" else []
        host.compile(SOURCE / "driver.cpp", work / f"{kind}.o", f"-DDEPTH={DEPTH}", *defines)
    for level in (0, 3):
        out = work / f"O{level}"
        host.run(ebi, "build", source, "--no-inline", "--emit-llvm", "--allocation-report",
                 "--opt-report", f"-O{level}", "-o", out)
        abi, allocation, opt = (json.loads((out / f"resident.{kind}.json").read_text())
                                for kind in ("abi", "allocation", "opt"))
        for key in ("invokes", "receives", "yields", "frame_abi"):
            check(abi[key] == allocation[key] == opt[key], key)
        before = (out / "resident.before.ll").read_text()
        layouts = validate_frames(abi, before)
        check(len(layouts) == DEPTH + 5 and len(abi["invokes"]) == DEPTH + 3, layouts)
        check("@llvm.memcpy" not in before and "alloca <{" not in before, level)
        peak = sum(size for key, size in layouts.items() if "_level_" in key or "_deep_" in key)
        check(4096 < peak < 8192, peak)
        for kind, library in (("production", runtime), ("faults", faults)):
            host.runtime = Path(library)
            binary = out / kind
            host.link(binary, work / f"{kind}.o", work / "wrap.o", out / "resident.o",
                      flags=("-Wl,--wrap=_Znwm", "-Wl,--wrap=_Znam"))
            host.run(binary, str(peak))
        print(f"O{level} verified {DEPTH + 1} resident frames, {peak} bytes across two segments")


if __name__ == "__main__":
    main()
