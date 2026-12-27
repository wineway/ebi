"""R11 fixed-arity expansion, declaration binding and transfer checks."""
from itertools import product
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from textwrap import dedent

from frontend_cases import call_targets, runtime_function

EBI = str(Path(sys.argv[1]).resolve())


def write(module, source):
    (root / (module + ".ebi")).write_text(f"-module({module}).\n" + dedent(source).strip() + "\n")


def invoke(*command, error=None):
    run = subprocess.run(command, cwd=root, text=True, capture_output=True, timeout=60,
                         env={**os.environ, "EBI_ROCQ": str(root / "unused-prover")})
    if run.returncode != int(error is not None):
        raise AssertionError(f"{command} expected {error or 'success'}\n{run.stdout}\n{run.stderr}")
    if error and not re.search(rf"\w+\.ebi:\d+:\d+: error: {error}", run.stderr):
        raise AssertionError(f"expected {error}\n{run.stderr}")
    return run.stdout


def lowered(module):
    return invoke(EBI, "check", module + ".ebi", "--dump-core", "--dump-runtime")


def expansion(dump, name, arity, provider, *, consuming=False, inline=False):
    # The fields are bound in tuple order, then consumed once in that order.
    # The nested case alternative for the first failing field must win.
    body = runtime_function(dump, name)
    indices = list(map(str, range(arity)))
    assert re.findall(r"\$Field(\d+) ::", body) == indices * 2, body
    if provider is None:
        assert body.count("] case ::") == arity + int(inline), body
        assert re.findall(r"body\[0\] var \S+\$Error(\d+) ::", body) == indices[::-1], body
        assert body.count("arg[0] atom ok ::") == arity + 1, body
    else:
        expected = [f"{provider}:ap/2"] * arity + [f"{provider}:pure/1"]
        assert call_targets(dump, name) == expected, body
    if consuming:
        assert "$Value" not in body and "lambda" not in body, body
        if arity:
            assert "unless-forwarded=" in body, body
    else:
        assert re.findall(r"\$Value(\d+) ::", body) == indices * 2, body


def tuple_of(items):
    return "{" + ",".join(items) + "}"


def combinations():
    # The same two definitions, all/1 and sequence/1, serve all 31 callers.
    definitions, calls, scenarios = [], [], []
    for arity in range(5):
        for failures in product((False, True), repeat=arity):
            fields = [f"{{error,e{i}}}" if failed else f"{{ok,{i}}}"
                      for i, failed in enumerate(failures)]
            pair = []
            for op in ("result:all", "sequence:sequence"):
                name = f"call{len(definitions)}"
                shape = tuple_of(["integer()"] * arity)
                definitions.append(f"-spec {name}() -> result:result({shape}).\n"
                                   f"{name}() -> {op}({tuple_of(fields)}).")
                pair.append(name + "()")
                scenarios.append((name, op + "/1", failures))
            calls.append(tuple_of(pair))
    assert len(calls) == 31
    write("matrix", "-export([main/0]).\n" + "\n".join(definitions) +
          "\n-spec main() -> tuple().\nmain() -> " + tuple_of(calls) + ".")
    dump = lowered("matrix")
    instances = set()
    for name, operation, failures in scenarios:
        function = "matrix:" + name + "/0"
        assert call_targets(dump, function) == [operation], function
        body = runtime_function(dump, function)
        tags = ["error" if failed else "ok" for failed in failures]
        assert re.findall(r"arg\[0\] atom (error|ok) ::", body) == tags, body
        values = [f"e{i}" if failed else str(i) for i, failed in enumerate(failures)]
        assert re.findall(r"arg\[1\] (?:int|atom) (\w+) ::", body) == values, body
        [target] = re.findall(r"body\[0\] call \S+ -> (\S+)", body)
        if target not in instances:
            expansion(dump, target, len(failures), None if operation == "result:all/1" else "result")
            instances.add(target)
    assert len(instances) == 10, instances
    for item in ("instance result:all/1", "instance sequence:sequence/1 M=result:result/1",
                 "result:pure", "result:ap"):
        if item not in dump:
            raise AssertionError(f"missing {item} in expanded Core")


with TemporaryDirectory(prefix="ebi-tuple-map-") as path:
    root = Path(path)
    write("result", """
        -behaviour(applicative,[result/1]).
        -export_type([result/1]).
        -type result(A) :: {ok,A} | {error,atom()}.
        -export_ebi([pure/1,ap/2,all/1,all_owned/1]).
        -spec pure(A) -> result(A).
        pure(X) -> {ok,X}.
        -spec ap(result(fun((A) -> B)), result(A)) -> result(B).
        ap({ok,F},{ok,X}) -> {ok,F(X)};
        ap({error,R},_) -> {error,R};
        ap({ok,_},{error,R}) -> {error,R}.
        -spec all(ebi:tuple_map(result,Ts)) -> result(Ts).
        all(Xs) -> ebi:tuple_all(Xs).
        -spec all_owned(unique(ebi:tuple_map(result,Ts))) -> result(Ts).
        all_owned(Xs) -> ebi:tuple_all(Xs).
    """)
    write("option", """
        -behaviour(applicative,[option/1]).
        -export_type([option/1]).
        -type option(A) :: none | {some,A}.
        -export_ebi([pure/1,ap/2]).
        -spec pure(A) -> option(A).
        pure(X) -> {some,X}.
        -spec ap(option(fun((A) -> B)), option(A)) -> option(B).
        ap({some,F},{some,X}) -> {some,F(X)};
        ap(_,_) -> none.
    """)
    write("sequence", """
        -export_ebi([sequence/1,sequence_owned/1]).
        -spec sequence(ebi:tuple_map(M,Ts)) -> M(Ts) when M :: applicative().
        sequence(Xs) -> ebi:tuple_sequence(Xs).
        -spec sequence_owned(unique(ebi:tuple_map(M,Ts))) -> M(Ts) when M :: applicative().
        sequence_owned(Xs) -> ebi:tuple_sequence(Xs).
    """)
    write("choice", """
        -behaviour(applicative,[choice/1]).
        -export_type([choice/1]).
        -type choice(A) :: {keep,A} | {fail,atom()}.
        -export_ebi([pure/1,ap/2]).
        -spec pure(A) -> choice(A).
        pure(X) -> {keep,X}.
        -spec ap(choice(fun((A) -> B)),choice(A)) -> choice(B).
        ap(_,{fail,abort}) -> erlang:error(aborted);
        ap(_,{fail,R}) -> {fail,R};
        ap({fail,R},_) -> {fail,R};
        ap({keep,F},{keep,X}) -> {keep,F(X)}.
    """)
    combinations()
    write("mixed", """
        -export([main/0]).
        -spec empty() -> option:option({}).
        empty() -> sequence:sequence({}).
        -spec all_some() -> option:option({integer(),binary(),atom()}).
        all_some() -> sequence:sequence({{some,7},{some,<<65>>},{some,ready}}).
        -spec missing() -> option:option({integer(),atom()}).
        missing() -> sequence:sequence({none,{some,ok}}).
        -spec main() -> tuple().
        main() ->
            {empty(),all_some(),missing(),result:all({{ok,7},{ok,<<65>>},{ok,ready}}),
             result:all({{error,a},{ok,7},{error,b}}),
             sequence:sequence({option:pure(1),option:pure(two)}),
             tuple_all({}),tuple_sequence({})}.
        tuple_all(_) -> local_all.
        tuple_sequence(_) -> local_sequence.
    """)
    mixed = lowered("mixed")
    assert call_targets(mixed, "mixed:main/0") == [
        "mixed:empty/0", "mixed:all_some/0", "mixed:missing/0", "result:all/1", "result:all/1",
        "sequence:sequence/1", "option:pure/1", "option:pure/1", "mixed:tuple_all/1",
        "mixed:tuple_sequence/1",
    ], mixed
    assert "atom none" in runtime_function(mixed, "mixed:missing/0"), mixed
    write("direct", """
        -export([main/0]).
        -spec wrap({result:result(integer()),result:result(atom())}) ->
                   result:result({integer(),atom()}).
        wrap(Xs) -> ebi:tuple_all(Xs).
        -spec option() -> option:option({integer()}).
        option() -> ebi:tuple_sequence({{some,3}}).
        -spec last_error() -> choice:choice({integer(),atom(),binary()}).
        last_error() -> sequence:sequence({{fail,a},{keep,ok},{fail,b}}).
        -spec main() -> tuple().
        main() -> {wrap({{ok,3},{ok,ready}}),option(),last_error()}.
    """)
    direct = lowered("direct")
    expansion(direct, "direct:wrap/1", 2, None, inline=True)
    expansion(direct, "direct:option/0", 1, "option")
    [instance] = re.findall(r"^  function (sequence:\S+/1) ", direct, re.M)
    expansion(direct, instance, 3, "choice")
    failure = runtime_function(direct, "direct:last_error/0")
    assert failure.index("atom a ::") < failure.index("atom b ::"), failure
    write("callback_failure", """
        -export([main/0]).
        -spec main() -> choice:choice({integer()}).
        main() -> sequence:sequence({{fail,abort}}).
    """)
    failure = lowered("callback_failure")
    assert "atom abort ::" in runtime_function(failure, "callback_failure:main/0"), failure
    assert call_targets(failure, "choice:ap/2") == ["erlang:error"], failure
    assert "atom aborted ::" in runtime_function(failure, "choice:ap/2"), failure
    write("ordered", """
        -export([main/0]).
        -spec take() -> atom().
        take() -> receive X when is_atom(X) -> X end.
        -spec main() -> tuple().
        main() ->
            self() ! first,self() ! second,self() ! third,self() ! done,
            X = result:all({{error,take()},{ok,take()},{error,take()}}),
            {X,take()}.
    """)
    ordered = lowered("ordered")
    assert call_targets(ordered, "ordered:main/0") == (
        ["self"] * 4 + ["result:all/1"] + ["ordered:take/0"] * 4), ordered
    main = runtime_function(ordered, "ordered:main/0")
    assert re.findall(r"\] atom (first|second|third|done) ::", main) == [
        "first", "second", "third", "done"], main
    for code, source in [
        ("E_TUPLE_LENGTH",
         "-spec f() -> result:result({integer()}).\nf() -> result:all({})."),
        ("type mismatch",
         "-spec f() -> result:result({integer(),binary()}).\nf() -> result:all({{ok,<<>>},{ok,7}})."),
        ("E_TUPLE_SHAPE", "-spec f(tuple()) -> term().\nf(X) -> result:all(X)."),
        ("E_TUPLE_SHAPE", "f() -> fun result:all/1."),
        ("E_TUPLE_SHAPE", "f() -> ebi:tuple_all({})."),
        ("E_TUPLE_HEAD", "f() -> sequence:sequence({})."),
        ("E_TUPLE_HEAD", "f() -> sequence:sequence({none})."),
        ("E_TUPLE_HEAD", "f() -> sequence:sequence({option:pure(1),result:pure(2)})."),
        ("E_TUPLE_MAP", "-type a(A) :: {ok,A}.\n-type invalid() :: ebi:tuple_map(a,tuple())."),
        ("E_TUPLE_RESULT", "-type a(A) :: {ok,A}.\n"
         "-spec f(ebi:tuple_map(a,Ts)) -> a(Ts).\nf(X) -> ebi:tuple_all(X)."),
        ("E_TUPLE_OWNERSHIP", "-spec f(borrow(buffer())) -> result:result({buffer()}).\n"
         "f(B) -> result:all({{ok,B}})."),
        ("E_DUPLICATE_OWNER", "-spec f(unique(buffer())) -> result:result({buffer(),buffer()}).\n"
         "f(B) -> result:all_owned({{ok,B},{ok,B}})."),
        ("E_TUPLE_OWNERSHIP", "-spec f(unique(buffer())) -> result:result({buffer()}).\n"
         "f(B) -> sequence:sequence_owned({{ok,B}})."),
    ]:
        write("bad", source)
        invoke(EBI, "build", "bad.ebi", "-o", "out", error=code)
        if (root / "out" / "bad.o").exists():
            raise AssertionError("failed tuple expansion published an object")
    write("owned", """
        -export([success/0,failure/0]).
        -spec success() -> ok | {error,atom()}.
        success() ->
            {ok,B} = ebi_mem:alloc(1),
            case result:all_owned({{ok,B}}) of
                {ok,{X}} -> ebi_mem:free(X);
                Error -> Error
            end.
        -spec failure() -> ok | {error,atom()}.
        failure() ->
            {ok,B} = ebi_mem:alloc(1),
            {ok,C} = ebi_mem:alloc(1),
            case result:all_owned({{ok,B},{error,bad},{ok,C}}) of
                {ok,{X,_,Y}} -> ebi_mem:free(X),ebi_mem:free(Y);
                Error -> Error
            end.
    """)
    owned = lowered("owned")
    for name, count in (("success", 1), ("failure", 2)):
        assert call_targets(owned, f"owned:{name}/0") == (
            ["ebi_mem:alloc"] * count + ["result:all_owned/1"] + ["ebi_mem:free"] * count), owned
    assert len(re.findall(r"Move resource=\d+ value=\d+ result:\S+/1 at owned\.ebi", owned)) == 3, owned
    assert len(re.findall(r"Drop resource=\d+ value=\d+ scope-exit at result\.ebi", owned)) == 3, owned

    # A separate, explicitly consuming interface and matching implementations.
    # No ownership is inferred from the name of a Behaviour or an operation.
    write("applicative", """
        -kind M :: type() -> type().
        -callback pure(unique(A)) -> M(A).
        -callback ap(unique(M(fun((unique(A)) -> B))), unique(M(A))) -> M(B).
    """)
    invoke(EBI, "check", "result.ebi", error="E_BEHAVIOUR_TYPE")

    def implementation(name, tag, other, clauses):
        write(name, f"""
            -behaviour(applicative,[{name}/1]).
            -export_type([{name}/1]).
            -type {name}(A) :: {{{tag},A}} | {other}.
            -export_ebi([pure/1,ap/2]).
            -spec pure(unique(A)) -> {name}(A).
            pure(X) -> {{{tag},X}}.
            -spec ap(unique({name}(fun((unique(A)) -> B))), unique({name}(A))) -> {name}(B).
            {clauses}
        """)

    implementation("result", "ok", "{error,atom()}", """
        ap({ok,F},{ok,X}) -> {ok,F(X)};
        ap({error,R},_) -> {error,R};
        ap({ok,_},{error,R}) -> {error,R}.
    """)
    implementation("option", "some", "none", """
        ap({some,F},{some,X}) -> {some,F(X)};
        ap(_,_) -> none.
    """)
    implementation("choice", "keep", "{fail,atom()}", """
        ap(_,{fail,abort}) -> erlang:error(aborted);
        ap(_,{fail,R}) -> {fail,R};
        ap({fail,R},_) -> {fail,R};
        ap({keep,F},{keep,X}) -> {keep,F(X)}.
    """)
    implementation("raising", "accept", "none", """
        ap({accept,F},{accept,X}) -> F(X),erlang:error(after_callback);
        ap(_,_) -> none.
    """)
    write("transfers", """
        -export([empty_option/0,empty_result/0,empty_choice/0,scalar/0,inline/0,
                 success/0,option/0,choice/0,
                 first/0,missing/0,last/0,abort/0,after_callback/0,bad_field/0]).
        -spec empty_option() -> option:option({}).
        empty_option() -> sequence:sequence_owned({}).
        -spec empty_result() -> result:result({}).
        empty_result() -> sequence:sequence_owned({}).
        -spec empty_choice() -> choice:choice({}).
        empty_choice() -> sequence:sequence_owned({}).
        -spec scalar() -> choice:choice({integer(),atom()}).
        scalar() -> sequence:sequence({{keep,17},{keep,done}}).
        -spec inline() -> choice:choice({integer(),atom()}).
        inline() -> ebi:tuple_sequence({{keep,17},{keep,done}}).
        -spec make(binary()) -> buffer().
        make(Data) ->
            {ok,B} = ebi_mem:alloc(byte_size(Data)),ok = ebi_mem:write(B,0,Data),B.
        -spec collect() -> result:result({buffer(),atom(),buffer()}).
        collect() -> sequence:sequence_owned({{ok,make(<<11>>)},{ok,middle},{ok,make(<<22,23>>)}}).
        -spec success() -> tuple().
        success() ->
            {ok,{A,Tag,B}} = collect(),{ebi_mem:freeze(A),Tag,ebi_mem:freeze(B)}.
        -spec one_option() -> option:option({buffer()}).
        one_option() -> sequence:sequence_owned({{some,make(<<7>>)}}).
        -spec option() -> binary().
        option() -> {some,{A}} = one_option(),ebi_mem:freeze(A).
        -spec one_choice() -> choice:choice({buffer()}).
        one_choice() -> sequence:sequence_owned({{keep,make(<<8>>)}}).
        -spec choice() -> binary().
        choice() -> {keep,{A}} = one_choice(),ebi_mem:freeze(A).
        -spec failed_result() -> result:result({buffer(),atom(),buffer(),atom()}).
        failed_result() -> sequence:sequence_owned(
            {{ok,make(<<1>>)},{error,left},{ok,make(<<2>>)},{error,right}}).
        -spec first() -> atom().
        first() -> case failed_result() of {error,Why} -> Why; _ -> unexpected end.
        -spec failed_option() -> option:option({buffer(),atom(),buffer()}).
        failed_option() -> sequence:sequence_owned({{some,make(<<3>>)},none,{some,make(<<4>>)}}).
        -spec missing() -> atom().
        missing() -> case failed_option() of none -> none; _ -> unexpected end.
        -spec failed_choice(atom()) -> choice:choice({buffer(),atom(),buffer(),atom()}).
        failed_choice(Reason) -> sequence:sequence_owned(
            {{keep,make(<<5>>)},{fail,Reason},{keep,make(<<6>>)},{fail,right}}).
        -spec last() -> atom().
        last() -> case failed_choice(left) of {fail,Why} -> Why; _ -> unexpected end.
        -spec abort() -> atom().
        abort() -> case failed_choice(abort) of {fail,Why} -> Why; _ -> unexpected end.
        -spec raise_in_ap() -> raising:raising({buffer(),buffer()}).
        raise_in_ap() ->
            sequence:sequence_owned({{accept,make(<<7>>)},{accept,make(<<8>>)}}).
        -spec after_callback() -> atom().
        after_callback() -> raise_in_ap(),unexpected.
        -spec bad() -> buffer().
        bad() -> erlang:error(bad_field).
        -spec before_transfer() -> option:option({buffer(),buffer()}).
        before_transfer() -> sequence:sequence_owned({{some,make(<<9>>)},{some,bad()}}).
        -spec bad_field() -> atom().
        bad_field() -> before_transfer(),unexpected.
    """)
    dump = lowered("transfers")
    for item in ("instance sequence:sequence_owned/1", "instance choice:ap/2",
                 "instance option:ap/2", "instance result:ap/2"):
        if item not in dump:
            raise AssertionError(f"missing {item} in owning expansion")
    for name, provider, arity in (
        ("empty_option", "option", 0), ("empty_result", "result", 0), ("empty_choice", "choice", 0),
        ("one_option", "option", 1), ("one_choice", "choice", 1), ("collect", "result", 3),
        ("failed_result", "result", 4), ("failed_option", "option", 3), ("failed_choice", "choice", 4),
        ("raise_in_ap", "raising", 2), ("before_transfer", "option", 2),
    ):
        body = runtime_function(dump, f"transfers:{name}/{int(name == 'failed_choice')}")
        [instance] = re.findall(r"call \S+ -> (sequence:\S+/1)", body)
        expansion(dump, instance, arity, provider, consuming=True)
    assert call_targets(dump, "transfers:success/0") == [
        "transfers:collect/0", "ebi_mem:freeze", "ebi_mem:freeze"], dump
    assert call_targets(dump, "transfers:inline/0") == [
        "choice:ap/2", "choice:ap/2", "choice:pure/1"], dump
    for name in ("failed_result/0", "failed_option/0", "failed_choice/1", "raise_in_ap/0", "collect/0"):
        body = dump.split(f"runtime transfers:{name} ", 1)[1].split("\nruntime ", 1)[0]
        assert len(re.findall(r"Acquire resource=\d+ value=\d+ transfers:make/1 at", body)) == 2, body
        assert re.findall(r"Drop resource=(\d+) value=\d+ before-entry exception", body) == ["1", "2"], body
    before = dump.split("runtime transfers:before_transfer/0 ", 1)[1].split("\nruntime ", 1)[0]
    assert re.search(r"Drop resource=1 value=\d+ tuple construction exception", before), before
    assert "transfers:bad/0 at transfers.ebi" in before, before
    for code, source in [
        ("E_TUPLE_OWNERSHIP", "-spec f(unique(buffer())) -> option:option({buffer()}).\n"
         "f(B) -> sequence:sequence({{some,B}})."),
        ("E_PERMISSION", "-spec f(borrow(buffer())) -> result:result({buffer()}).\n"
         "f(B) -> sequence:sequence_owned({{ok,B}})."),
        ("E_DUPLICATE_OWNER", "-spec f(unique(buffer())) -> result:result({buffer(),buffer()}).\n"
         "f(B) -> sequence:sequence_owned({{ok,B},{ok,B}})."),
        ("E_USE_AFTER_MOVE", "-spec f(unique(buffer())) -> ok.\n"
         "f(B) -> sequence:sequence_owned({result:pure(B)}),ebi_mem:free(B)."),
    ]:
        write("invalid", source)
        invoke(EBI, "build", "invalid.ebi", "-o", "out", error=code)
        if (root / "out" / "invalid.o").exists():
            raise AssertionError("invalid transfer published an object")
    for body in ("F(X),{keep,F(X)}", "self() ! F,{keep,F(X)}", "G = F,{keep,G(X)}"):
        implementation("unsafe", "keep", "none",
                       "ap({keep,F},{keep,X}) -> " + body + "; ap(_,_) -> none.")
        write("escape", """
            -spec f(unique(buffer())) -> unsafe:unsafe({buffer()}).
            f(B) -> sequence:sequence_owned({{keep,B}}).
        """)
        invoke(EBI, "build", "escape.ebi", error="E_TUPLE_CALLBACK")
    implementation("unsafe", "keep", "none",
                   "ap({keep,F},{keep,X}) -> {keep,F(X)}; ap(_,_) -> none.")
    unsafe = root / "unsafe.ebi"
    original = unsafe.read_text()
    unsafe.write_text(original.replace("pure(X) -> {keep,X}", "pure(X) -> self() ! X,{keep,X}"))
    invoke(EBI, "build", "escape.ebi", error="E_TUPLE_CALLBACK")
    unsafe.write_text(original.replace("fun((unique(A)) -> B)", "fun((A) -> B)"))
    invoke(EBI, "build", "escape.ebi", error="E_BEHAVIOUR_TYPE")
    # A separate once bound is compatible with this expansion. It cannot
    # supply a missing permission on the callback's argument.
    write("limited", """
        -export([main/0]).
        -spec collect(unique(buffer())) -> result:result({buffer()}).
        collect(B) -> sequence:sequence_owned({{ok,B}}).
        -spec main() -> binary().
        main() ->
            {ok,B} = ebi_mem:alloc(1),ok = ebi_mem:write(B,0,<<9>>),
            {ok,{X}} = collect(B),ebi_mem:freeze(X).
    """)
    contracts = [root / "applicative.ebi", root / "result.ebi"]
    for source in contracts:
        source.write_text(source.read_text().replace("fun((unique(A)) -> B)",
                                                     "once(fun((unique(A)) -> B))"))
    limited = lowered("limited")
    assert "callback parameter 1 maximum calls 1" in limited, limited
    assert call_targets(limited, "limited:main/0") == [
        "ebi_mem:alloc", "ebi_mem:write", "limited:collect/1", "ebi_mem:freeze"], limited
    for source in contracts:
        source.write_text(source.read_text().replace("fun((unique(A)) -> B)", "fun((A) -> B)"))
    invoke(EBI, "check", "limited.ebi", error="E_TUPLE_OWNERSHIP")

print("R11 tuple expansion and B09 owned Applicative transfers passed")
