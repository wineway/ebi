"""FX12–13. A bound on immediate effects is only one part of a contract."""

from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from effects import function, invoke, summary


LIMITS = """-module(limits).
-check({[quot/2,loop/0,empty/1], [pure]}).
-spec quot(integer(),integer()) -> integer().
quot(X,Y) -> X div Y.
-spec loop() -> integer().
loop() -> loop().
-spec empty(array(0,u8())) -> array(0,u8()).
empty(A) -> ebi_array:map(fun dirty/1,A).
-spec dirty(u8()) -> u8().
dirty(X) -> self() ! touched, X.
-spec pass(unique(buffer())) -> buffer().
pass(B) -> B.
-spec cleanup(unique(buffer())) -> ok.
cleanup(_) -> ok.
"""

BOUNDARY = """-module(boundary).
-include("outside.hrl").
-export_ebi([use/1,secret/0]).
-check({[use/1,saved/0], [pure]}).
-spec use(fun(() -> integer())) -> integer().
use(F) -> F().
-spec saved() -> fun(() -> integer()).
saved() -> fun outside:answer/0.
-spec secret() -> integer().
secret() -> 1.
-spec ordinary() -> integer().
ordinary() -> outside:answer().
"""


def check(root, module, source, error=None):
    filename = module + ".ebi"
    (root / filename).write_text(source)
    return invoke(root, "check", filename, "--dump-core", "--dump-runtime", error=error)


def limits(root, baseline):
    # The loop is inspected only. Both pure bodies survive runtime lowering.
    core, runtime = check(root, "limits", LIMITS).split("runtime-core entry=")
    for name, risk in (("quot/2", "may_throw"), ("loop/0", "may_diverge")):
        body = function(core, "limits:" + name)
        assert "verified pure" in body and f"{risk}=1" in body, body
        assert f"  function limits:{name} " in runtime, runtime
    assert re.search(r"binary_op div .* throw=1 ", runtime), runtime
    # Pure calls keep their conservative suspend flag in shared Runtime IR.
    assert re.search(r"call loop -> limits:loop/0 .* suspend=1 ", runtime), runtime
    check(root, "limits", LIMITS + "-total([quot/2]).\n",
          error="E_ROCQ_UNSUPPORTED")

    # The zero-length array never invokes dirty. Resource signatures retain
    # their own restrictions even when the body merely forwards ownership.
    check(root, "limits", LIMITS.replace("array(0,", "array(1,"), error="E_PURE_CALLBACK")
    for name in ("pass", "cleanup"):
        check(root, "limits", LIMITS + f"-check({{{name}/1, [pure]}}).\n", error="E_PURE")
    if not baseline:
        for name in ("quot/2", "loop/0", "empty/1", "pass/1"):
            summary(core, "limits:" + name, "∅")
        summary(core, "limits:cleanup/1", "{drop}")
    print("PASS FX12 purity, throwing, divergence, suspension and ownership")


def boundary(root, baseline):
    core, runtime = check(root, "boundary", BOUNDARY).split("runtime-core entry=")
    assert "callback parameter 1 requires pure" in function(core, "boundary:use/1"), core
    assert re.search(r" apply :: integer\(\) .* suspend=1 ", runtime), runtime
    if not baseline:
        summary(core, "boundary:use/1", "arg1.call")
        summary(core, "boundary:saved/0", "∅", **{"result.call": "⊤"})
        summary(core, "boundary:ordinary/0", "⊤")

    def ordinary(expr):
        return BOUNDARY.replace("outside:answer().", expr + ".")

    check(root, "boundary", BOUNDARY.replace("-export_ebi", "-export"), error="E_CALLBACK_EXPORT")
    check(root, "boundary", ordinary("apply(boundary,secret,[])"), error="E_CHECKED_ENTRY")
    check(root, "boundary", ordinary("use(outside:factory())"), error="E_UNTRUSTED_FACT")
    pure = "-check({ordinary/0, [pure]}).\n"
    known = check(root, "boundary", ordinary("use(fun secret/0)") + pure)
    if not baseline:
        summary(known, "boundary:ordinary/0", "∅")
    check(root, "boundary", BOUNDARY + pure, error="E_PURE")
    check(root, "boundary", ordinary("F = saved(), F()") + pure, error="E_PURE_CALLBACK")
    print("PASS FX13 external references, symbolic callbacks and checked entries")


def callback_paths(root, baseline):
    def deep(item):
        return "{" * 13 + item + "}" * 13

    # A finite type path, a repeated closure capture and alternative field
    # positions must all carry the obligation back to the supplied function.
    cases = [
        ("deep13", "use/1", "arg1" + ".field(1)" * 13 + ".call", f"""
-spec use({deep("fun(() -> integer())")}) -> integer().
use({deep("F")}) -> F().
-spec main() -> integer().
main() -> use({deep("fun value/0")}).
"""),
        ("rewrap", "wrap/2", "arg2.call", """
-spec wrap(integer(),fun(() -> integer())) -> integer().
wrap(0,F) -> F();
wrap(N,F) -> wrap(N-1,fun() -> F() end).
-spec main() -> integer().
main() -> wrap(3,fun value/0).
"""),
        ("union_multi", "test/1",
         "{arg1.call,arg1.result.field(2).field(1).call,arg1.result.field(2).field(2).call}", """
-type choice() :: {a,{ok,fun(() -> integer())}} | {b,{fun(() -> integer()),ok}}.
-spec id(A) -> A.
id(X) -> X.
-spec test(fun(() -> choice())) -> integer().
test(F) ->
    case F() of
        {a,{ok,H}} -> A = id(H), A();
        {b,{J,ok}} -> B = id(J), B()
    end.
-spec choose(boolean()) -> choice().
choose(true) -> {a,{ok,fun value/0}};
choose(false) -> {b,{fun() -> 23 end,ok}}.
-spec main() -> integer().
main() -> test(fun() -> choose(true) end).
"""),
    ]
    for module, target, now, body in cases:
        source = f"""-module({module}).
-export([main/0]).
-check({{{target},[pure]}}).
-spec value() -> integer().
value() -> 42.
""" + body
        core = check(root, module, source)
        error = check(root, module, source.replace("-> 42.", '-> io:format("dirty"), 42.'),
                      error="E_PURE_CALLBACK")
        assert "io:format" in error and "callback invoked here" in error, error
        if not baseline:
            summary(core, f"{module}:{target}", now)
            summary(core, f"{module}:main/0", "∅")
    print("PASS FX12 deep, recursive and union callback requirements")


NESTED = """-module(nested).
-include("outside.hrl").
-type cb() :: fun(() -> integer()).
-type factory() :: fun(() -> cb()).
-spec pick(fun(() -> error | {ok,factory()})) -> factory().
pick(F) -> case F() of {ok,G} -> G; error -> fun() -> fun() -> 1 end end end.
-spec make() -> error | {ok,factory()}.
make() -> {ok,fun() -> fun() -> io:format("dirty"), 2 end end}.
-spec use() -> integer().
use() -> A = pick(fun make/0), B = A(), B().
-spec join(boolean(),factory(),cb()) -> factory().
join(true,F,_) -> F;
join(false,_,G) -> fun() -> G end.
-spec collapse(cb() | {ok,cb()}) -> cb().
collapse({ok,F}) -> F;
collapse(F) -> F.
-spec get() -> factory().
get() -> fun outside:factory/0.
-spec external(boolean()) -> factory().
external(true) -> fun outside:factory/0;
external(false) -> fun() -> fun() -> 1 end end.
"""


def nested_results(root, baseline):
    core = check(root, "nested", NESTED)
    if not baseline:
        summary(core, "nested:pick/1", "arg1.call",
                **{"result.call": "arg1.result.field(2).call",
                   "result.result.call": "arg1.result.field(2).result.call"})
        summary(core, "nested:use/0", "{io}")
        # The alternate branch's F cannot be captured by the closure over G.
        joined = summary(core, "nested:join/3", "∅",
                         **{"result.call": "arg2.call",
                            "result.result.call": "{arg2.result.call,arg3.call}"})
        assert "result.result.result.call" not in joined, joined
        collapsed = summary(core, "nested:collapse/1", "∅",
                            **{"result.call": "{arg1.call,arg1.field(2).call}"})
        assert "result.field(" not in collapsed, collapsed
        for target in ("get/0", "external/1"):
            summary(core, "nested:" + target, "∅",
                    **{"result.call": "⊤", "result.result.call": "⊤"})
    print("PASS FX13 nested results, branch captures and external closures")


def recursive_contexts(root):
    # The v1 engine enumerates a distinct call context for every sequence
    # of branch choices. Do not run these growth cases in baseline mode.
    body = """-module(recursive).
-check({step/2,[pure]}).
-spec step(integer(),fun(() -> integer())) -> integer().
step(0,F) -> F();
step(1,F) -> step(0,fun() -> F() end);
step(2,F) -> step(1,fun() -> F() end);
step(3,F) -> step(2,fun() -> F() end);
step(N,F) -> step(N-1,fun() -> F() end).
-spec value() -> integer().
value() -> 42.
-spec main() -> integer().
main() -> step(3,fun value/0).
-spec box(integer(),term()) -> term().
box(0,X) -> X;
box(1,X) -> box(0,{X,ok});
box(N,X) -> box(N-1,{ok,X}).
"""
    core = check(root, "recursive", body)
    step = summary(core, "recursive:step/2", "arg2.call")
    summary(core, "recursive:main/0", "∅")
    box = summary(core, "recursive:box/2", "∅",
                  **{"result.field(1).call": "⊤", "result.field(2).call": "⊤"})
    for function_body, limit in ((step, 1024), (box, 32)):
        counts = re.search(r"effect analysis contexts=(\d+) iterations=(\d+)", function_body)
        assert counts and int(counts[1]) < limit and int(counts[2]) < 32, counts
    dirty = body.replace("-> 42.", '-> io:format("called"), 42.')
    check(root, "recursive", dirty, error="E_PURE_CALLBACK")
    changed = check(root, "recursive", dirty.replace("-check({step/2,[pure]}).", ""))
    summary(changed, "recursive:main/0", "{io}")
    print("PASS FX08 recursive closure and opaque tuple growth")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-fx-purity-") as tmp:
        baseline = sys.argv[2:] == ["--baseline"]
        root = Path(tmp)
        (root / "outside.hrl").write_text(
            "-spec outside:answer() -> integer().\n"
            "-spec outside:factory() -> fun(() -> integer()).\n")
        limits(root, baseline)
        boundary(root, baseline)
        callback_paths(root, baseline)
        nested_results(root, baseline)
        if not baseline:
            recursive_contexts(root)
