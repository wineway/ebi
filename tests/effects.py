"""FX01–09. Observe evaluation order, inferred effects and higher-order paths."""
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import runtime_function
from monad_fixtures import MONAD, RESULT


EBI = Path(sys.argv[1]).resolve()
REPAIR = Path(__file__).resolve().parent / "repair" / "cases"


def invoke(root, *args, error=None):
    run = subprocess.run([EBI, *args], cwd=root, capture_output=True, text=True, timeout=300)
    if run.returncode != int(error is not None) or (error and not re.search(
            rf"\.ebi:\d+:\d+: error: {re.escape(error)}\b", run.stderr)):
        raise AssertionError(f"{args} expected {error or 'success'}\n{run.stdout}\n{run.stderr}")
    return run.stderr if error else run.stdout


def function(dump, name):
    match = re.search(rf"^(?:runtime|total|proof) {re.escape(name)} .*?(?=^\S|\Z)",
                      dump, re.M | re.S)
    if not match:
        raise AssertionError(f"missing Core for {name}\n{dump}")
    return match[0]


def summary(dump, name, now, **fields):
    body = function(dump, name)
    lines = re.findall(r"^  effect (now=.*)$", body, re.M)
    if len(lines) != 1:
        raise AssertionError(f"expected one summary for {name}\n{body}")
    for field, value in dict(now=now, **fields).items():
        if f"{field}={value}" not in lines[0].split():
            raise AssertionError(f"{name} missing {field}={value}\n{body}")
    return body


def expressions(body, pattern, expected):
    ids = re.findall(rf"^  \w+\.ebi:\d+:\d+ {pattern} value=(\d+) ", body, re.M)
    actual = [re.findall(rf"^  effect v{key} now=(\S+)", body, re.M) for key in ids]
    if actual != [[value] for value in expected]:
        raise AssertionError(f"expected {pattern} to have {expected}, got {actual}\n{body}")


EXAMPLES = Path(__file__).resolve().parents[1] / "examples" / "effects"
DEMO = (EXAMPLES / "effect_demo.ebi").read_text()
PATHS = (EXAMPLES / "effect_paths.ebi").read_text()

SEQUENCE = """-module(sequence).
-export([main/0]).
-spec miss() -> result:result(integer()).
miss() -> {error,missing}.
-spec mark(integer()) -> result:result(integer()).
mark(X) -> self() ! marked, {ok,X}.
-spec comma() -> result:result(integer()).
comma() -> miss(), mark(7).
-spec bind() -> result:result(integer()).
bind() -> result:bind(miss(), fun mark/1).
-spec chain(M(A), fun((A) -> M(B))) -> M(B) when M :: monad().
chain(X, F) -> M:bind(X,F).
-spec quiet() -> result:result(integer()).
quiet() -> chain(result:pure(1), fun keep/1).
-spec keep(integer()) -> result:result(integer()).
keep(X) -> result:pure(X).
-spec loud() -> result:result(integer()).
loud() -> chain(result:pure(3), fun mark/1).
-spec poll() -> atom().
poll() -> receive marked -> yes after 0 -> no end.
-spec main() -> tuple().
main() -> {comma(),poll(),bind(),poll(),quiet(),poll(),loud(),poll()}.
"""

DIRECT = """-module(direct).
-export([main/0]).
-spec pop() -> integer().
pop() -> receive zero -> 0; one -> 1 after 0 -> 99 end.
-spec skip(integer()) -> ok.
skip(_) -> ok.
-spec ignored() -> ok.
ignored() -> skip(pop()).
-spec reads() -> integer().
reads() -> pop() - pop().
-spec bound() -> {integer(),integer()}.
bound() -> X = pop(), {X-X, pop()}.
-spec left(boolean()) -> integer().
left(B) -> right(B).
-spec right(boolean()) -> integer().
right(true) -> left(false);
right(false) -> pop().
-spec mixed(boolean()) -> {integer(),fun(() -> integer()),fun(() -> atom())}.
mixed(B) -> {left(B),fun pop/0,fun() -> self() ! sent end}.
-spec main() -> tuple().
main() ->
    self() ! zero, self() ! one, X = bound(),
    self() ! zero, self() ! one, Y = reads(),
    self() ! zero, self() ! one, ignored(),
    {Last,_,_} = mixed(true),
    {X,Y,Last}.
"""

CONTROL = """-module(control).
-export([main/0]).
-spec send() -> boolean().
send() -> self() ! unexpected, true.
-spec protected(integer()) -> atom().
protected(X) ->
    try 1 div X, send() of
        _ -> normal
    catch
        error:_ -> caught
    after
        self() ! cleanup
    end.
-spec poll() -> atom().
poll() -> receive unexpected -> bad; cleanup -> cleaned after 0 -> none end.
-spec main() -> tuple().
main() -> {false andalso send(),poll(),protected(0),poll(),poll()}.
"""

SHADOW = """-module(shadow).
-spec display(integer()) -> integer().
display(N) -> N.
-spec local() -> integer().
local() -> display(42).
-spec builtin() -> true.
builtin() -> erlang:display(42).
-spec fresh() -> reference().
fresh() -> erlang:make_ref().
-spec pause() -> true.
pause() -> erlang:yield().
-spec make_ref() -> ok.
make_ref() -> ok.
-spec self() -> ok.
self() -> ok.
-spec spawn(integer()) -> integer().
spawn(N) -> N.
-spec names() -> tuple().
names() -> {make_ref(),self(),spawn(42)}.
"""

ACTION = """-module(action).
-export([pure/1]).
-spec pure(A) -> fun(() -> A).
pure(X) -> fun() -> X end.
"""

CALLS = """-module(calls).
-export([main/0]).
-spec pop() -> integer().
pop() -> receive zero -> 0; one -> 1 after 0 -> 99 end.
-spec saved() -> fun(() -> integer()).
saved() -> fun pop/0.
-spec one() -> integer().
one() -> 1.
-spec twice(fun(() -> integer())) -> integer().
twice(F) -> F() - F().
-spec ignore(fun(() -> integer())) -> ok.
ignore(_) -> ok.
-spec skip() -> ok.
skip() -> ignore(saved()).
-spec quiet() -> integer().
quiet() -> twice(fun one/0).
-spec loud() -> integer().
loud() -> twice(saved()).
-spec immediate() -> fun(() -> integer()).
immediate() -> action:pure(pop()).
-spec main() -> tuple().
main() ->
    self() ! zero, self() ! one, skip(), A = saved(), B = immediate(),
    X = {A(),B(),B()},
    self() ! zero, self() ! one,
    {X,quiet(),loud()}.
"""

RETURNED = """-module(returned).
-export([main/0]).
-spec pop() -> integer().
pop() -> receive zero -> 0 after 0 -> 99 end.
-spec output() -> integer().
output() -> io:format("unexpected"), 1.
-spec id(A) -> A.
id(X) -> X.
-spec capture(fun(() -> integer())) -> fun(() -> integer()).
capture(F) -> fun() -> F() end.
-spec choose(boolean()) -> fun(() -> integer()).
choose(B) ->
    case B of
        true -> capture(id(fun pop/0));
        false -> fun output/0
    end.
-spec field({fun(() -> integer()),ok}) -> integer().
field({F,ok}) -> F().
-spec pack(boolean()) -> {fun(() -> integer()),ok}.
pack(B) -> {choose(B),ok}.
-spec use(boolean()) -> integer().
use(B) -> field(pack(B)).
-spec unused() -> fun(() -> integer()).
unused() -> fun pop/0.
-spec main() -> integer().
main() -> self() ! zero, use(true).
"""

CHILD = """-module(child).
-export([main/0]).
-spec print() -> ok.
print() -> io:format("hello").
-spec start() -> pid().
start() -> spawn(fun print/0).
-spec unknown(atom(),atom()) -> pid().
unknown(M,F) -> spawn(M,F,[]).
-spec linked() -> pid().
linked() -> spawn_link(fun print/0).
-spec watched() -> pid().
watched() -> {P,_} = spawn_monitor(fun print/0), P.
-spec signal(pid()) -> pid().
signal(P) -> spawn(fun() -> print(), P ! done end).
-spec main() -> atom().
main() -> signal(self()), receive done -> ok after 1000 -> timeout end.
"""


ROUTES = """-module(routes).
-export([start/0]).
-spec show() -> ok.
show() -> io:format("hello").
-spec twice_delayed() -> fun(() -> fun(() -> ok)).
twice_delayed() -> fun() -> fun show/0 end.
-spec call_delayed() -> ok.
call_delayed() -> F = twice_delayed(), G = F(), G().
-spec worker() -> fun(() -> pid()).
worker() -> fun() -> spawn(fun show/0) end.
-spec start() -> pid().
start() -> W = worker(), W().
-spec wrap(fun(() -> ok)) -> fun((fun(() -> ok)) -> ok).
wrap(F) -> fun(G) -> F(),G() end.
-spec identity(fun(() -> ok)) -> fun(() -> ok).
identity(F) -> F.
-spec get(#{job := fun(() -> ok)}) -> ok.
get(#{job := F}) -> F().
-spec peek({fun(() -> ok),fun(() -> ok)}) -> fun(() -> ok).
peek({_,G}) -> G.
-spec drive(fun(() -> ok)) -> pid().
drive(G) -> spawn(G).
-spec through() -> pid().
through() -> drive(identity(fun show/0)).
-spec exported() -> pid().
exported() -> spawn(routes,start,[]).
"""


TREE = """-module(tree).
-spec tree(term()) -> term().
tree({A, B}) -> tree(A), tree(B);
tree(X) -> X.
-spec loop() -> term().
loop() -> fun loop/0.
-spec bounce(fun((term()) -> integer())) -> integer().
bounce(G) -> G(fun bounce/1).
-spec go() -> integer().
go() -> bounce(fun(_) -> 2 end).
"""

LATENT = """-module(latent).
-spec ping() -> ok.
ping() -> io:format("ping").
-spec outer(fun(() -> ok)) -> fun(() -> {ok,fun(() -> ok)}).
outer(F) -> fun() -> {ok,fun() -> F() end} end.
-spec nested() -> fun(() -> {ok,fun(() -> ok)}).
nested() -> outer(fun ping/0).
-spec field(#{f := fun(() -> ok)}) -> ok.
field(#{f := F}) -> F().
-spec pack(#{x := integer()}) -> {integer(),fun(() -> ok)}.
pack(#{x := X}) -> {X,fun ping/0}.
-spec wrap(fun(() -> ok)) -> fun((fun(() -> ok)) -> ok).
wrap(F) -> fun(G) -> G(), F() end.
-spec capture(fun(() -> ok)) -> fun(() -> ok).
capture(F) -> fun() -> F() end.
-spec finite() -> fun(() -> ok).
finite() -> capture(capture(fun ping/0)).
"""

RESULT_SLOTS = """-module(result_slots).
-spec result(fun(() -> {ok,fun(() -> ok)})) -> {ok,fun(() -> ok)}.
result(F) -> F().
-spec result2(fun(() -> #{f := fun(() -> ok)})) -> #{f := fun(() -> ok)}.
result2(F) -> F().
-spec result3(fun(() -> [fun(() -> ok)])) -> [fun(() -> ok)].
result3(F) -> F().
-spec apply_result(fun(() -> {ok,fun(() -> ok)})) -> ok.
apply_result(F) -> {ok,G} = F(), G().
-spec wrap(fun(() -> {ok,fun(() -> ok)})) -> {t,{ok,fun(() -> ok)}}.
wrap(F) -> {t,F()}.
"""


def static_shapes(root, is_baseline):
    # Fixed tuple shapes can exceed the bounds for expanding opaque terms.
    def deep(value):
        return "{" * 35 + value + "}" * 35

    def wide(value):
        return "{" + ",".join([value] * 140) + "}"

    text = f"""-module(shapes).
-spec work() -> ok.
work() -> io:format("called").
-spec deep() -> {deep("fun(() -> ok)")}.
deep() -> {deep("fun work/0")}.
-spec wide() -> {wide("fun(() -> ok)")}.
wide() -> {wide("fun work/0")}.
-spec pick() -> ok.
pick() -> {deep("G")} = deep(), G(), H = element(140,wide()), H().
"""
    (root / "shapes.ebi").write_text(text)
    core = invoke(root, "check", "shapes.ebi", "--dump-core")
    if not is_baseline:
        summary(core, "shapes:deep/0", "∅", **{"result" + ".field(1)" * 35 + ".call": "{io}"})
        summary(core, "shapes:wide/0", "∅",
                **{f"result.field({i}).call": "{io}" for i in range(1, 141)})
        summary(core, "shapes:pick/0", "{io}")


def baseline(root):
    for source in (MONAD, RESULT, ACTION, DEMO, PATHS, SEQUENCE, DIRECT, CONTROL, SHADOW, CALLS,
                   RETURNED, CHILD, ROUTES, TREE, LATENT, RESULT_SLOTS):
        module = re.match(r"-module\((\w+)\)\.", source)[1]
        (root / f"{module}.ebi").write_text(source)

    # The original totality mismatch and its unrestricted counterpart stay paired.
    for filename in ("plain_effect.ebi", "value_effect.ebi"):
        (root / filename).write_bytes((REPAIR / filename).read_bytes())
    total = invoke(root, "check", "value_effect.ebi", error="E_TOTAL_CALLBACK")
    assert "value_effect.ebi:12:10: error:" in total, total
    assert "value_effect.ebi:5:12: callback invoked here" in total, total

    (root / "bad_demo.ebi").write_text(DEMO.replace("{saved/0,", "{[saved/0, invoke/0],"))
    pure = invoke(root, "check", "bad_demo.ebi", error="E_PURE_CALLBACK")
    for site in ("15:19: error:", "12:13: callback invoked here", "6:10"):
        assert f"bad_demo.ebi:{site}" in pure, pure

    if len(sys.argv) == 2:
        assert "effect chain effect_demo:invoke/0 -> effect_demo:twice/1 -> F() -> " \
               "effect_demo:pop/0 -> receive" in pure, pure
        assert "effect chain value_effect:main/0 -> value_effect:diff/1 -> F() -> " \
               "value_effect:pop/0" in total, total
    dumps = {}
    # Check the order of operations in the lowered bodies even for signatures
    # that cannot cross the native ABI (closures, dynamic tuples, pid).
    operations = {
        "plain_effect": "! self ! self diff",
        "effect_demo": "! self ! self invoke",
        "effect_paths": "! self select select apply apply launch self receive",
        "sequence": "comma poll bind poll quiet poll loud poll",
        "direct": "! self ! self bound ! self ! self reads ! self ! self ignored mixed",
        "control": "andalso send poll protected poll poll",
        "calls": "! self ! self skip saved immediate apply apply apply ! self ! self quiet loud",
        "returned": "! self use",
        "child": "signal self receive",
    }
    for module in (*operations, "shadow", "routes", "tree", "latent", "result_slots"):
        source = f"{module}.ebi"
        dump = invoke(root, "check", source, "--dump-core", "--dump-runtime")
        core, runtime = dump.split("runtime-core entry=")
        dumps[module] = core
        if module == "effect_demo":
            assert "runtime effect_demo:saved/0 () -> fun(() -> integer())" in core, core
            assert "effects may_throw=1 may_diverge=1" in core, core
            assert runtime.count(" apply :: integer()") == 2, runtime
            assert runtime.count(" ref pop -> effect_demo:pop/0") == 1, runtime
        if module == "direct":
            assert runtime.count(" call pop -> direct:pop/0") == 6, runtime
        if module in operations:
            main = runtime_function(runtime, f"{module}:main/0")
            nodes = re.findall(r"\] (?:call (\S+)|binary_op (\S+)|(receive|apply) ::)", main)
            assert ["".join(node) for node in nodes] == operations[module].split(), main
    print("PASS FX01–09 Core and runtime evaluation order")
    return dumps


def direct_effects(dumps):
    direct = dumps["direct"]
    reads = summary(direct, "direct:reads/0", "{receive}")
    expressions(reads, "pop", ["{receive}", "{receive}"])
    expressions(reads, "-", ["{receive}"])
    bound = summary(direct, "direct:bound/0", "{receive}")
    expressions(bound, "-", ["∅"])
    expressions(bound, r"X#\d+", ["∅", "∅", "∅"])
    ignored = summary(direct, "direct:ignored/0", "{receive}")
    expressions(ignored, "skip", ["{receive}"])
    summary(direct, "direct:skip/1", "∅")
    for name in ("left/1", "right/1"):
        summary(direct, "direct:" + name, "{receive}")
    # The first field is evaluated immediately. Both other fields are just
    # created, including a closure that would send if invoked.
    mixed = summary(direct, "direct:mixed/1", "{receive}")
    expressions(mixed, "left", ["{receive}"])
    expressions(mixed, "pop", ["∅"])
    assert re.search(r"effect source now receive .*direct:left/1 .*direct:right/1 "
                     r".*direct:pop/0 .*receive at direct\.ebi:4:10", mixed), mixed
    summary(direct, "direct:main/0", "{process,receive,send}")
    summary(dumps["effect_demo"], "effect_demo:saved/0", "∅")
    summary(dumps["sequence"], "sequence:comma/0", "{process,send}")
    protected = summary(dumps["control"], "control:protected/1", "{process,send}")
    # The implicit blocks for both forms of after start at the first
    # evaluated expression, independent of host argument evaluation order.
    assert re.search(r"control\.ebi:12:9  value=\d+ :: cleanup", protected), protected
    assert re.search(r"effect_demo\.ebi:6:49  value=\d+ :: 99", dumps["effect_demo"])
    for name, now in (("local", "∅"), ("names", "∅"), ("builtin", "{io}"),
                      ("fresh", "{fresh}"), ("pause", "{process}")):
        summary(dumps["shadow"], f"shadow:{name}/0", now)
    print("PASS FX03–05 immediate effects, exceptions, recursive calls, resolved builtins")


def higher_order(dumps):
    demo = dumps["effect_demo"]
    summary(demo, "effect_demo:pop/0", "{receive}")
    summary(demo, "effect_demo:saved/0", "∅", **{"result.call": "{receive}"})
    twice = summary(demo, "effect_demo:twice/1", "arg1.call")
    assert "callback parameter 1 maximum calls many" in twice, twice
    summary(demo, "effect_demo:invoke/0", "{receive}")
    summary(demo, "effect_demo:main/0", "{process,receive,send}")

    paths = dumps["effect_paths"]
    summary(paths, "effect_paths:format/2", "∅")
    summary(paths, "effect_paths:select/1", "∅", **{"result.field(2).call": "{receive}"})
    summary(paths, "effect_paths:launch/1", "{spawn}", child="{io,send}")
    summary(paths, "effect_paths:main/0", "{process,receive,send,spawn}", child="{io,send}")

    # Both instantiations use one Behaviour implementation. The actual callback
    # alone distinguishes their effects.
    sequence = dumps["sequence"]
    assert "instance sequence:chain/2 M=result:result/1" in sequence, sequence
    summary(sequence, "result:bind/2", "arg2.call")
    summary(sequence, "sequence:quiet/0", "∅")
    summary(sequence, "sequence:loud/0", "{process,send}")

    calls = dumps["calls"]
    quiet = summary(calls, "calls:ignore/1", "∅")
    assert "callback parameter 1 maximum calls 0" in quiet, quiet
    summary(calls, "calls:skip/0", "∅")
    summary(calls, "calls:quiet/0", "∅")
    summary(calls, "calls:loud/0", "{receive}")
    immediate = summary(calls, "calls:immediate/0", "{receive}")
    expressions(immediate, "action:pure", ["{receive}"])

    summary(dumps["direct"], "direct:mixed/1", "{receive}",
            **{"result.field(2).call": "{receive}", "result.field(3).call": "{process,send}"})
    returned = dumps["returned"]
    summary(returned, "returned:capture/1", "∅", **{"result.call": "arg1.call"})
    summary(returned, "returned:choose/1", "∅", **{"result.call": "{io,receive}"})
    summary(returned, "returned:pack/1", "∅", **{"result.field(1).call": "{io,receive}"})
    summary(returned, "returned:unused/0", "∅", **{"result.call": "{receive}"})
    summary(returned, "returned:field/1", "arg1.field(1).call")
    summary(returned, "returned:use/1", "{io,receive}")

    child = dumps["child"]
    summary(child, "child:start/0", "{spawn}", child="{io}")
    summary(child, "child:signal/1", "{spawn}", child="{io,send}")
    summary(child, "child:linked/0", "{process,spawn}", child="{io}")
    summary(child, "child:watched/0", "{fresh,process,spawn}", child="{io}")
    summary(child, "child:unknown/2", "{spawn}", child="⊤")
    routes = dumps["routes"]
    summary(routes, "routes:twice_delayed/0", "∅",
            **{"result.call": "∅", "result.result.call": "{io}"})
    summary(routes, "routes:call_delayed/0", "{io}")
    summary(routes, "routes:worker/0", "∅",
            **{"result.call": "{spawn}", "result.call.child": "{io}"})
    summary(routes, "routes:start/0", "{spawn}", child="{io}")
    summary(routes, "routes:wrap/1", "∅", **{"result.call": "{arg1.call,result.arg1.call}"})
    summary(routes, "routes:peek/1", "∅", **{"result.call": "arg1.field(2).call"})
    summary(routes, "routes:get/1", "arg1.map(atom/job).call")
    summary(routes, "routes:drive/1", "{spawn}", child="arg1.call")
    summary(routes, "routes:through/0", "{spawn}", child="{io}")
    summary(routes, "routes:exported/0", "{spawn}", child="{io,spawn}")
    applied = function(calls, "calls:twice/1")
    assert {"∅", "{receive}"} <= set(re.findall(
        r"^  effect context=\d+ now=(\S+)", applied, re.M)), applied
    # A recursive descent over opaque tuple projections must widen before
    # every possible path creates a separate callback context.
    tree = summary(dumps["tree"], "tree:tree/1", "∅", **{"result.call": "⊤"})
    counts = re.search(r"effect analysis contexts=(\d+) iterations=(\d+)", tree)
    assert counts and all(0 < int(value) < 32 for value in counts.groups()), tree

    summary(dumps["tree"], "tree:loop/0", "∅",
            **{"result.call": "∅", "result.result.call": "⊤"})
    bounce = summary(dumps["tree"], "tree:bounce/1", "arg1.call",
                     **{"arg1.call.arg1.call": "arg1.call.arg1.arg1.call",
                        "arg1.call.arg1.arg1.call.arg1.call": "⊤"})
    assert "recursive callback path" in bounce, bounce
    summary(dumps["tree"], "tree:go/0", "∅")

    latent = dumps["latent"]
    for name, expected in (("outer/1", "arg1.call"), ("nested/0", "{io}")):
        summary(latent, "latent:" + name, "∅",
                **{"result.call": "∅", "result.result.field(2).call": expected})
    summary(latent, "latent:finite/0", "∅", **{"result.call": "{io}"})
    packed = summary(latent, "latent:pack/1", "∅", **{"result.field(2).call": "{io}"})
    assert "result.field(1).call" not in packed, packed

    slots = dumps["result_slots"]
    for name, path in (("result", "field(2)"), ("result2", "map(atom/f)"), ("result3", "item")):
        field = f"result.{path}.call"
        summary(slots, f"result_slots:{name}/1", "arg1.call", **{field: "arg1." + field})
    summary(slots, "result_slots:wrap/1", "arg1.call",
            **{"result.field(2).field(2).call": "arg1.result.field(2).call"})
    summary(slots, "result_slots:apply_result/1", "{arg1.call,arg1.result.field(2).call}")
    print("PASS FX06–09 callback substitution, captures, result paths, child effects")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-effects-") as tmp:
        dumps = baseline(Path(tmp))
        static_shapes(Path(tmp), sys.argv[2:] == ["--baseline"])
        if sys.argv[2:] != ["--baseline"]:
            direct_effects(dumps)
            if sys.argv[2:] != ["--direct"]:
                higher_order(dumps)
