"""Evidence must belong to the same evaluation and immutable projection."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from frontend_cases import proof_enabled

EBI = str(Path(sys.argv[1]).resolve())
HEADER = """-spec ext:pos() -> 0.
-spec ext:pair() -> {0, 0}.
-spec ext:items() -> [0].
-spec ext:empty() -> [].
-spec ext:row() -> #{i := 0, j := 0}.
"""
PREFIX = """-module(origin).
-include("ext.hrl").
-export([main/0]).
-total([index/2]).
-spec index(ebi:vec(N, A), ebi:fin(N)) -> A.
index([X|_], 0) -> X;
index([_|Xs], I) when I > 0 -> index(Xs, I - 1).
"""
WRAP = """-spec get_pos() -> 0.
get_pos() -> ext:pos().
-spec relay() -> 0.
relay() -> get_pos().
-spec keep(A) -> A.
keep(X) -> X.
-spec make_pair() -> {0,0}.
make_pair() -> {0, relay()}.
"""
FORWARD = WRAP + """-spec relay_arg(A) -> A.
relay_arg(X) -> Y = X, keep(Y).
-spec pack(A) -> {A}.
pack(X) -> {relay_arg(X)}.
-spec first({A,B}) -> A.
first({X,_}) -> X.
-spec field(A) -> #{i := A}.
field(X) -> #{i => X}.
-spec one(A) -> [A].
one(X) -> [X].
"""

# The guarded recursive implementation above cannot be translated yet.
# Isolate the same source evidence at a checked sink with the identical
# vector/finite-index domain and a trivial return. Keep header line numbers
# stable for the source-of-wrapper regression.
SINK = """-module(origin).
-include("ext.hrl").



-spec index(ebi:vec(N, A), ebi:fin(N)) -> ok.
index(_,_) -> ok.
"""
pending = {}


def probe(label, body, *, reject=False, decls=WRAP, result="atom()", check=None, flags=()):
    if not proof_enabled() and label in {"external list length", "missing upper bound",
                                       "map shadowed field", "unrelated list bound"}:
        return
    if not reject and "index(" in body:
        pending.setdefault(flags, []).append((label, body, result))
        return
    header = SINK
    source = f"{header}{decls}-spec main() -> {result}.\nmain() -> {body}.\n"
    (root / "origin.ebi").write_text(source)
    run = subprocess.run([EBI, "verify", "origin.ebi", "--dump-core", *flags], cwd=root,
                         capture_output=True, text=True, timeout=300)
    if reject:
        use_line = source.count("\n")
        if run.returncode != 1 or not re.search(
                rf"origin\.ebi:{use_line}:\d+: .*E_(UNTRUSTED_FACT|INDEX_EVIDENCE)",
                run.stderr):
            raise AssertionError(f"{label}: expected source-located rejection\n{source}{run.stderr}")
        if check and check not in run.stderr:
            raise AssertionError(f"{label}: missing {check!r} in {run.stderr}")
    else:
        if run.returncode or (check and check not in run.stdout):
            raise AssertionError(f"{label}: {source}{run.stdout}{run.stderr}")
    print("PASS", label)


with tempfile.TemporaryDirectory(prefix="ebi-origins-") as tmp:
    root = Path(tmp)
    (root / "ext.hrl").write_text(HEADER)

    # A precise compatibility hint remains usable at an ordinary wrapper.
    probe("ordinary wrapper", "relay()", result="0", check="external=value")
    for label, expr in {
        "variable alias": "X = ext:pos(), Y = X, index([ok], Y)",
        "two wrappers": "index([ok], relay())",
        "polymorphic identity": "index([ok], keep(ext:pos()))",
        "tuple constructor": "{X,Y} = {0,ext:pos()}, index([ok], Y)",
        "wrapped projection": "index([ok], element(2, make_pair()))",
        "external projection": "index([ok], element(2, ext:pair()))",
        "external map pattern": "#{i := I} = ext:row(), index([ok], I)",
        "external list pattern": "[I|_] = ext:items(), index([ok], I)",
        "external list length": "index([ok], length(ext:empty()))",
        "unverified arithmetic": "index([ok], ext:pos() + 0)",
        "non-exhaustive patterns": "case ext:pos() of 0 -> ok end",
        "indirect call": "F = fun relay/0, index([ok], F())",
        "lambda": "F = fun() -> ext:pos() end, index([ok], F())",
        "unverified list": "index(ext:items(), 0)",
        "branch result": "I = case ext:pos() of 0 -> 0; X -> X end, index([ok], I)",
        "branch joins": "case ext:pos() of 0 -> I = 0; X -> I = X end, index([ok], I)",
        "missing type guard": "case ext:pos() of I when I >= 0, I < 1 -> index([ok], I); _ -> bad end",
        "loose equality": "case ext:pos() of I when I == 0 -> index([ok], I); _ -> bad end",
        "other wrapper evaluation": "case relay() of I when I =:= 0 -> index([ok], relay()); _ -> bad end",
        "other tuple field": "case ext:pair() of {I,J} when I =:= 0 -> index([ok], J); _ -> bad end",
        "other map field": "case ext:row() of #{i := I,j := J} when I =:= 0 -> index([ok], J); _ -> bad end",
        "other projected value": "T = ext:pair(), case element(1,T) of I when I =:= 0 -> index([ok], element(2,T)); _ -> bad end",
        "missing upper bound": "case ext:pos() of I when is_integer(I), I >= 0 -> index([ok], I); _ -> bad end",
        "guard expired after join": "X=ext:pos(), Y=X, if Y =:= 0 -> ok; true -> bad end, index([ok],X)",
        "map shadowed field": "X=ext:pos(), M=#{i=>X, i=>2}, if X=:=0 -> index([ok],map_get(i,M)); true -> bad end",
        "map potentially shadowed field": "X=ext:pos(), Y=ext:pos(), M=#{i=>X, Y=>2}, if X=:=0 -> index([ok],map_get(i,M)); true -> bad end",
    }.items():
        probe(label, expr, reject=True)

    probe("source of wrapper", "index([ok], relay())", reject=True, check="origin.ebi:9:")
    probe("ordinary arithmetic", "ext:pos() + 1", result="integer()")
    probe("dynamic list bound",
          "X=ext:pos(), Y=ext:items(), if is_list(Y), is_integer(X), X>=0, X<length(Y) -> index(Y,X); true -> bad end",
          result="term()")
    probe("unrelated list bound",
          "X=ext:empty(), Y=ext:empty(), if is_list(X), length(X)=:=1, is_list(Y) -> index(Y,0); true -> bad end",
          result="term()", reject=True)
    for label, expr in {
        "guarded alias": "X = ext:pos(), Y = X, case Y of I when is_integer(I), I >= 0, I < 1 -> index([ok], X); _ -> bad end",
        "guarded wrapper": "case relay() of I when I =:= 0 -> index([ok], I); _ -> bad end",
        "guarded projection": "T = ext:pair(), case T of {I,_} when I =:= 0 -> index([ok], element(1,T)); _ -> bad end",
        "guarded map projection": "T = ext:row(), case T of #{i := I} when I =:= 0 -> index([ok], map_get(i,T)); _ -> bad end",
        "known sibling": "index([ok], element(1, make_pair()))",
        "known map sibling": "T=#{i=>ext:pos(),j=>0}, index([ok],map_get(j,T))",
        "guarded list projection": "L=ext:items(), [H|_]=L, if H=:=0 -> index([ok],hd(L)); true -> bad end",
        "same length projection": "X=ext:items(), if length(X) =:= 0 -> index([ok], length(X)); true -> bad end",
        "successful match": "I = ext:pos(), 0 = I, index([ok], I)",
        "fallback preserved": "case ext:pos() of 0 -> ok; _ -> bad end",
        "two possible indices": "case ext:pos() of I when is_integer(I), I >= 0, I < 2 -> index([ok,b], I); _ -> bad end",
        "upper before lower": "X=ext:pos(), if is_integer(X), X<2, X>=0 -> index([ok,b], X); true -> bad end",
        "unrelated side effect": "ext:pos(), index([ok], 0)",
    }.items():
        probe(label, expr)

    for flags in [(), ("--no-partial-specialization",)]:
        probe("forwarded alias", "X=ext:pos(), {Y}=pack(X), if Y=:=0 -> index([ok],X); true -> bad end",
              decls=FORWARD, flags=flags)
        probe("forwarding a fresh evaluation",
              "X=ext:pos(), {Y}=pack(X), if Y=:=0 -> index([ok],relay_arg(ext:pos())); true -> bad end",
              decls=FORWARD, flags=flags, reject=True)
    for label, operation in [
        ("forwarded tuple field", "first({X,ext:pos()})"),
        ("forwarded map field", "map_get(i,field(X))"),
        ("forwarded list head", "hd(one(X))"),
    ]:
        probe(label, f"X=ext:pos(), Y={operation}, if Y=:=0 -> index([ok],X); true -> bad end",
              decls=FORWARD)
    probe("independent forwarded tuple field",
          "X=ext:pos(), Y=first({ext:pos(),X}), if Y=:=0 -> index([ok],X); true -> bad end",
          decls=FORWARD, reject=True)
    for label, declaration, operation in [
        ("conditional forwarder", """-spec choose(boolean(),A,A) -> A.
choose(UseX,X,Y) -> case UseX of true -> X; false -> Y end.
""", "Y=choose(X=:=0,X,ext:pos())"),
        ("shadowed forwarded key", """-spec shadow(A,A) -> #{i:=A}.
shadow(X,Y) -> #{i=>X,i=>Y}.
""", "Y=map_get(i,shadow(X,ext:pos()))"),
        ("independent forwarded list element", """-spec values(A,A) -> [A].
values(X,Y) -> [X,Y].
""", "Y=hd(tl(values(X,ext:pos())))"),
        ("independent nested forwarders", """-spec duo(A,A) -> {{A},{A}}.
duo(X,Y) -> {pack(X),pack(Y)}.
""", "{_,{Y}}=duo(X,ext:pos())"),
    ]:
        probe(label, f"X=ext:pos(), {operation}, if Y=:=0 -> index([ok],X); true -> bad end",
              decls=FORWARD + declaration, reject=True)

    # Using a projected alias for the guard must discharge the obligation
    # on the original field. The other branch remains observable.
    (root / "ext.hrl").write_text(HEADER + "-spec ext:entry(0..1) -> {ok,0}.\n")
    read_index = """
-spec read_index(0..1) -> atom().
read_index(N) ->
    Pair = ext:entry(N),
    {ok,I} = Pair,
    {Alias} = pack(I),
    if is_integer(Alias), Alias >= 0, Alias < 1 -> index([ok], element(2,Pair));
       true -> bad_index
    end.
"""
    (root / "origin.ebi").write_text(PREFIX + FORWARD + read_index + """
-spec main() -> {atom(), atom()}.
main() -> {read_index(0), read_index(1)}.
""")
    missing = str(root / "absent")
    run = subprocess.run([EBI, "check", "origin.ebi"], cwd=root, text=True,
                         env={**os.environ, "EBI_ROCQ": missing, "EBI_ROCQCHK": missing},
                         capture_output=True, timeout=45)
    assert run.returncode == 1 and "E_ROCQ_TOOL:" in run.stderr and missing in run.stderr, run
    print("PASS guarded total recursion requires the proof tools")

    if proof_enabled():
        result = subprocess.run([EBI, "verify", "origin.ebi", "--dump-core", "--dump-runtime"],
                                cwd=root, text=True, capture_output=True, timeout=300)
        assert result.returncode == 0, result.stdout + result.stderr
        core, runtime = result.stdout.split("runtime-core entry=", 1)
        assert "rocq verified total origin:index/2" in core and "origin:read_index/1" in core, core
        assert "atom bad_index" in runtime, runtime
        print("PASS guarded total recursion with a projected alias")
        checked = 0
        for flags, cases in pending.items():
            # One verification unit per specialization mode amortizes kernel
            # startup while retaining a unique declaration for each usage.
            blocks = [SINK, FORWARD, read_index]
            for i, (_, body, result) in enumerate(cases):
                blocks.append(f"-spec use{i}() -> {result}.\nuse{i}() -> {body}.\n")
            (root / "origin.ebi").write_text("".join(blocks))
            proof = subprocess.run([EBI, "verify", "origin.ebi", "--dump-core", "--dump-runtime",
                                    *flags], cwd=root, text=True, capture_output=True, timeout=300)
            assert proof.returncode == 0, proof.stdout + proof.stderr
            core, runtime = proof.stdout.split("runtime-core entry=", 1)
            assert "rocq verified goal #" in core
            assert "origin:read_index/1" in core and "atom bad_index" in runtime, runtime
            for i, (label, _, _) in enumerate(cases):
                name = f"origin:use{i}/0"
                assert f"function {name} " in runtime, name
                assert re.search(r"^  goal #\d+ .* " + name + r" ", core, re.M), name
                checked += 1
                print("PASS", label, *flags)
        print(f"PASS {checked} guarded origin checks in {len(pending)} Rocq batches")
