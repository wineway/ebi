"""U05. Versioned source terms retain the evidence of the corresponding fresh names."""

from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


EBI = Path(sys.argv[1]).resolve()


def invoke(source, uncached=False, error=None, model=None):
    (work / "versions.ebi").write_text("-module(versions).\n" + source)
    command = [EBI, "verify", "versions.ebi", "--dump-core", "--emit-rocq", "Result.v"]
    if model is not None:
        command.append("--model")
    if uncached:
        command.append("--no-normalization-cache")
    result = subprocess.run(command, cwd=work, capture_output=True, text=True, timeout=300)
    log = result.stdout + result.stderr
    if (result.returncode != int(error is not None)
            or any(marker in log for marker in ("Sanitizer", "internal error", "runtime error:",
                                                  "terminate called"))):
        raise AssertionError((command, result.returncode, log[-2000:]))
    if error:
        assert error in result.stderr and "verified with " not in result.stdout, log
        return log
    if model is not None:
        assert result.stdout.splitlines()[0] == str(model), log
        assert "rocq verified goal #" in log, log
        return log
    assert "verified with Rocq " in result.stdout, log
    terms = re.findall(r"^  goal #\d+ \S+ versions:(\w+)/1 (.*?) value=", log, re.MULTILINE)
    return terms, (work / "Result.v").read_bytes()


def positive(versioned):
    spec = {
        "bump": ("ebi:add(N,1)", "X := X+1, X", "X1 = X+1, X1"),
        "twice": ("ebi:add(ebi:add(N,1),2)", "X := X+1, X := X+2, X",
                  "X1 = X+1, X2 = X1+2, X2"),
        "save": ("N", "P = {X,X+1}, X := X+1, element(1,P)",
                 "P = {X,X+1}, X1 = X+1, element(1,P)"),
        "pair": ("ebi:add(N,3)", "X := {X+3,X}, element(1,X)",
                 "X1 = {X+3,X}, element(1,X1)"),
        "zero": ("N", "X := 0+X, X", "X1 = 0+X, X1"),
        "branch": ("ebi:add(N,1)", "maybe {ok,V} ?= {ok,X}, X := V+1, X end",
                   "maybe {ok,V} ?= {ok,X}, X1 = V+1, X1 end"),
        "choose": ("N", "maybe 0 ?= X, X := X+0, X end",
                   "maybe 0 ?= X, X1 = X+0, X1 end"),
        "later": ("N", "Y = maybe 0 ?= X, X := X+0, X end, Y",
                  "Y = maybe 0 ?= X, X1 = X+0, X1 end, Y"),
        "outer": ("N", "maybe 0 ?= X, X := X+1, X end, X",
                  "maybe 0 ?= X, X1 = X+1, X1 end, X"),
    }
    names = ",".join(f"{name}/1" for name in spec)
    source = f"-export([{names},front/1]).\n"
    for name, (ty, update, explicit) in spec.items():
        source += f"-spec {name}(ebi:nat(N)) -> ebi:nat({ty}).\n"
        source += f"{name}(X) -> {update if versioned else explicit}.\n"
    source += "-spec front(ebi:vec(N,integer())) -> ebi:vec(ebi:add(N,1),integer()).\n"
    source += ("front(X) -> X := [42|X], X.\n" if versioned else
               "front(X) -> X1 = [42|X], X1.\n")
    return source


def definitions():
    src = (Path(__file__).parent / "heap_updates/version_proof.ebi").read_text()
    invoke(src.split("\n", 1)[1], model=42)
    # Require the same source site on both sides. An error on only the
    # success arm is at its result, a bad miss is at the ?= itself.
    for body, expected, column, error in (
        ("maybe 0 ?= X, X := X+1, X end", "N", 33, "E_INDEX_EVIDENCE"),
        ("maybe 0 ?= X, X := X+1, X end", "ebi:add(N,1)", 17, "E_INDEX_EVIDENCE"),
        ("maybe {ok,_} ?= {ok,1 div X}, X end", "N", 31, "E_DIV_ZERO"),
    ):
        src = (f"-export([f/1]).\n-total([f/1]).\n-spec f(ebi:nat(N)) -> ebi:nat({expected}).\n"
               f"f(X) -> {body}.\n")
        log = invoke(src, error=error)
        assert f"versions.ebi:5:{column}: error: {error}" in log, log
    print("PASS verified definitions, nested matches, final subject and branch diagnostics")


def check():
    original = positive(True)
    terms, model = invoke(original)
    assert terms == invoke(positive(False), uncached=True)[0], terms
    assert set(name for name, _ in terms) == {
        "bump", "twice", "save", "pair", "zero", "branch", "choose", "later", "outer", "front"
    }, terms
    assert any(rhs.endswith("N = ebi:add(0, N)") for name, rhs in terms if name == "zero"), terms
    for name in ("choose", "later"):
        assert {goal.split("()) ")[-1] for fn, goal in terms if fn == name} == {
            "N = ebi:add(N, 0)", "N = N"
        }, terms
    assert (terms, model) == invoke(original, uncached=True)
    for body in ("X := X+1, X", "maybe 0 ?= X, X := X+1, X end",
                 "X := X+1, maybe 0 ?= X, X := 0, X end"):
        src = f"-export([stale/1]).\n-spec stale(ebi:nat(N)) -> ebi:nat(N).\nstale(X) -> {body}.\n"
        log = invoke(src, error="E_INDEX_EVIDENCE")
        assert "N = ebi:add(N, 1)" in log, log
    source = """
        -export([wrong/1]).
        -total([same/3]).
        -spec same(ebi:nat(X),ebi:nat(Y),ebi:eq(X,Y)) -> ebi:nat().
        same(X,_,_) -> X.
        -spec wrong(ebi:nat(N)) -> ebi:nat().
        wrong(X) -> Before = X, X := 0+X, same(X,Before,ebi:refl()).
    """
    for uncached in (True, False):
        assert "ebi:add(0, N)" in invoke(source, uncached, error="E_REFL")
    print("PASS version values, lengths, aggregate projections, scoped returns and raw proof terms")


with TemporaryDirectory(prefix="ebi-version-") as directory:
    work = Path(directory)
    check()
    definitions()
