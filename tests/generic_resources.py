#!/usr/bin/env python3
"""B05. Check resource handoff in concrete generic instances and imported contracts."""
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import call_targets, runtime_function

EBI = Path(sys.argv[1]).resolve()
GENERIC = """-spec id(A) -> A.
id(X) -> X.
-spec duplicate(A) -> {A, A} when A :: ebi:copy().
duplicate(X) -> {X, X}.
-spec discard(_A) -> ok.
discard(_) -> ok.
-spec discard_owned(unique(_A)) -> ok.
discard_owned(_) -> ok.
-spec pass_owned(unique(A)) -> A.
pass_owned(X) -> X.
-spec release(unique(A)) -> ok when A :: ebi:drop().
release(X) -> discard_owned(X).
-spec relay(pid(), A) -> ok when A :: ebi:send().
relay(To, X) -> To ! X, ok.
"""
MODULE = "-module(resources).\n" + GENERIC
USE = "-spec use(unique(buffer())) -> ok.\nuse(B) -> "


def invoke(*args, code=None):
    env = dict(os.environ, EBI_ROCQ=str(root / "no-prover-for-runtime-code"))
    p = subprocess.run(args, cwd=root, capture_output=True, text=True, env=env, timeout=45)
    output = (p.stdout + p.stderr).strip()
    if p.returncode != int(code is not None) or (code and (
            not re.search(rf"\w+\.(ebi|hrl):\d+:\d+: error: {code}\b", output)
            or re.search("internal error|terminate called|Sanitizer|runtime error:", output))):
        raise AssertionError(f"{args}: expected {code or 'success'}, got {p.returncode}\n{output}")
    return output


def check(name, body, code=None):
    (root / "resources.ebi").write_text(MODULE + body + "\n")
    try:
        out = invoke(EBI, "check", "resources.ebi", "--dump-core", "--dump-runtime", code=code)
    except AssertionError as error:
        raise AssertionError(f"{name}\n{body}\n{error}") from error
    print("PASS", name)
    return out


with TemporaryDirectory(prefix="ebi-generic-resources-") as directory:
    root = Path(directory)
    (root / "provider.ebi").write_text("""-module(provider).
-export_ebi([discard_owned/1, pass_owned/1]).
""" + GENERIC)
    valid = """-export([main/0, nested/0, remote/0, ordinary/0]).
-spec main() -> binary().
main() ->
    {ok, B} = ebi_mem:alloc(1),
    ok = ebi_mem:write(B, 0, <<42>>),
    discard(B),
    New = pass_owned(B),
    {ok, <<42>>} = ebi_mem:read(New, 0, 1),
    release(New),
    {ok, C} = ebi_mem:alloc(1),
    G = fun discard_owned/1,
    H = G, H(C),
    release(ok),
    {ok, D} = ebi_mem:alloc(1),
    ebi_mem:freeze(pass_owned(D)).
-spec nested() -> ok.
nested() ->
    {ok, B} = ebi_mem:alloc(1),
    discard({some,B}),
    Pair = pass_owned({some,B}),
    discard_owned(Pair).
-spec remote() -> ok.
remote() ->
    {ok, B} = ebi_mem:alloc(1),
    X = provider:pass_owned(B),
    provider:discard_owned(X).
-spec ordinary() -> ok.
ordinary() ->
    T = make_ref(),
    P = #{tag => ok, extra => T},
    {P, P} = duplicate(id(P)),
    relay(self(), P),
    receive P -> ok end.
"""
    dump = check("same owner and independent cleanup", valid)
    for expected in ("instance resources:pass_owned/1", "instance resources:discard_owned/1",
                     "instance resources:discard/1", "instance resources:release/1",
                     "instance provider:pass_owned/1", "result inferred unique from argument 1",
                     "Drop resource=1", "parameter 1 default borrow"):
        if expected not in dump:
            raise AssertionError(f"missing {expected!r}\n{dump}")
    assert call_targets(dump, "resources:main/0") == [
        "ebi_mem:alloc", "ebi_mem:write", "resources:discard/1", "resources:pass_owned/1",
        "ebi_mem:read", "resources:release/1", "ebi_mem:alloc", "resources:discard_owned/1",
        "resources:release/1", "ebi_mem:alloc", "ebi_mem:freeze", "resources:pass_owned/1",
    ], dump
    assert call_targets(dump, "resources:nested/0") == [
        "ebi_mem:alloc", "resources:discard/1", "resources:pass_owned/1", "resources:discard_owned/1",
    ], dump
    assert call_targets(dump, "resources:remote/0") == [
        "ebi_mem:alloc", "provider:pass_owned/1", "provider:discard_owned/1",
    ], dump
    invoke(EBI, "build", "resources.ebi", "-o", "out", code="E_LLVM_UNSUPPORTED")
    print("PASS nested and cross-module handoff in Runtime IR")

    for name, use, code in [
        ("inferred owning identity", "id(B), ok.", None),
        ("identity invalidates aliases", "Alias = B, id(B), discard(Alias).", "E_USE_AFTER_MOVE"),
        ("fixed read cannot transfer", "discard(B).\n-spec read(buffer()) -> buffer().\n"
             "read(X) -> id(X).", "E_PERMISSION"),
        ("explicit Copy", "duplicate(B), ok.", "E_COPY"),
        ("nested Copy", "duplicate({some,B}), ok.", "E_COPY"),
        ("explicit Send", "relay(self(), B).", "E_SEND"),
        ("nested Send", "relay(self(), {some,B}).", "E_SEND"),
        ("old binding", "New = pass_owned(B), discard(B), discard_owned(New).", "E_USE_AFTER_MOVE"),
        ("discarded owner", "discard_owned(B), discard(B).", "E_USE_AFTER_MOVE"),
        ("nested owner", "discard_owned({some,B}), discard(B).", "E_USE_AFTER_MOVE"),
        ("open map", "discard(#{tag => ok, extra => B}).", "E_RESOURCE_ESCAPE"),
        ("opaque output", "hide(B), ok.\n-spec hide(unique(A)) -> term().\nhide(X) -> X.", "E_RESOURCE_ESCAPE"),
        ("indirect callback", "G = fun id/1, G(B), ok.", None),
        ("indirect old owner", "G = fun id/1, G(B), discard(B).", "E_USE_AFTER_MOVE"),
        ("discarded closure", "discard(fun() -> ebi_mem:freeze(B) end).", None),
        ("discarded capture", "discard(fun() -> ebi_mem:freeze(B) end), discard(B).",
         "E_USE_AFTER_MOVE"),
    ]:
        check(name, USE + use, code)

    for name, test, code in [
        ("inferred Copy with alias", """-spec pair(A) -> {A,A}.
pair(X) -> Y = X, {Y,X}.
""" + USE + "pair(B), ok.", "E_COPY"),
        ("inferred Send", """-spec notify(pid(), A) -> ok.
notify(P, X) -> P ! {msg, X}, ok.
""" + USE + "notify(self(), B).", "E_SEND"),
        ("resource in growing instance", """-spec loop(A) -> ok.
loop(X) -> loop({X,X}).
""" + USE + "loop(B).", "E_COPY"),
        ("unsupported Drop", USE + "release([B]).", "E_DROP"),
        ("opaque ownership", """-spec opaque(unique(term())) -> ok.
opaque(_) -> ok.
""" + USE + "opaque(B).", "E_RESOURCE_ESCAPE"),
        ("hidden tuple field", """-spec partial(unique({term(),buffer()})) -> ok.
partial(_) -> ok.
-spec go(unique(buffer()), unique(buffer())) -> ok.
go(X,Y) -> partial({X,Y}).""", "E_RESOURCE_ESCAPE"),
        ("local Send", """-spec notify(local({integer()})) -> ok.
notify(X) -> relay(self(), X).""", "E_SEND"),
        ("local result", """-spec hide(local({integer()})) -> term().
hide(X) -> id(X).""", "E_LOCAL_ESCAPE"),
        ("local throw", """-spec raise(local({integer()})) -> no_return().
raise(X) -> throw(id(X)).""", "E_LOCAL_ESCAPE"),
        ("once Copy", """-spec copy(once(fun(() -> ok))) -> ok.
copy(F) -> duplicate(F), ok.""", "E_COPY"),
        ("unbound variable", """-spec foo(A) -> A when B :: ebi:copy().
foo(X) -> X.""", "E_USAGE"),
        ("inferred transfer to an owner", """-spec forward(A) -> ok when A :: ebi:drop().
forward(X) -> discard_owned(X).
""" + USE + "forward(B), discard(B).", "E_USE_AFTER_MOVE"),
        ("explicit Drop cannot grant ownership", """-spec wrong(borrow(A)) -> ok when A :: ebi:drop().
wrong(X) -> discard_owned(X).
""" + USE + "wrong(B).", "E_PERMISSION"),
        ("explicit callback cleanup", """-spec apply_one(fun((unique(buffer())) -> ok), unique(buffer())) -> ok.
apply_one(F, X) -> F(X).
""" + USE + "apply_one(fun discard_owned/1, B).", None),
        ("callback cannot upgrade default read", """-spec read(fun((buffer()) -> ok), buffer()) -> ok.
read(F, X) -> F(X).
""" + USE + "read(fun discard_owned/1, B).", "E_CALLBACK_PERMISSION"),
        ("callback may repeat", """-spec ap(fun((unique(A)) -> ok), unique(A)) -> ok.
ap(F, X) -> F(X), F(X).
""" + USE + "ap(fun discard_owned/1, B).", "E_USE_AFTER_MOVE"),
        ("callback may skip", """-spec ap(fun((unique(A)) -> ok), unique(A)) -> ok.
ap(_, _) -> ok.
""" + USE + "ap(fun discard_owned/1, B).", None),
    ]:
        check(name, test, code)
    check("pure cannot drop an owner", """-check({discard_owned/1, [pure]}).
""" + USE + "discard_owned(B).", "E_PURE")
    check("local capture", """-spec hide(local({integer()})) -> term().
hide(X) -> fun() -> X end.""", "E_LOCAL_ESCAPE")

    stack = """
-type point() :: {byte(), byte()}.
"""
    local = check("caller storage and independent fields", stack + """
-spec make_point(byte(), byte()) -> local(point()).
make_point(X,Y) -> P = stack:hint({X,Y}), Q = P, Q.
-spec span(local(point())) -> integer().
span({X,Y}) -> Y - X.
-spec use() -> integer().
use() -> P = stack:hint({1,2}), span(P), {X,Y} = make_point(3,4), X + Y.
""")
    if "ebi:local" not in local or "stack@" not in local:
        raise AssertionError(local)
    provenance = check("local result paths, recursive groups and slots", stack + """
-spec make(byte(),byte()) -> local(point()).
make(X,Y) -> P = stack:hint({X,Y}), Q = P, Q.
-spec stable(byte(),byte()) -> local(point()).
stable(X,Y) -> {X,Y}.
-spec choose(boolean(),local(point()),local(point())) -> local(point()).
choose(true,X,_) -> X;
choose(false,_,Y) -> Y.
-spec select(boolean(),local(point()),local(point())) -> local(point()).
select(T,X,Y) -> case T of true -> Q=X; false -> Q=Y end, Q.
-spec project({ok,local(point())}) -> local(point()).
project({ok,P}) -> P.
-spec again(boolean(),local(point())) -> local(point()).
again(B,X) -> choose(B,X,make(5,6)).
-spec coord(local(point())) -> byte().
coord(P) -> element(1,P).
-spec recurse(boolean(),local(point()),local(point())) -> local(point()).
recurse(true,X,_) -> X;
recurse(false,X,Y) -> recurse(true,Y,X).
-spec slots() -> local(array(2,u8())).
slots() -> stack:hint(ebi_array:from_tuple({1,2})).
-spec mixed(boolean()) -> local(point()).
mixed(T) -> case T of true -> stack:hint({1,2}); false -> {2,3} end.
-spec items([local(point())]) -> [local(point())].
items(Xs) -> [X || X <- Xs].
-spec appended([local(point())],[local(point())]) -> [local(point())].
appended(Xs,Ys) -> Xs ++ Ys.
-spec shadow(local(point())) -> fun((integer()) -> integer()).
shadow(P) -> fun(P) -> P end.
""")
    if provenance.count("result inferred value local from argument 2 from argument 3") != 3:
        raise AssertionError(f"each conditional result must preserve both sources\n{provenance}")
    if provenance.count("from field[] via argument 1[]") != 2:
        raise AssertionError(f"list projections must keep nested sources\n{provenance}")
    for expected in ("result inferred value local from independent",
                     "from caller slot {0..255, 0..255}",
                     "from argument 2 from caller slot {0..255, 0..255}",
                     "from argument 1.2", "from caller slot ebi:array(2, ebi:u8())",
                     "from caller slot {1, 2} from independent",
                     "from field[] via argument 1[] from field[] via argument 2[]"):
        if expected not in provenance:
            raise AssertionError(f"missing {expected}\n{provenance}")
    buffers = check("fixed local buffer", stack + """
-spec make_buffer() -> local(buffer()).
make_buffer() -> B = stack:hint(ebi_mem:buffer(256)), B.
-spec read() -> {ok, binary()} | {error, atom()}.
read() -> B = make_buffer(), ebi_mem:read(B,0,1).
-spec writable() -> local(borrow_mut(buffer())).
writable() -> stack:hint(ebi_mem:buffer(4)).
-spec write() -> ok.
write() -> B = writable(), ok = ebi_mem:write(B,0,<<1>>), ok.
""")
    for needle in ("ebi:buffer(256)", "result inferred borrow local", "Borrow resource=",
                   "result explicit borrow_mut local from caller slot ebi:buffer(4)",
                   "BorrowMut resource="):
        if needle not in buffers:
            raise AssertionError(f"missing {needle}\n{buffers}")
    if "Drop resource=" in buffers:
        raise AssertionError(f"local stack buffers have no independent destructor\n{buffers}")

    for name, test, code in [
        ("direct", "-spec f() -> point().\nf() -> stack:hint({1,2}).", "E_LOCAL_ESCAPE"),
        ("aliased", "-spec f() -> point().\nf() -> P = stack:hint({1,2}), Q = P, Q.", "E_LOCAL_ESCAPE"),
        ("generic", "-spec f() -> term().\nf() -> id(stack:hint({1,2})).", "E_LOCAL_ESCAPE"),
        ("merge", """-spec f(boolean()) -> point().
f(B) -> P = case B of true -> {1,2}; false -> stack:hint({1,2}) end, P.""", "E_LOCAL_ESCAPE"),
        ("tagged union", """-spec f() -> {kept,local(point())} | {lost,term()}.
f() -> {lost,stack:hint({1,2})}.""", "E_LOCAL_ESCAPE"),
        ("nested opaque local", """-spec f() -> local(term()).
f() -> stack:hint({stack:hint({1,2})}).""", "E_LOCAL_ESCAPE"),
        ("reordered list lifetime", """-spec f([{local(point()),point()}]) -> [{point(),local(point())}].
f(X) -> X.""", "E_LOCAL_ESCAPE"),
        ("open map", """-spec f() -> #{tag := ok}.
f() -> #{tag => ok, extra => stack:hint({1,2})}.""", "E_LOCAL_ESCAPE"),
        ("computed map", """-spec f(atom()) -> term().
f(K) -> #{K => stack:hint({1,2})}.""", "E_LOCAL_ESCAPE"),
        ("map update", """-spec f(local(#{p := local(point())})) -> term().
f(M) -> M#{k=>ok}.""", "E_LOCAL_ESCAPE"),
        ("map projection", """-spec f(local(#{p := local(point())})) -> term().
f(M) -> map_get(p,M).""", "E_LOCAL_ESCAPE"),
        ("list projection", """-spec f(local([local(point())])) -> term().
f(L) -> hd(L).""", "E_LOCAL_ESCAPE"),
        ("badmatch", """-spec f(byte()) -> ok.
f(X) -> {1,_}=stack:hint({X,2}), ok.""", "E_LOCAL_ESCAPE"),
        ("closure equality", """-spec f(local(point())) -> term().
f(P) -> fun() -> case P of P -> ok; _ -> error end end.""", "E_LOCAL_ESCAPE"),
        ("message", "-spec f() -> ok.\nf() -> P = stack:hint({1,2}), self() ! {v,P}, ok.", "E_SEND"),
        ("capture", "-spec f() -> term().\nf() -> P = stack:hint({1,2}), fun() -> P end.", "E_LOCAL_ESCAPE"),
        ("exception", "-spec f() -> no_return().\nf() -> P = stack:hint({1,2}), throw({bad,P}).", "E_LOCAL_ESCAPE"),
        ("free", "-spec f() -> ok.\nf() -> B = stack:hint(ebi_mem:buffer(1)), ebi_mem:free(B).", "E_PERMISSION"),
        ("freeze", "-spec f() -> binary().\nf() -> ebi_mem:freeze(stack:hint(ebi_mem:buffer(1))).", "E_PERMISSION"),
        ("variable capacity", """-spec f(non_neg_integer()) -> local(buffer()).
f(N) -> stack:hint(ebi_mem:buffer(N)).""", "E_STACK_SIZE"),
        ("elevated", """-spec f(local(buffer())) -> local(borrow_mut(buffer())).
f(B) -> B.""", "E_PERMISSION"),
        ("implicit elevation", """-spec f() -> local(buffer()).
f() -> stack:hint(ebi_mem:buffer(1)).
-spec mutate() -> ok | {error,atom()}.
mutate() -> ebi_mem:write(f(),0,<<1>>).""", "E_PERMISSION"),
    ]:
        check("stack " + name, stack + test, code)

    # Possible owners supplied by the caller must survive a separate compilation.
    choice = """-module(choice).
-export_ebi([choose/3, skip/1]).
-type point() :: {byte(),byte()}.
-spec choose(boolean(),local(point()),local(point())) -> local(point()).
choose(true,X,_) -> X;
choose(false,_,Y) -> Y.
-spec skip(once(fun(() -> ok))) -> ok.
skip(_) -> ok.
"""
    (root / "choice.ebi").write_text(choice)
    invoke(EBI, "check", "choice.ebi", "--emit-interface", "-o", "library")
    archive = root / "library" / "choice.ebii"
    summary = archive.read_text().split("DEFINITIONS\n")[0]
    for needle in ('from "argument 2"', 'from "argument 3"', 'calls 1 maximum=zero'):
        if needle not in summary:
            raise AssertionError(f"missing {needle} in interface\n{summary}")
    (root / "choice.ebi").rename(root / "saved_choice.ebi")
    (root / "client.ebi").write_text("""-module(client).
-export([main/0]).
-spec main() -> byte().
main() -> P = choice:choose(false,{1,2},{3,4}), element(1,P).
""")
    dump = invoke(EBI, "check", "client.ebi", "-I", "library", "--dump-runtime")
    main = runtime_function(dump, "client:main/0")
    assert "-> choice:choose/3" in main and "call element" in main, main
    assert re.findall(r"\] int (\d+) ::", main) == ["1", "2", "3", "4", "1"], main
    choice_body = runtime_function(dump, "choice:choose/3")
    assert re.findall(r"body\[0\] var (\w+)", choice_body) == ["X", "Y"], choice_body
    (root / "client.ebi").write_text("""-module(client).
-spec hide() -> term().
hide() -> choice:choose(false,{1,2},{3,4}).
""")
    invoke(EBI, "check", "client.ebi", "-I", "library", code="E_LOCAL_ESCAPE")
    changed = choice.replace("choose(true,X,_) -> X;\nchoose(false,_,Y) -> Y.",
                             "choose(_,X,_) -> X.")
    (root / "choice.ebi").write_text(changed)
    error = invoke(EBI, "check", "choice.ebi", "--require-interface", archive,
                   code="E_INTERFACE_CONTRACT")
    if 'from "argument 3"' not in error:
        raise AssertionError(error)
    print("PASS separately compiled local sources and unused callbacks")
