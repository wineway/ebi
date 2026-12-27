"""RI4 and R01. Preserve callback applications and their checked operands."""

from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from repair.check import evidence


EBI = Path(sys.argv[1]).resolve()
EXAMPLE = Path(__file__).resolve().parent / "rocq" / "callback_model.ebi"


def verify(work, name, source, error=None, marker=None):
    path = work / f"{name}.ebi"
    path.write_text(source)
    model = path.with_suffix(".v")
    command = [EBI, "verify", path.name, "--prover", "rocq", "--model",
               "--emit-rocq", model.name, "--dump-core", "--dump-runtime"]
    result = subprocess.run(command, cwd=work, capture_output=True, text=True, timeout=300)
    if result.returncode != int(bool(error)) or any(
        text in result.stderr for text in ("Sanitizer", "runtime error:", "internal error")
    ):
        raise AssertionError((command, result.returncode, result.stdout[-800:], result.stderr[-1200:]))
    if error:
        prefix = source[:source.index(marker)]
        line = prefix.count("\n") + 1
        column = len(prefix.rsplit("\n", 1)[-1]) + 1
        assert f"{path.name}:{line}:{column}: error: {error}:" in result.stderr, result.stderr
        assert "rocq verified" not in result.stdout + result.stderr
    return result.stdout, model.read_text() if model.exists() else ""


def check_calls(work):
    output, model = verify(work, "callback_model", EXAMPLE.read_text())
    core, runtime = output.split("runtime-core entry=")
    assert core.splitlines()[0] == "19", core
    checked = list(evidence(core, model).values())
    stem = "ef_callback_5fmodel__"
    assert checked.count(stem + "again__2") == 2 and stem + "main__0" in checked, checked
    assert core.count("tick/0 evidence total invoked") == 2, core
    assert core.count("inc/1 evidence total invoked") == 5, core

    # A direct nullary call is a value in Gallina. A reference accepts unit.
    assert f"(fun (_ : unit) => {stem}tick__0)" in model, model
    assert f"({stem}tick__0)" in model and f"({stem}inc__1 2)" in model, model
    assert model.count("(p_1 tt)") == 2 and model.count("(p_1 k_N)") == 2, model
    assert re.search(r"let (v_\d+) : nat := \(p_1 2\) in\n  let v_\d+ : nat := \(p_1 \1\)", model)

    # The source IDs used by both goals must be the same two distinct
    # applications retained in the body after proof erasure.
    body = runtime.split("  function callback_model:again/2 ", 1)[1].split("\n  function ", 1)[0]
    lhs, rhs = re.findall(r" apply :: non_neg_integer\(\) value=(\d+)", body)
    assert lhs != rhs and f"value#{rhs} <= value#{lhs}" in core, core
    assert f"0 = ebi:sub(value#{lhs}, value#{rhs})" in core, core
    assert "witness" not in runtime and model.count(f"({stem}witness__1 ") == 2, model


def check_differences(work):
    different = EXAMPLE.read_text().replace("callback_model", "arguments").replace(
        "B = F(N)", "B = F(N + 1)")
    _, model = verify(work, "arguments", different, "E_NAT_SUB", "- B")
    assert "(p_1 k_N)" in model and "(p_1 (ebi_add k_N 1))" in model, model

    # A proof argument must also retain the two distinct evaluated values.
    proof = """-module(different_proof).
-export([main/0]).
-total([main/0, verify/1, inc/1, same/3]).
-spec same(ebi:nat(X), ebi:nat(Y), ebi:eq(X, Y)) -> ebi:nat().
same(X, _, _) -> X.
-spec verify(fun((ebi:nat()) -> ebi:nat())) -> ebi:nat().
verify(F) -> same(F(0), F(1), ebi:refl()).
-spec inc(ebi:nat()) -> ebi:nat().
inc(N) -> N + 1.
-spec main() -> ebi:nat().
main() -> verify(fun inc/1).
"""
    _, model = verify(work, "different_proof", proof, "E_REFL", "ebi:refl()")
    assert "(p_1 0)" in model and "(p_1 1)" in model and " := eq_refl in" in model

    targets = """-module(targets).
-export([main/0]).
-total([main/0, diff/2, zero/0, one/0]).
-spec diff(fun(() -> ebi:nat()), fun(() -> ebi:nat())) -> ebi:nat(0).
diff(F, G) -> F() - G().
-spec zero() -> ebi:nat().
zero() -> 0.
-spec one() -> ebi:nat().
one() -> 1.
-spec main() -> ebi:nat().
main() -> diff(fun zero/0, fun one/0).
"""
    _, model = verify(work, "targets", targets, "E_NAT_SUB", "- G()")
    assert "(p_1 tt)" in model and "(p_2 tt)" in model, model


def check_evidence(work):
    # Even two syntactically identical applications need a total target.
    source = """-module(unchecked).
-export([main/0]).
-total([main/0, diff/1]).
-spec diff(fun(() -> ebi:nat())) -> ebi:nat(0).
diff(F) -> F() - F().
-spec tick() -> ebi:nat().
tick() -> 1.
-spec main() -> ebi:nat().
main() -> diff(fun tick/0).
"""
    _, model = verify(work, "unchecked", source, "E_TOTAL_CALLBACK", "fun tick/0")
    assert not model

    # The declaration of a total target cannot stand in for its own proof.
    invalid = source.replace("unchecked", "invalid").replace("diff/1]).", "diff/1, tick/0]).")
    invalid = invalid.replace("tick() -> 1.", "tick() -> 1 div 0.")
    _, model = verify(work, "invalid", invalid, "E_DIV_ZERO", "div 0")
    assert "(ebi_div 1 0 " in model and "(fun (_ : unit) => ef_invalid__tick__0)" in model

    (work / "foreign.hrl").write_text("-spec foreign:tick() -> non_neg_integer().\n")
    external = source.replace("-module(unchecked).", '-module(external).\n-include("foreign.hrl").')
    external = external.replace("fun tick/0", "fun foreign:tick/0")
    _, model = verify(work, "external", external, "E_UNTRUSTED_FACT", "fun foreign:tick/0")
    assert not model


def check_native_requirements(work):
    # Pure runtime functions can specialize a known target without proving
    # totality. Keep both calls and every target-specific requirement.
    path = work / "callback_pure.ebi"
    source = """-module(callback_pure).
-export([main/0]).
-check({[diff/1, tick/0], [pure]}).
-spec diff(fun(() -> integer())) -> integer().
diff(F) -> F() - F().
-spec tick() -> integer().
tick() -> 1.
-spec main() -> integer().
main() -> diff(fun tick/0).
"""
    path.write_text(source)
    command = [EBI, "build", path.name, "--no-inline", "-O0", "--emit-llvm", "--dump-core",
               "-o", "native"]
    run = subprocess.run(command, cwd=work, text=True, capture_output=True, timeout=60)
    assert run.returncode == 0 and "rocq verified" not in run.stdout, run.stderr
    assert run.stdout.count("tick/0 evidence pure invoked") == 2, run.stdout
    directory = work / "native"
    ir = (directory / "callback_pure.before.ll").read_text()
    assert ir.count("call i32 @ebi_13_callback_pure_tick_0(") == 2, ir
    previous = {p.name: p.read_bytes() for p in directory.iterdir() if p.is_file()}

    path.write_text(source.replace("-spec diff", "-check({diff/1, [no_alloc]}).\n-spec diff"))
    run = subprocess.run(command, cwd=work, text=True, capture_output=True, timeout=60)
    assert run.returncode == 1 and "E_TARGET_CAPABILITY" in run.stderr, run.stderr
    assert "cannot verify no_alloc for callback_pure:diff/1" in run.stderr, run.stderr
    assert {p.name: p.read_bytes() for p in directory.iterdir() if p.is_file()} == previous


with TemporaryDirectory(prefix="ebi-rocq-callbacks-") as tmp:
    check_calls(Path(tmp))
    check_differences(Path(tmp))
    check_evidence(Path(tmp))
    check_native_requirements(Path(tmp))
print("PASS RI4 total callback models, distinct operands, and checked references")
