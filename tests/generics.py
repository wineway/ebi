"""B01–B04. Static constructor selection, checked dispatch and type families."""
from pathlib import Path
import os
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import call_targets, runtime_function
from monad_fixtures import MONAD, RESULT

EBI = Path(sys.argv[1]).resolve()

OPTION = """-module(option).
-behaviour(monad, [option/1]).
-export_ebi([pure/1, bind/2]).
-export_type([option/1]).
-type option(T) :: none | {some, T}.
-spec pure(T) -> option(T).
pure(X) -> {some, X}.
-spec bind(option(T), fun((T) -> option(U))) -> option(U).
bind(none, _) -> none;
bind({some, X}, F) -> F(X).
"""
GENERIC = """-module(generic).
-export_ebi([chain/3, keep/1, nested/1]).
-spec chain(M(A), fun((A) -> M(B)), fun((B) -> M(C))) -> M(C)
    when M :: monad().
chain(X, F, G) ->
    Mid = M:bind(X, F),
    M:bind(Mid, G).
-spec keep(M(A)) -> ebi:app(M, A).
keep(X) -> X.
-spec nested(ebi:app(M, M(A))) -> M(ebi:app(M, A)).
nested(X) -> X.
"""
CLIENT = """-module(client).
-export([main/0]).
-spec start_o(integer()) -> option:option({n, integer()}).
start_o(I) -> option:pure({n, I + 1}).
-spec finish_o({n, integer()}) -> option:option(atom()).
finish_o({n, 42}) -> option:pure(answer);
finish_o(_) -> none.
-spec trap_o(integer()) -> option:option({n, integer()}).
trap_o(_) -> error(unexpected_start).
-spec end_trap_o({n, integer()}) -> option:option(atom()).
end_trap_o(_) -> error(unexpected_finish).
-spec start_r(integer()) -> result:result({n, integer()}).
start_r(41) -> result:pure({n, 42});
start_r(_) -> {error, wrong_number}.
-spec finish_r({n, integer()}) -> result:result(atom()).
finish_r({n, 42}) -> result:pure(answer);
finish_r(_) -> error(unexpected_data).
-spec trap_r(integer()) -> result:result({n, integer()}).
trap_r(_) -> error(unexpected_start).
-spec end_trap_r({n, integer()}) -> result:result(atom()).
end_trap_r(_) -> error(unexpected_finish).
-spec main() -> {option:option(atom()), option:option(atom()), result:result(atom()),
                 result:result(atom()), result:result(atom())}.
main() ->
    {generic:chain(option:pure(41), fun start_o/1, fun finish_o/1),
     generic:chain(none, fun trap_o/1, fun end_trap_o/1),
     generic:chain(result:pure(41), fun start_r/1, fun finish_r/1),
     generic:chain({error, bad_data}, fun trap_r/1, fun end_trap_r/1),
     generic:chain(result:pure(3), fun start_r/1, fun end_trap_r/1)}.
"""
DERIVED = """-module(derived).
-export([main/0]).
-spec map_it(fun((A) -> B), M(A)) -> M(B) when M :: functor().
map_it(F, X) -> M:map(F, X).
-spec ap_it(M(fun((A) -> B)), M(A)) -> M(B) when M :: applicative().
ap_it(F, X) -> M:ap(F, X).
-spec next(integer()) -> integer().
next(X) -> X + 1.
-spec main() -> {option:option(integer()), result:result(integer())}.
main() -> {map_it(fun next/1, option:pure(41)),
           ap_it(result:pure(fun next/1), result:pure(41))}.
"""
KEEP = """-module(keeps).
-export([main/0]).
-spec one(option:option(integer())) -> ebi:app(option:option, integer()).
one(X) -> generic:keep(X).
-spec two(ebi:app(option:option, integer())) -> option:option(integer()).
two(X) -> generic:keep(X).
-spec ordinary(fun((A) -> B), A) -> B.
ordinary(M, A) -> M(A).
-spec main() -> {option:option(integer()),option:option(integer()),
                 result:result(integer()),option:option(option:option(integer())),integer()}.
main() -> {one(option:pure(1)), two(option:pure(2)), generic:keep(result:pure(3)),
           generic:nested(option:pure(option:pure(4))),
           ordinary(fun(X) -> X end, 5)}.
"""
FAMILY = """-module(bad).
-total([plus/2, bad/1]).
-spec plus(ebi:nat(), ebi:nat()) -> ebi:nat().
plus(X,Y) -> X + Y.
"""

def write(*sources):
    for source in sources:
        name = re.match(r"-module\((\w+)\)\.", source).group(1)
        (root / f"{name}.ebi").write_text(source)


def invoke(*args, code=None):
    env = dict(os.environ, EBI_ROCQ=str(root / "no-prover-for-ordinary-code"))
    run = subprocess.run([EBI, *args], cwd=root, capture_output=True, timeout=60, text=True, env=env)
    output = run.stdout + run.stderr
    if run.returncode != int(bool(code)) or (code and not re.search(
            rf"\w+\.ebi:\d+:\d+: error: {code}", run.stderr)):
        raise AssertionError(f"{args} expected {code or 'success'}, got {run.returncode}\n{output}")
    return output


def runtime(name, expected, *inputs):
    dump = invoke("check", *(inputs or (name + ".ebi",)), "--dump-core", "--dump-runtime")
    main = name + ":main/0"
    targets = call_targets(dump, main)
    assert targets == expected, (main, targets, expected)
    body = runtime_function(dump, main)
    if name in ("client", "forwarded"):
        assert re.findall(r"\] ref (\w+)", body) == [
            "start_o", "finish_o", "trap_o", "end_trap_o", "start_r", "finish_r",
            "trap_r", "end_trap_r", "start_r", "end_trap_r",
        ], body
        assert "atom none" in body and "atom bad_data" in body and "int 3" in body, body
    if name == "derived":
        assert "instance option:map/2" in dump and "instance result:ap/2" in dump, dump
        assert body.count("ref next") == body.count("int 41") == 2, body
    print("PASS", name, "resolved calls")
    return dump


def reject(name, source, code, *, entry=None, mentions=()):
    write(source)
    file = entry or re.match(r"-module\((\w+)\)\.", source).group(1)
    output = invoke("verify", file + ".ebi", code=code)
    for marker in mentions:
        assert marker in output, (name, marker, output)
    print("PASS", name)


with TemporaryDirectory(prefix="ebi-generics-") as tmp:
    root = Path(tmp)
    write(MONAD, OPTION, RESULT, GENERIC, CLIENT, DERIVED, KEEP)
    for flags in [(), ("--no-partial-specialization",)]:
        dump = invoke("verify", "client.ebi", "--dump-core", *flags)
        originals = {}
        for section in re.split(r"^runtime ", dump, flags=re.M)[1:]:
            if origin := re.search(r"^  instance (\S+)", section, flags=re.M):
                originals[section.split()[0]] = origin.group(1)
        for name in ("option", "result"):
            assert dump.count(f"instance generic:chain/3 M={name}:{name}/1") == 1, dump
            targets = re.findall(rf"generic\.ebi:\d+:\d+ .* -> ({name}:\S+/2) ::", dump)
            resolved = [originals.get(t, t) for t in targets]
            assert resolved == [f"{name}:bind/2"] * 2, (flags, targets, originals)
        ids = re.findall(r" value=(\d+)\b", dump)
        assert ids and len(ids) == len(set(ids)), "an instance reused a source ValueId"
    client_calls = ["generic:chain/3", "option:pure/1", "generic:chain/3",
                    "generic:chain/3", "result:pure/1", "generic:chain/3",
                    "generic:chain/3", "result:pure/1"]
    derived_calls = ["derived:map_it/2", "option:pure/1", "derived:ap_it/2",
                     "result:pure/1", "result:pure/1"]
    runtime("client", client_calls)
    # The import batch is closed over the packaged declarations. A caller in
    # another directory has no sibling sources to resolve its dependencies.
    invoke("check", "generic.ebi", "option.ebi", "result.ebi", "--emit-interface", "-o", "lib")
    consumer = root / "consumer"
    consumer.mkdir()
    for name, source, expected in [("client", CLIENT, client_calls), ("derived", DERIVED, derived_calls)]:
        source_path = consumer / (name + ".ebi")
        source_path.write_text(source)
        runtime(name, expected, source_path, "lib/generic.ebii")
    print("PASS specialized calls and derived operations from checked interface")
    forwarded = CLIENT.replace("-module(client).", "-module(forwarded).").replace("generic:chain(", "via(")
    forwarded += """
-spec via(N(integer()), fun((integer()) -> N({n,integer()})), fun(({n,integer()}) -> N(atom())))
    -> N(atom()) when N :: monad().
via(Start, F, G) -> generic:chain(Start, F, G).
"""
    write(forwarded)
    runtime("forwarded", ["forwarded:via/3" if t == "generic:chain/3" else t for t in client_calls])
    runtime("derived", derived_calls)
    dump = invoke("check", "keeps.ebi", "--dump-core")
    assert "runtime generic:keep/1 (M(A)) -> M(A)" in dump
    assert "runtime generic:nested/1 (M(M(A))) -> M(M(A))" in dump
    assert dump.count("instance generic:keep/1 M=option:option/1") == 1
    assert dump.count("instance generic:keep/1 M=result:result/1") == 1
    runtime("keeps", ["keeps:one/1", "option:pure/1", "keeps:two/1", "option:pure/1",
                      "generic:keep/1", "result:pure/1", "generic:nested/1", "option:pure/1",
                      "option:pure/1", "keeps:ordinary/2"])

    # Alias metadata and the expanded structural type share child nodes.
    # A tree-only specialization key grows exponentially on this short input.
    depth = 48
    direct = "wrap(" * depth + "integer()" + ")" * depth
    explicit = "ebi:app(wrap," * depth + "integer()" + ")" * depth
    write(f"""-module(deep).
-type wrap(T) :: {{tag,T}}.
-spec first({direct}) -> {explicit}.
first(X) -> generic:keep(X).
-spec second({explicit}) -> {direct}.
second(Y) -> generic:keep(Y).
-spec joined(boolean(), {direct}, {explicit}) -> term().
joined(Which, X, Y) ->
    Z = case Which of true -> X; false -> Y end,
    generic:keep(Z).
""")
    deep = invoke("check", "deep.ebi", "--dump-core")
    assert deep.count("instance generic:keep/1 M=deep:wrap/1") == 1
    print("PASS nested constructor identity and reuse")

    # Value receivers require checks on every possible target.
    for name, amount in (("first", 1), ("second", 2)):
        write(f"""-module({name}).
-export([next/1]).
-spec next(integer()) -> integer().
next(X) -> X + {amount}.
""")
    write("""-module(receiver).
-export([main/0]).
-spec invoke(first | second, integer()) -> integer().
invoke(M, X) -> M:next(X).
-spec main() -> {integer(),integer(),integer()}.
main() -> E = erlang, {invoke(first, 41), invoke(second, 41), E:abs(-42)}.
""")
    receiver = runtime("receiver", ["receiver:invoke/2", "receiver:invoke/2", "erlang:abs"])
    assert call_targets(receiver, "receiver:invoke/2") == ["first:next/1", "second:next/1"], receiver
    reject("value receiver cannot acquire checked entry", """-module(bad).
-spec bad() -> term().
bad() -> M = option, M:pure(42).
""", "E_CHECKED_ENTRY")
    reject("open dynamic receiver", """-module(bad).
-spec bad(module()) -> term().
bad(M) -> M:next(42).
""", "E_CHECKED_ENTRY")
    reject("mixed value receiver entries", """-module(second).
-export_ebi([next/1]).
-spec next(integer()) -> integer().
next(X) -> X.
""", "E_CHECKED_ENTRY", entry="receiver")

    write("""-module(total_keep).
-total([keep/1]).
-spec keep(M(A)) -> ebi:app(M, A).
keep(X) -> X.
""")
    error = invoke("verify", "total_keep.ebi", "--emit-rocq", "keeps.v", code="E_ROCQ_UNSUPPORTED")
    assert "value type M(A)" in error and not (root / "keeps.v").exists(), error
    print("PASS type-level and value-level applications")

    for label, arg, result in [
        ("overapplied", "M(A,B)", "M(A)"),
        ("under-applied", "ebi:app(M)", "M(A)"),
        ("ordinary type as constructor", "ebi:app(integer(),A)", "M(A)"),
        ("constructor as element", "M(A)", "M"),
        ("index as element", "M(ebi:add(A,1))", "M(A)"),
        ("constructor as index", "M(A)", "ebi:nat(M)"),
        ("element as index", "M(A)", "ebi:nat(A)"),
    ]:
        reject(label, f"-module(bad).\n-spec bad({arg}) -> {result}.\nbad(X) -> X.\n", "E_KIND")
    reject("type as value", FAMILY +
           "-spec bad(ebi:nat(N)) -> ebi:nat(ebi:app(plus,integer(),0)).\nbad(X) -> X.\n",
           "E_APP_ARGUMENT", mentions=("bad:plus/2", "bad.ebi:3:"))
    reject("type variable as a value index", FAMILY +
           "-spec bad(A) -> ebi:nat(ebi:app(plus,A,0)).\nbad(_) -> 0.\n",
           "E_KIND", mentions=("value index", "Type", "bad.ebi:5:"))
    reject("ordinary type parameter cannot satisfy a constructor interface", """-module(bad).
-spec bad(A) -> A when A :: monad().
bad(X) -> X.
""", "E_KIND", mentions=("Type -> Type",))
    reject("value as type", FAMILY +
           "-spec bad(ebi:nat(N)) -> ebi:app(plus,N,0).\nbad(X) -> X.\n",
           "E_APP_RESULT", mentions=("bad:plus/2",))
    reject("wrong family arity", FAMILY +
           "-spec bad(ebi:nat(N)) -> ebi:nat(ebi:app(plus,N)).\nbad(X) -> X.\n", "E_KIND",
           mentions=("plus/2", "bad.ebi:3:"))
    reject("type family as index", """-module(bad).
-total([family/1,bad/1]).
-spec family(count) -> ebi:type().
family(count) -> ebi:nat().
-spec bad(ebi:nat()) -> ebi:nat(ebi:app(family,count)).
bad(X) -> X.
""", "(?:E_APP_RESULT|E_INDEX_KIND)")
    reject("same-arity function wins", """-module(bad).
-type option(X) :: {ok,X}.
-spec option(X) -> option(X).
option(X) -> {ok,X}.
-spec bad(ebi:app(option,integer())) -> option(integer()).
bad(X) -> X.
""", "E_APP_TARGET", mentions=("bad:option/1",))
    reject("unselected implementation", """-module(bad).
-spec bad() -> term().
bad() -> generic:chain(none, fun(_) -> none end, fun(_) -> none end).
""", "E_HKT_AMBIGUOUS")
    reject("mixed constructors", CLIENT.replace("fun start_o/1", "fun start_r/1"),
           "E_HKT_MISMATCH", mentions=("option:option/1", "result:result/1"))
    write(OPTION.replace("-module(option)", "-module(other)"))
    reject("same-shaped distinct constructors", CLIENT.replace("option:pure(41)", "other:pure(41)"),
           "E_HKT_MISMATCH", mentions=("option:option/1", "other:option/1"))
    for left, branch in [("Pair = ", ""), ("", "Pair = ")]:
        joined = f"""-module(joined).
-export([go/1]).
-spec go(boolean()) -> term().
go(Which) ->
    {left}case Which of
        true -> {branch}option:pure(1);
        false -> {branch}option:pure(2)
    end,
    generic:keep(Pair).
"""
        write(joined)
        dump = invoke("check", "joined.ebi", "--dump-core")
        assert "instance generic:keep/1 M=option:option/1" in dump, dump
        reject("distinct constructors at a branch join",
               joined.replace("term()", "option:option(integer())")
               .replace("option:pure(1)", "other:pure(1)"),
               "E_HKT_MISMATCH", mentions=("option:option/1", "other:option/1"))
    for left, right in [("option", "other"), ("other", "option")]:
        projected = f"""-module(projected).
-spec go(boolean()) -> option:option(integer()).
go(Which) ->
    {{Pair}} = case Which of
        true -> {{{left}:pure(1)}};
        false -> {{{right}:pure(1)}}
    end,
    generic:keep(Pair).
"""
        reject("projected constructor ambiguity", projected, "E_HKT_MISMATCH",
               mentions=("option:option/1", "other:option/1"))
        nested = projected.replace("integer()", "option:option(integer())").replace(
            "generic:keep", "generic:nested")
        nested = re.sub(r"\{(\w+:pure\(1\))\}", r"{option:pure(\1)}", nested)
        reject("nested projected constructor ambiguity", nested, "E_HKT_MISMATCH",
               mentions=("option:option/1", "other:option/1"))
    for result_type, call, error in (
        ("integer()", "generic:keep(Pair)", "E_HKT_MISMATCH"),
        ("{integer()}", "sequence({Pair})", "E_TUPLE_HEAD"),
    ):
        reject("anonymous path must not hide conflicting constructors", f"""-module(mixed_join).
-spec sequence(ebi:tuple_map(M, Ts)) -> M(Ts) when M :: applicative().
sequence(Xs) -> ebi:tuple_sequence(Xs).
-spec go(a | b | c, none | {{some,integer()}}) -> option:option({result_type}).
go(K,P) ->
    Pair = case K of
        a -> option:pure(1);
        _ -> case K of b -> P; c -> other:pure(2) end
    end,
    {call}.
""", error, mentions=("option:option/1", "other:option/1"))
    reject("tuple sequence preserves branch identity", """-module(joined_sequence).
-spec sequence(ebi:tuple_map(M, Ts)) -> M(Ts) when M :: applicative().
sequence(Xs) -> ebi:tuple_sequence(Xs).
-spec go(boolean()) -> option:option({integer()}).
go(Which) ->
    Pair = case Which of
        true -> option:pure(1);
        false -> other:pure(2)
    end,
    sequence({Pair}).
""", "E_TUPLE_HEAD", mentions=("option:option/1", "other:option/1"))
    write(CLIENT)
    reject("invisible type", OPTION.replace("-export_type([option/1]).", ""),
           "E_TYPE_VISIBILITY", entry="keeps")
    reject("missing bind", OPTION[:OPTION.index("-spec bind")].replace("pure/1, bind/2", "pure/1"),
           "E_BEHAVIOUR_CALLBACK", mentions=("monad.ebi:", "bind/2"))
    reject("missing export", OPTION.replace("pure/1, bind/2", "pure/1"), "E_BEHAVIOUR_CALLBACK")
    reject("narrowed bind", OPTION.replace("bind(option(T), fun((T)", "bind(option(integer()), fun((integer())"),
           "E_BEHAVIOUR_TYPE")
    reject("duplicate derived instance", OPTION + "-behaviour(functor,[option/1]).\n",
           "E_BEHAVIOUR_CONFLICT", mentions=("option.ebi:2:",))
    reject("missing registration", OPTION.replace("-behaviour(monad, [option/1]).", ""),
           "E_BEHAVIOUR", entry="client")
    write(OPTION)
    reject("interface changed", MONAD + "-callback inspect(M(A)) -> M(A).\n",
           "E_BEHAVIOUR_CALLBACK", entry="client", mentions=("inspect/1",))
    write(MONAD)
    reject("unspecialized ordinary entry", GENERIC.replace("-export_ebi", "-export"), "E_CHECKED_ENTRY")
    reject("value shadows constructor", GENERIC.replace("chain(X, F, G)", "chain(M, F, G)"), "E_KIND_SHADOW")
    reject("no receiver constraint", GENERIC.replace("when M :: monad()", ""), "E_BEHAVIOUR")
    write(GENERIC)
    reject("unfixed constructor", """-module(bad).
-type result(E, A) :: {ok, A} | {error, E}.
-behaviour(monad,[result/2]).
""", "E_KIND")

    # A fixed error domain stays constrained after applying the unary alias.
    file_result = """-module(file_result).
-type result(E, A) :: {ok, A} | {error, E}.
-type file_result(A) :: result(enoent | eacces, A).
-behaviour(monad,[file_result/1]).
-export_ebi([pure/1,bind/2]).
-export([main/0]).
-spec pure(A) -> file_result(A).
pure(X) -> {ok,X}.
-spec bind(file_result(A), fun((A) -> file_result(B))) -> file_result(B).
bind({ok, X}, F) -> F(X);
bind({error, E}, _) -> {error,E}.
-spec pass(integer()) -> file_result(integer()).
pass(X) -> pure(X).
-spec main() -> file_result(integer()).
main() -> generic:chain(generic:keep({error,enoent}), fun pass/1, fun pass/1).
"""
    write(file_result)
    file_dump = runtime("file_result", ["generic:chain/3", "generic:keep/1"])
    assert "atom enoent" in runtime_function(file_dump, "file_result:main/0"), file_dump
    reject("fixed error domain", file_result.replace("{error,enoent}", "{error,timeout}"),
           "type mismatch")
