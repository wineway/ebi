"""Follow dependent tuple fields through aliases, patterns and control flow."""
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from repair.check import evidence

EBI = Path(sys.argv[1]).resolve()
HEADER = """-module(projected).
-type choice(N,M) :: {ok,ebi:fin(N)} | {err,ebi:fin(M)}.
-spec take(ebi:nat(N),ebi:nat(M),choice(N,M)) -> ok.
take(_,_,_) -> ok.
"""
PROOF = """-module(projected).
-total([same/3]).
-spec same(ebi:nat(X),ebi:nat(Y),ebi:eq(X,Y)) -> ebi:nat().
same(A,_,_) -> A.
-spec probe(ebi:nat(N)) -> ebi:nat().
"""


def invoke(files, *, check_cache, error=None):
    first = None
    for options in ([(), ("--no-normalization-cache",)] if check_cache else [()]):
        path = root / "Model.v"
        path.unlink(missing_ok=True)
        proc = subprocess.run([EBI, "verify", *files, "--dump-core", "--emit-rocq", path,
                               *options], cwd=root, capture_output=True, text=True,
                              timeout=50 if error else 300)
        model = path.read_text() if path.is_file() else ""
        if proc.returncode != int(bool(error)) or error and not re.search(
                rf"projected\.ebi:\d+:\d+: error: {error}", proc.stderr):
            raise AssertionError(f"{files}: expected {error or 'success'}\n"
                                 f"{proc.stdout[:1900]}\n{proc.stderr[:900]}")
        if first is not None:
            assert model == first, f"{files}: cache changed proof source"
        first = model
        if not error:
            evidence(proc.stdout, model)
    return proc.stdout + proc.stderr


def verify(label, source, error=None, *, expect=(), check_cache=False):
    if error:
        (root / "projected.ebi").write_text(source)
        output = invoke(["projected.ebi"], error=error, check_cache=check_cache)
        for item in expect:
            assert item in output, (label, item, output[:1800])
        print("PASS", label)
    else:
        # One kernel audit can cover several independent modules. Check every
        # successful source with and without the normalization cache.
        name = f"projected_{len(valid)}"
        (root / f"{name}.ebi").write_text(source.replace("-module(projected).", f"-module({name})."))
        valid[name] = label, expect


with TemporaryDirectory(prefix="ebi-fin-projections-") as work:
    root = Path(work)
    valid = {}
    for label, expr in {
        "direct return": "{ok,N}",
        "bound return": "X={ok,N}, X",
        "forwarded return": "X={ok,N}, Alias=X, Alias",
        "nested return": "Outer={outer,{ok,N}}, element(2,Outer)",
        "aliased pattern": "Outer={outer,{err,M}}, {_,Inner}=Outer, Inner",
    }.items():
        verify(label, HEADER + f"""-spec probe(ebi:nat(N),ebi:nat(M)) -> choice(N,M).
probe(N,M) -> {expr}.
""", "E_INDEX_EVIDENCE", check_cache=label == "forwarded return")
    for label, expr in {
        "direct argument": "take(N,M,{ok,N})",
        "aliased argument": "X={err,M}, Alias=X, take(N,M,Alias)",
        "branch result": "X=case F of true -> {ok,N}; false -> {err,0} end, take(N,M,X)",
        "branch bindings": "case F of true -> X={ok,N}; false -> X={err,0} end, take(N,M,X)",
        "guarded sibling": "X=if N<M -> {ok,N}; true -> {err,M} end, take(N,M,X)",
    }.items():
        verify(label, HEADER + f"""-spec probe(ebi:nat(N),ebi:nat(M),boolean()) -> ok.
probe(N,M,F) -> {expr}.
""", "E_INDEX_EVIDENCE")
    verify("cannot infer an opaque field", HEADER + """-spec probe(ebi:nat(N),ebi:nat(M),{ok,ebi:nat()}) -> ok.
probe(N,M,X) -> take(N,M,X).
""", "E_INDEX_EVIDENCE", expect=("tuple field 2",))
    verify("empty literal bound reports the selected field", HEADER + """-spec probe() -> ok.
probe() -> take(0,0,{ok,0}).
""", "E_INDEX_EVIDENCE", expect=("projected.ebi:6:25", "0 < 0"))
    verify("a literal alternative sharing the tag", """-module(projected).
-spec take({ok,ebi:fin(2)} | {ok,2}) -> ok.
take(_) -> ok.
-spec probe() -> ok.
probe() -> take({ok,2}).
""")
    later = HEADER + """-spec later(ebi:nat(N),ebi:nat(M),ebi:nat(I),boolean()) -> ok.
later(N,M,I,F) ->
    T=case F of true -> {ok,I}; false -> {err,I} end,
    if I<N, I<M -> take(N,M,T); true -> ok end.
"""
    verify("guard after a join", later, expect=("I < N", "I < M"))
    verify("guard must cover every incoming arm", later.replace("I<N, I<M", "I<N"),
           "E_INDEX_EVIDENCE", expect=("I < M",))
    for name, kind, value in [
        ("list", "[ebi:fin(N)]", "[0,N]"),
        ("vector", "ebi:vec(1,ebi:fin(N))", "[N]"),
        ("map", "#{key := ebi:fin(N)}", "#{key => N}"),
    ]:
        container = HEADER.replace("{ok,ebi:fin(N)}", "{ok," + kind + "}")
        verify(name + " in a bound tuple", container + f"""-spec probe(ebi:nat(N),ebi:nat(M)) -> choice(N,M).
probe(N,_) -> X={{ok,{value}}}, X.
""", "E_INDEX_EVIDENCE", expect=("N < N",))
        verify(name + " aliased argument", container + f"""-spec probe(ebi:nat(N),ebi:nat(M)) -> ok.
probe(N,M) -> Y={value}, X={{ok,Y}}, take(N,M,X).
""", "E_INDEX_EVIDENCE", expect=("N < N",))
        verify(name + " standalone", f"""-module(projected).
-spec probe(ebi:nat(N)) -> {kind}.
probe(N) -> X={value}, X.
""", "E_INDEX_EVIDENCE", expect=("N < N",))
    verify("per-element evidence", """-module(projected).
-spec guarded(ebi:nat(N),ebi:nat(I),boolean()) -> [ebi:fin(N)].
guarded(N,I,F) ->
    P=case F of true -> [I]; false -> [] end,
    if I<N -> P; true -> [] end.
-spec pass(ebi:nat(N),[ebi:fin(N)]) -> [ebi:fin(N)].
pass(_,Xs) -> Xs.
-spec widen(ebi:nat(N),[ebi:fin(N)]) -> [ebi:fin(ebi:succ(N))].
widen(_,Xs) -> Xs.
-spec literal(ebi:nat(N)) -> ebi:vec(2,ebi:fin(ebi:succ(N))).
literal(N) -> Tail=[0], [N|Tail].
-spec wrapped(ebi:nat(N)) -> {ok,ebi:vec(1,ebi:fin(ebi:succ(N)))} | err.
wrapped(N) -> Y=[N], X={ok,Y}, X.
-spec nested(ebi:nat(N)) -> #{key := [ebi:fin(ebi:succ(N))]}.
nested(N) -> L=[N], #{key => L}.
""", expect=("I < N",))
    verify("opaque items have no proven bound", """-module(projected).
-spec items(ebi:nat(N),[ebi:nat()]) -> [ebi:fin(N)].
items(_,Xs) -> Xs.
""", "E_INDEX_EVIDENCE")
    verify("computed key can shadow an earlier value", """-module(projected).
-spec probe(ebi:nat(N),atom()) -> #{key := ebi:fin(N)}.
probe(N,K) -> #{key => 0,K => N}.
""", "E_INDEX_EVIDENCE", expect=("N < N",))
    verify("every possible last map value is bounded", """-module(projected).
-spec probe(ebi:nat(N),atom()) -> #{key := ebi:fin(ebi:succ(N))}.
probe(N,K) -> #{key => 0,K => N}.
-spec overwritten(ebi:nat(N),atom()) -> #{key := ebi:fin(1)}.
overwritten(N,K) -> #{key => N,K => N,key => 0}.
""")
    wrappers = HEADER + """-spec pack(A) -> {ok,A}.
pack(X) -> {ok,X}.
-spec repack({A}) -> {ok,A}.
repack({X}) -> {ok,X}.
-spec peel({outer,A}) -> A.
peel({_,X}) -> X.
"""
    verify("checked aggregate projections", wrappers + """-spec probe(ebi:nat(N),ebi:nat(M)) -> ok.
probe(N,M) ->
    take(N+1,M,pack(N)),
    take(N+1,M,repack({N})),
    take(N+1,M,peel({outer,{ok,N}})),
    P=#{k=>{ok,N}}, #{k:=X}=P, take(N+1,M,X),
    take(N+1,M,map_get(k,P)),
    L=[{err,M},{ok,N}], [_,Y]=L, take(N+1,M,Y),
    take(N+1,M,hd(tl(L))).
""")
    verify("a forwarded field retains its own bound", wrappers + """-spec probe(ebi:nat(N),ebi:nat(M)) -> ok.
probe(N,M) -> take(N,M,repack({N})).
""", "E_INDEX_EVIDENCE", expect=("N < N",))
    (root / "ext.hrl").write_text("-spec ext:pos() -> 0.\n")
    guarded = HEADER.replace("-module(projected).", '-module(projected).\n-include("ext.hrl").')
    verify("a later guard narrows the same field", guarded + """
-spec pass(A) -> A.
pass(X) -> X.
-spec probe(ebi:nat(N),ebi:nat(M)) -> ok.
probe(N,M) ->
    X={ok,ext:pos()}, Y=element(2,X),
    if is_integer(Y),Y>=0,Y<N -> take(N,M,X); true -> ok end,
    Wrapped=pass({ok,N}), take(N+1,M,Wrapped).
-spec before(ebi:nat(N),ebi:nat(M),integer()) -> ok.
before(N,M,I) ->
    X={ok,I}, if I>=0,I<N -> take(N,M,X); true -> ok end.
""")
    verify("other evaluation cannot justify a tuple", guarded + """
-spec probe(ebi:nat(N),ebi:nat(M)) -> ok.
probe(N,M) ->
    X={ok,ext:pos()}, Y=ext:pos(),
    if is_integer(Y),Y>=0,Y<N -> take(N,M,X); true -> ok end.
""", "E_UNTRUSTED_FACT")
    verify("evidence on each path", HEADER + """-spec provided(ebi:nat(N),ebi:nat(M),choice(N,M)) -> choice(N,M).
provided(_,_,X) -> X.
-spec known({ok,0}) -> ok.
known(X) -> take(1,0,X).
-spec widen(ebi:nat(N), {ok,ebi:fin(N)}) -> ok.
widen(N,X) -> take(N+1,0,X).
-spec give(ebi:nat(N),ebi:nat(M),boolean()) -> choice(ebi:succ(N),ebi:succ(M)).
give(N,M,F) ->
    case F of true -> X={ok,N}; false -> X={err,M} end,
    Y=X, Y.
-spec give2(ebi:nat(N),ebi:nat(M),boolean()) -> choice(ebi:succ(N),ebi:succ(M)).
give2(N,M,F) ->
    X=case F of true -> {ok,N}; false -> {err,M} end, X.
-spec choose(ebi:nat(N),ebi:nat(M),ebi:nat(I)) -> ok.
choose(N,M,I) ->
    X=if I<N -> {ok,I}; I<M -> {err,I}; true -> error(out_of_bounds) end,
    take(N,M,X).
""", expect=("I < N", "I < M"))
    for label, extract in {
        "match": "X={ok,0+N}, {ok,Y}=X, same(Y,N,ebi:refl())",
        "alias element": "X={ok,0+N}, T=X, same(element(2,T),N,ebi:refl())",
        "nested element": "X={{0+N}}, same(element(1,element(1,X)),N,ebi:refl())",
        "case match": "X={ok,0+N}, case X of {ok,Y} -> same(Y,N,ebi:refl()) end",
        "list pattern": "X=[0+N], [Y]=X, same(Y,N,ebi:refl())",
        "map field": "X=#{n=>0+N}, same(map_get(n,X),N,ebi:refl())",
    }.items():
        verify("original addition via " + label, PROOF + f"probe(N) -> {extract}.\n",
               "E_REFL", expect=("ebi:add(0, ",), check_cache=label == "match")
    verify("right zero and automation", PROOF + """probe(N) ->
    X={ok,N+0}, {ok,Y}=X,
    same(Y,N,ebi:refl()),
    T={ok,0+N}, same(element(2,T),N,ebi:auto()).
""", expect=("ebi:add(0, ",))
    branch = PROOF.replace("probe(ebi:nat(N))", "probe(ebi:nat(N),boolean())")
    verify("identical source after case", branch + """probe(N,F) ->
    X=case F of true -> {ok,N+0}; false -> {ok,N+0} end,
    same(element(2,X),N,ebi:refl()).
""", expect=("ebi:add(N, 0)",))
    verify("identical source in branch bindings", branch + """probe(N,F) ->
    case F of true -> X={ok,0+N}; false -> X={ok,0+N} end,
    {ok,Y}=X, same(Y,N,ebi:refl()).
""", "E_REFL", expect=("ebi:add(0, ",))
    verify("do not borrow the first branch", branch + """probe(N,F) ->
    case F of true -> X={ok,N+0}; false -> X={ok,0+N} end,
    {ok,Y}=X, same(Y,N,ebi:refl()).
""", "E_REFL")
    check_length = PROOF.replace("probe(ebi:nat(N))", "probe(ebi:vec(N,integer()))")
    verify("length of a projected field", check_length + """probe(Xs) ->
    Y={ok,[] ++ Xs},
    same(length(element(2,Y)),length(Xs),ebi:refl()).
""", "E_REFL", expect=("ebi:add(0, ",))

    output = invoke([f"{name}.ebi" for name in valid], check_cache=True)
    for name, (label, expect) in valid.items():
        goals = [line for line in output.splitlines() if f"{name}:" in line and "goal #" in line]
        for item in expect:
            assert any(item in line for line in goals), (label, item, goals)
        print("PASS", label)
