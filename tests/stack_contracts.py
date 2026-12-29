#!/usr/bin/env python3
"""D20. Verify both branches and rejected ELF replacements without executing them."""

import json
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


PROBE, CLANG, OUTPUT = sys.argv[1:]
OUTPUT = Path(OUTPUT)
SOURCE = Path(__file__).resolve().parent / "llvm_slots" / "points.ebi"
SUM = "ebi_6_points_sum_coords_2"
MAKE = "ebi_6_points_make_point_2"
LIMIT = "E_TARGET_CAPABILITY: llvm/linux-x86_64 cannot verify zero_alloc for "
ALLOC = "  %unexpected = call i32 @ebi_rt_v1_alloc(ptr null, ptr %context, i64 1)"
DECLARE = "declare i32 @ebi_rt_v1_alloc(ptr, ptr, i64)"


def run(*args, error=None):
    p = subprocess.run(args, text=True, capture_output=True, timeout=30)
    if (p.returncode != int(error is not None) or (error and error not in p.stderr)
            or "runtime error:" in p.stderr or "Sanitizer" in p.stderr):
        raise AssertionError((args, p.returncode, p.stderr[-3000:]))


def inject(original, function, statement, declaration="", cleanup=False):
    start = re.search(rf"^define [^\n]*@{re.escape(function)}\([^\n]*\{{\nentry:[^\n]*\n",
                      original, re.M)
    if not start:
        raise AssertionError(f"missing definition for {function}")
    at = start.end()
    if cleanup:
        end = original.index("\n}", at)
        at = original.index("\n", original.index("@ebi_rt_v1_stack_pop(", at, end)) + 1
    return original[:at] + statement + "\n" + original[at:] + "\n" + declaration + "\n"


def exercise(level, work):
    baseline = work / "baseline"
    run(PROBE, SOURCE, baseline, level)
    run(PROBE, SOURCE, baseline, level, "--verify-only")
    run(PROBE, SOURCE, baseline, level, "--verify-batch")
    ir = (baseline / "points.ll").read_text()
    expected = {}

    def verify(label, replacement, name, reason="unverified machine import ebi_rt_v1_alloc"):
        case = work / label
        case.mkdir()
        source = case / "points.ll"
        source.write_text(replacement)
        # Compile the already optimized input. Avoid another IR optimization
        # pass which could discard an intentionally unused negative fixture.
        run(CLANG, "-x", "ir", "-O0", "-fPIC", "-c", source, "-o", case / "points.o")
        if name:
            error = f"points.ebi:2:2: error: {LIMIT}points:{name} ({reason}"
            run(PROBE, SOURCE, case, level, "--verify-only", error=error)
            expected[label] = "rejected"
        elif (case / "points.o").read_bytes() == (baseline / "points.o").read_bytes():
            run(PROBE, SOURCE, case, level, "--verify-only")
            expected[label] = "accepted"
        else:
            # Unchanged IR passes the original stack audit. Only the later
            # byte comparison may reject independent code generation.
            error = "E_LLVM_ARTIFACT: missing or inconsistent checked artifact points.o"
            for mode in ("--verify-only", "--verify-batch"):
                run(PROBE, SOURCE, case, level, mode, error=error)
            expected[label] = "passed stack audit, rejected by replay"

    verify("unchanged", ir, None)
    verify("private", inject(ir, MAKE, ALLOC, DECLARE), "make_point/2")
    verify("native", inject(ir, SUM + ".native", ALLOC, DECLARE), "sum_coords/2")
    verify("fallback", inject(ir, SUM + ".process", ALLOC, DECLARE), "sum_coords/2")
    verify("cleanup", inject(ir, SUM + ".process", ALLOC, DECLARE, cleanup=True), "sum_coords/2")
    verify("indirect", inject(ir, SUM + ".native", "  %unknown = call i32 %context()"),
           "sum_coords/2", "unknown machine call or jump")
    verify("another_body", inject(ir, SUM + ".process", "  %other = call i32 @other_body()",
                                  "define internal i32 @other_body() noinline { ret i32 1 }"),
           "sum_coords/2", "unexpected machine target other_body")

    # An independent caller can allocate without changing the contract of
    # the checked callee. Check both emitted metadata and the actual object.
    unrelated = work / "unrelated"
    unrelated.mkdir()
    program = unrelated / "points.ebi"
    program.write_text(SOURCE.read_text().replace(
        "main() -> sum_coords(1, 2).",
        "main() -> {ok,B} = ebi_mem:alloc(1), ok = ebi_mem:free(B), sum_coords(1, 2)."))
    out = unrelated / "out"
    run(PROBE, program, out, level)
    run(PROBE, program, out, level, "--verify-only")
    report = json.loads((out / "points.allocation.json").read_text())
    if ("ebi_rt_v1_alloc" not in report["runtime_imports"] or
            {item["symbol"] for item in report["stack_contracts"]} != {MAKE, SUM}):
        raise AssertionError(report)
    expected["unrelated"] = "accepted"

    # Check the actual caller of a private constructor, even if LLVM emits
    # constant-pool vector loads for its four stores. The cleanup must be
    # covered on the divide-by-zero path as well as the success path.
    guarded = work / "guarded.ebi"
    guarded.write_text("""-module(guarded).
-export([read/1]).
-zero_alloc([read/1, words/0]).
-spec words() -> local(array(4,u32())).
words() -> stack:hint(ebi_array:from_tuple({1,2,3,4})).
-spec read(byte()) -> u32().
read(D) ->
    try
        A = words(),
        ebi_array:get(A, 0) div D
    after
        _ = stack:hint({D,D}),
        ok
    end.
""")
    checked = work / "checked"
    run(PROBE, guarded, checked, level)
    run(PROBE, guarded, checked, level, "--verify-only")
    expected["guarded"] = "accepted"
    guarded.write_text(guarded.read_text().replace(
        "_ = stack:hint({D,D}),", "{ok,B} = ebi_mem:alloc(1), ok = ebi_mem:free(B),"))
    run(PROBE, guarded, work / "denied", level,
        error=f"guarded.ebi:3:2: error: {LIMIT}guarded:read/1")
    expected["allocating_cleanup"] = "rejected"

    # Widening the division to 65 bits can insert a compiler-rt call only
    # during machine lowering. LLVM may instead prove that i64 is sufficient.
    ratio = work / "ratio.ebi"
    ratio.write_text("""-module(ratio).
-export([test/2]).
-spec test(u64(), u64()) -> integer().
test(X,Y) -> P = stack:hint({X,Y}), {A,B} = P, A div B.
""")
    unchecked = work / "unchecked"
    run(PROBE, ratio, unchecked, level)
    helper = b"__udivti3\x00" in (unchecked / "ratio.o").read_bytes()
    abi = json.loads((unchecked / "ratio.abi.json").read_text())
    [choice] = abi["stack_selection"]
    if helper:
        ir = (unchecked / "ratio.ll").read_text()
        assert choice["strategy"] == "process" and choice["native_frame_bytes"] is None, choice
        assert "unverified machine helper" in choice["reason"], choice
        assert "ebi_rt_v1_sync_enter" not in abi["runtime_imports"]
        assert "ebi_rt_v1_sync_leave" not in abi["runtime_imports"]
        assert "ebi_5_ratio_test_2.native" not in ir
        assert b"ebi_5_ratio_test_2.native" not in (unchecked / "ratio.o").read_bytes()
    expected["unguarded_division"] = choice["strategy"]
    ratio.write_text(ratio.read_text().replace("-spec test", "-zero_alloc([test/2]).\n-spec test"))
    error = f"ratio.ebi:3:2: error: {LIMIT}ratio:test/2 (unverified machine import __udivti3)"
    run(PROBE, ratio, work / "verified", level, error=error if helper else None)
    expected["compiler_rt"] = "rejected" if helper else "absent"
    return expected


OUTPUT.mkdir(parents=True, exist_ok=True)
observations = {}
for optimization in ("-O0", "-O3"):
    with TemporaryDirectory(dir=OUTPUT) as tmp:
        observations[optimization] = exercise(optimization, Path(tmp))
(OUTPUT / "contracts.json").write_text(json.dumps(observations, indent=2) + "\n")
