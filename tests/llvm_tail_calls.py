"""C15. Verify mutual transfers without a runtime, including the native stack high-water mark."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


EBI, OBJDUMP = sys.argv[1:]
CXX = os.environ["EBI_CXX"]
SOURCE = Path(__file__).resolve().with_suffix("")
PREFIX = "ebi_5_tails_"
PAIRS = (("even_1", "odd_1"), ("left_1", "right_1"), ("handler_1", "matched_1"),
         ("first_2", "last_2"), ("turn_7", "spin_7"), ("tagged_1", "other_1"),
         ("step_2", "next_2"), ("via_1", "relay_1"), ("negate_2", "resume_2"))
EDGES = {(PREFIX + x, PREFIX + y) for a, b in PAIRS for x, y in ((a, b), (b, a))}


def run(*args, error=None):
    result = subprocess.run(args, text=True, capture_output=True, timeout=60)
    if result.returncode != int(bool(error)) or error and error not in result.stderr:
        raise AssertionError((args, result.returncode, result.stdout[-500:], result.stderr[:1500]))
    return result.stdout


def rejected(work, name, source, message):
    path = work / f"{name}.ebi"
    path.write_text(f"-module({name}).\n-export([a/2]).\n" + source)
    run(EBI, "check", path)
    for opt in ("-O0", "-O3"):
        out = work / name
        out.mkdir(exist_ok=True)
        marker = out / f"{name}.o"
        marker.write_bytes(b"previous object")
        run(EBI, "build", path, "--emit-llvm", "--no-inline", opt, "-o", out, error=message)
        assert list(out.iterdir()) == [marker] and marker.read_bytes() == b"previous object"


def diagnostics(work):
    rejected(work, "arity", """
-spec a(u32(), u8()) -> u8().
a(0,X) -> X;
a(N,_) -> b(N-1).
-spec b(u32()) -> u8().
b(0) -> 0;
b(N) -> a(N-1,2).
""", "recursive tail transfer requires a compatible ABI")
    # Only the last example has an apparently safe incoming pointer at
    # emission time. A later self edge adds a local object to its PHI.
    for name, calls in (("literal", "a(N,{X,Y}) -> b(N-1,{Y,X})."),
                        ("direct", "a(N,P) -> b(N-1,flip(P))."),
                        ("backedge", "a(1,P) -> b(0,P); a(N,P) -> a(N-1,flip(P)).")):
        rejected(work, name, """
-spec flip({u8(),u8()}) -> {u8(),u8()}.
flip({X,Y}) -> {Y,X}.
-spec a(u32(),{u8(),u8()}) -> u8().
a(0,{X,_}) -> X;
""" + calls + """
-spec b(u32(),{u8(),u8()}) -> u8().
b(0,{_,X}) -> X;
b(N,P) -> a(N-1,P).
""", "recursive tail transfer would outlive native argument storage")


def verify_code(out):
    abi = json.loads((out / "tails.abi.json").read_text())
    assert not abi["resource_context"] and not abi["stack_sites"] and not abi["runtime_imports"]
    reported = {(op["function"], op["target"]) for op in abi["operations"]
                if op.get("tail") and "target" in op}
    assert reported == EDGES, reported ^ EDGES
    ir = (out / "tails.before.ll").read_text()
    functions = dict(re.findall(r"^define [^\n]+@(\w+)(\(.*?^})", ir, re.M | re.S))
    for src, dst in EDGES:
        assert re.search(rf"(%\w+) = musttail call i32 @{dst}\(ptr %out, .*\)\n\s*ret i32 \1\b",
                         functions[src]), (src, dst)
    swap = functions[PREFIX + "swap_3"]
    assert swap.count("br label %loop") == 2 and f"call i32 @{PREFIX}swap_3" not in swap
    rotate = functions[PREFIX + "rotate_3"]
    assert rotate.count("br label %loop") == 3
    assert len(re.findall(r"%tail\.arg\d* = alloca ", rotate)) == 2
    assert "alloca " not in functions[PREFIX + "exchange_3"]
    lookup = functions[PREFIX + "lookup_2"]
    assert lookup.count(f"call i32 @{PREFIX}flip_1") == 1
    assert f"notail call i32 @{PREFIX}first_2" in lookup
    assert f"call i32 @{PREFIX}narrow_1" in functions[PREFIX + "wide_1"]
    for name in ("wide_1", "protected_2", "cleanup_2", "decision_2"):
        assert "musttail" not in functions[PREFIX + name]

    # Check each actual relocation, including arguments passed on the stack.
    lines = run(OBJDUMP, "-dr", out / "tails.o").splitlines()
    jumps = set()
    for i, line in enumerate(lines):
        if entry := re.search(r"^\S+ <(\w+)>:$", line):
            caller = entry[1]
        if target := re.search(r"R_X86_64_PLT32\s+(\w+)", line):
            edge = (caller, target[1])
            if edge in EDGES:
                assert re.search(r"\bjmpq?\s", lines[i - 1]), (edge, lines[i - 1])
                jumps.add(edge)
    assert jumps == EDGES, jumps ^ EDGES
    for module in ("alpha", "beta"):
        cross = (out / f"{module}.before.ll").read_text()
        assert cross.count("musttail call i32 @ebi_") == 2
    return abi["atoms"]["zero"]


def exercise(work):
    alpha, beta = work / "alpha.ebi", work / "beta.ebi"
    alpha.write_text("""-module(alpha).
-export([even/1]).
-spec even(u32()) -> boolean().
even(0) -> true;
even(N) -> beta:odd(N-1).
""")
    beta.write_text("""-module(beta).
-export([odd/1]).
-spec odd(u32()) -> boolean().
odd(0) -> false;
odd(N) -> alpha:even(N-1).
""")
    driver = work / "driver.o"
    run(CXX, "-std=c++20", "-O2", "-pthread", "-c", SOURCE / "driver.cpp", "-o", driver)
    for opt in ("-O0", "-O1", "-O2", "-O3"):
        out = work / opt[1:]
        run(EBI, "build", SOURCE / "tails.ebi", alpha, beta, "--no-inline", "--emit-llvm",
            opt, "-o", out)
        zero = verify_code(out)
        exe = out / "run"
        run(CXX, "-pthread", "-Wl,-z,now", driver, out / "tails.o", out / "alpha.o",
            out / "beta.o", "-o", exe)
        peaks = dict(tuple(map(int, row.split())) for row in run(exe, str(zero)).splitlines())
        assert set(peaks) == {0, 1, 2, 3, 6, 7, 10_000, 100_000, 1_000_000, 1_000_001}
        # Allow one page of noise from worker startup on the same stack.
        assert 0 < min(peaks.values()) and max(peaks.values()) <= peaks[1] + 4096, peaks
        print(opt, "native stack peaks including pthread startup", peaks)


with TemporaryDirectory() as tmp:
    diagnostics(Path(tmp))
    exercise(Path(tmp))
