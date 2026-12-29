"""RI4. Verify finite atom indices, dependent matches and their actual callers."""

import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from repair.check import evidence

EBI = Path(sys.argv[1]).resolve()
ROCQ = os.environ.get("EBI_ROCQ", "rocq")
TESTS = Path(__file__).resolve().parent
PAYLOAD = (TESTS.parent / "examples" / "payload.ebi").read_text()
CHOICES = (TESTS / "rocq" / "payload_choices.ebi").read_text()


def run(*args, reject=False):
    result = subprocess.run(args, cwd=work, capture_output=True, text=True, timeout=300)
    if (result.returncode != int(reject) or any(
            word in result.stderr for word in ("internal error", "Sanitizer", "runtime error:"))):
        raise AssertionError((args, result.returncode, result.stdout[-700:], result.stderr[-1200:]))
    return result


def injection(labels, label):
    # Compute the singleton and its position independently of the compiler.
    code = int.from_bytes(b"\x01" + label.encode(), "big")
    term = f"(exist _ {code}%positive eq_refl)"
    i = labels.index(label)
    if i + 1 < len(labels):
        term = f"(inl {term})"
    return "(inr " * i + term + ")" * i


def verify(module, source, functions, expected, values):
    chooser, consumer, entry = functions
    (work / f"{module}.ebi").write_text(source)
    core = run(EBI, "verify", f"{module}.ebi", "--model", "--entry", entry,
               "--dump-core", "--dump-runtime", "--emit-rocq", "Model.v").stdout
    model = (work / "Model.v").read_text()
    assert core.splitlines()[0] == str(expected), core
    goals = evidence(core, model)
    names = dict(re.findall(rf"^  rocq verified total {module}:(\w+)/\d+ by (\w+)$", core, re.M))
    assert names.keys() == set(functions), names
    family, selected = names[chooser], names[consumer]
    assert f"match tag as index return {family} index with" in model
    typed, runtime = core.split("runtime-core entry=")
    assert f"function {module}:{chooser}/1" not in runtime
    assert f"function {module}:{consumer}/1" in runtime

    # Both the selected type and the actual call must use the same atom.
    calls = re.findall(rf" {consumer} value=(\d+) -> {module}:{consumer}/1 .*\n"
                       r"  .* (\w+) value=(\d+) :: ", typed)
    assert calls and len(calls) == model.count("let selected_"), calls
    labels = list(values)
    for call, label, arg in calls:
        assert f" := {injection(labels, label)} in" in model
        assert f"let selected_{call} : {family} tag_{arg} := {selected} tag_{arg} in" in model
        assert re.search(rf"let tag_{arg} : .* := {re.escape(injection(labels, label))} in", model)

    # Ask the kernel to observe every branch, including binary literals that
    # the numeric entry never selects. Project bytes without comparing proofs.
    checks = []
    for label, value in values.items():
        arg = injection(labels, label)
        term = f"({selected} {arg})"
        if isinstance(value, bytes):
            term = f"(List.map (@proj1_sig nat (fun b => b < 256)) {term})"
            result = "(@nil nat)"
            for byte in reversed(value):
                result = f"(cons {byte} {result})"
        else:
            result = str(value)
        checks.append(f"Goal {term} = {result}. reflexivity. Qed.")
    (work / "Observe.v").write_text(model + "\n".join(checks) + "\n")
    run(ROCQ, "compile", "-q", "Observe.v")
    return typed, model, names, goals


def positive():
    _, model, _, goals = verify("payload", PAYLOAD, ("payload", "initial", "main"),
                                1, {"text": b"", "count": 0})
    assert not goals and re.search(r"\(ebi_add selected_\d+ 1\)", model)

    # Replacing only the unused binary result must invalidate the consumer.
    empty = "(@nil {byte : nat | byte < 256})"
    assert model.count(empty) == 1
    (work / "Wrong.v").write_text(model.replace(empty, "0"))
    err = run(ROCQ, "compile", "-q", "Wrong.v", reject=True).stderr
    assert "Error:" in err and "expected" in err, err

    core, model, names, goals = verify("payload_choices", CHOICES, ("kind", "seed", "observe"),
                                       40, {"small": 2, "bytes": bytes([0, 8, 255]), "large": 22})
    assert list(goals.values()) == [names["seed"]] * 3 + [names["observe"]], goals
    for site, formula in (("12:18", "0 < ebi:add(1, 1)"), ("13:19", "2 <= 9"),
                          ("13:32", "0 < 3"), ("17:46", "0 < value#")):
        assert re.search(rf"goal #\d+ payload_choices.ebi:{site} .* {re.escape(formula)}", core)
    for term in ("ebi_div 5 (ebi_add 1 1)", "ebi_index_sub 9 2", "ebi_rem 7 3", "ebi_mul"):
        assert term in model, term
    divisor = re.search(r"0 < value#(\d+)", core)[1]
    assert f"(0 < selected_{divisor})" in model and f"ebi_div 18 selected_{divisor}" in model


def negative():
    for old, new, position, reason in (
        ("initial(text) -> <<>>", "initial(text) -> 0", "10:18", "type mismatch"),
        ("initial(count) -> 0", "initial(count) -> <<>>", "11:19", "type mismatch"),
        ("initial(count) + 1", "initial(text) + 1", "14:11", "type mismatch"),
        ("initial(count) + 1", "initial(unknown) + 1", "14:19", "type mismatch"),
        ("initial(text) -> <<>>;", "", "11:1", "E_COVERAGE"),
        # The selector itself has a closed, non-dependent input. Its hole
        # is diagnosed by the pattern checker before emitting a proof.
        ("payload(text) -> ebi:binary();", "", "7:1",
         "E_NON_EXHAUSTIVE: non-exhaustive patterns in payload:payload/1, uncovered input {text}"),
        ("initial(count) + 1", "12 div initial(count)", "14:14", "E_DIV_ZERO"),
        ("initial(count) -> 0", "initial(count) -> 0 - 1", "11:21", "E_NAT_SUB"),
        ("initial(text) -> <<>>", "initial(text) -> <<255:4>>", "10:20", "E_ROCQ_UNSUPPORTED"),
        ("initial(text) -> <<>>", "initial(text) -> <<256>>", "10:20", "E_ROCQ_UNSUPPORTED"),
    ):
        assert PAYLOAD.count(old) == 1
        (work / "payload.ebi").write_text(PAYLOAD.replace(old, new))
        result = run(EBI, "verify", "payload.ebi", "--model", "--dump-core", reject=True)
        assert f"payload.ebi:{position}: error: {reason}" in result.stderr, result.stderr
        assert "rocq verified" not in result.stdout and not re.match(r"\d+\n", result.stdout)

    # Equal cardinality alone cannot make two atom domains interchangeable.
    changed = PAYLOAD.replace("val(K, text", "val(K, word").replace("initial(text)", "initial(word)")
    (work / "payload.ebi").write_text(changed)
    err = run(EBI, "verify", "payload.ebi", reject=True).stderr
    assert "payload.ebi:9:15: error: E_ROCQ_UNSUPPORTED" in err and "different domains" in err

    # A failing arithmetic premise in an unused arm must still be checked.
    changed = CHOICES.replace("5 div (1 + 1)", "5 div 0")
    changed = changed.replace(" + seed(small) * (18 div seed(small))", "")
    (work / "payload_choices.ebi").write_text(changed)
    err = run(EBI, "verify", "payload_choices.ebi", "--model", "--entry", "observe",
              reject=True).stderr
    assert "payload_choices.ebi:12:18: error: E_DIV_ZERO" in err, err


with TemporaryDirectory(prefix="ebi-payload-") as temp:
    work = Path(temp)
    negative()
    positive()
