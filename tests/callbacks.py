#!/usr/bin/env python3
"""Callback contracts travel with actual values, including aliases and captures."""
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

EBI = Path(sys.argv[1]).resolve()
PRELUDE = """-module(callbacks).
-export([main/0]).
-check({[diff/1, one/0], [total]}).
-spec diff(fun(() -> ebi:nat())) -> ebi:nat(0).
diff(F) -> F() - F().
-spec one() -> ebi:nat().
one() -> 1.
-spec pop() -> non_neg_integer().
pop() -> receive zero -> 0; one -> 1 end.
"""
GENERIC = """-spec id(A) -> A.
id(A) -> A.
"""
RECURSIVE = """-spec first(fun(() -> ebi:nat()), non_neg_integer()) -> non_neg_integer().
first(F, N) -> second(F, N).
-spec second(fun(() -> ebi:nat()), non_neg_integer()) -> non_neg_integer().
second(F, 0) -> diff(F);
second(F, N) when N > 0 -> first(F, N - 1).
"""
HIGHER = """-spec via(fun((fun(() -> ebi:nat())) -> non_neg_integer()), fun(() -> ebi:nat()))
          -> non_neg_integer().
via(G, F) -> G(F).
"""
CAPTURE = """-spec capture(fun(() -> ebi:nat())) -> fun(() -> ebi:nat()).
capture(F) -> fun() -> F() end.
"""
BRANCH = """-spec choose(boolean()) -> fun(() -> ebi:nat()).
choose(B) -> case B of true -> fun one/0; false -> fun pop/0 end.
"""
MERGED = """-spec choose(boolean()) -> fun(() -> ebi:nat()).
choose(B) ->
    case B of true -> F = fun one/0; false -> F = fun pop/0 end,
    F.
"""
TOTAL_ONCE = """-total([just/1]).
-spec just(once(fun(() -> ebi:nat()))) -> ebi:nat().
just(F) -> F().
"""
ONCE = """-module(callbacks).
-spec use(once(fun(() -> integer())), boolean()) -> integer().
"""
RESOURCE = """-module(callbacks).
-spec inspect(borrow(buffer())) -> ok.
inspect(B) -> ebi_mem:read(B, 0, 0), ok.
-spec modify(borrow_mut(buffer())) -> ok.
modify(B) -> ebi_mem:write(B, 0, <<>>), ok.
-spec release(unique(buffer())) -> ok.
release(B) -> ebi_mem:free(B).
-spec invoke(fun((buffer()) -> ok), buffer()) -> ok.
invoke(F, B) -> F(B).
-spec invoke_write(fun((borrow_mut(buffer())) -> ok), borrow_mut(buffer())) -> ok.
invoke_write(F, B) -> F(B).
-spec invoke_take(fun((unique(buffer())) -> ok), unique(buffer())) -> ok.
invoke_take(F, B) -> F(B).
"""


def source(body, definitions=""):
    return PRELUDE + definitions + "-spec main() -> non_neg_integer().\nmain() -> " + body + ".\n"


def invoke(name, program, action="check", *flags, code=None, no_prover=False):
    path = root / "callbacks.ebi"
    path.write_text(program)
    env = os.environ.copy()
    if no_prover:
        env["EBI_ROCQ"] = str(root / "no-prover-for-runtime-code")
    run = subprocess.run([EBI, action, path, *flags], cwd=root, env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=45)
    output = run.stdout.strip()
    if run.returncode != (1 if code else 0) or (code and (
            not re.search(r"callbacks\.ebi:\d+:\d+: error: " + code + r"\b", output)
            or "internal error" in output.lower())):
        raise AssertionError(f"{name} expected {code or 'success'}, got {run.returncode}\n{output}\n{program}")
    print("PASS", name)
    return output


with TemporaryDirectory(prefix="ebi-callbacks-") as tmp:
    root = Path(tmp)
    for name, body, definitions in [
        ("aliased", "F = fun pop/0, diff(F)", ""),
        ("indirect", "D = fun diff/1, D(fun pop/0)", ""),
        ("generic", "diff(id(fun pop/0))", GENERIC),
        ("higher order", "via(fun diff/1, fun pop/0)", HIGHER),
        ("tuple", "{F, _} = {fun pop/0, fun one/0}, diff(F)", ""),
        ("projection", "diff(element(2, {ok, fun pop/0}))", ""),
        ("list", "[F|_] = [fun pop/0], diff(F)", ""),
        ("map", "#{fn := F} = #{fn => fun pop/0}, diff(F)", ""),
        ("branch", "diff(choose(false))", BRANCH),
        ("branch binding", "diff(choose(false))", MERGED),
        ("anonymous", "diff(fun() -> pop() end)", ""),
        ("anonymous receive", "diff(fun() -> receive one -> 1 end end)", ""),
        ("anonymous throw", "diff(fun() -> 1 div 0 end)", ""),
        ("captured match can fail", "X = one(), diff(fun() -> X = 2, 1 end)", ""),
        ("capture", "G = fun pop/0, diff(fun() -> G() end)", ""),
        ("returned closure", "diff(capture(fun pop/0))", CAPTURE),
        ("returned callback", "G = fun() -> fun pop/0 end, diff(G())", ""),
        ("once lacks totality", "just(fun pop/0)", TOTAL_ONCE),
        ("recursive group", "first(fun pop/0, 2)", RECURSIVE),
        ("pure can loop", "diff(fun forever/0)",
         "-check({forever/0, [pure]}).\n-spec forever() -> non_neg_integer().\nforever() -> forever().\n"),
    ]:
        output = invoke(name, source(body, definitions), code="E_TOTAL_CALLBACK")
        if not re.search(r"callbacks\.ebi:\d+:\d+: callback invoked here", output):
            raise AssertionError(f"{name}: missing invocation site\n{output}")

    invoke("public callback requirement", PRELUDE.replace("main/0", "diff/1"), code="E_CALLBACK_EXPORT")
    invoke("public callback escape", PRELUDE + """
-spec main() -> fun((fun(() -> ebi:nat())) -> non_neg_integer()).
main() -> fun diff/1.
""", code="E_TOTAL_CALLBACK")

    # Passing a function value is not equivalent to invoking it. Distinguish
    # independent instantiations of a generic identity, too.
    good = source("""ignore(fun pop/0),
          id(fun pop/0),
          {_, Good} = {fun pop/0, fun one/0},
          diff(id(Good)),
          diff(capture(fun one/0)),
          diff(fun() -> 1 end),
          X = one(), diff(fun() -> X end),
          just(fun one/0),
          via(fun diff/1, fun one/0),
          first(fun one/0, 2)""", GENERIC + CAPTURE + HIGHER + RECURSIVE + TOTAL_ONCE + """
-total([ignore/1]).
-spec ignore(fun(() -> ebi:nat())) -> ebi:nat().
ignore(_) -> 42.
""")
    # All call-site evidence must be checked before the model rejects the
    # once permission, which is outside the plain total callback fragment.
    unsupported = invoke("total once callback unsupported", good, code="E_ROCQ_UNSUPPORTED")
    assert "value type ebi:once(fun(() -> non_neg_integer()))" in unsupported, unsupported

    # The same alias, capture, once and recursion paths are checked under
    # purity with ordinary integer subtraction and no proof obligations.
    pure_callbacks = good.replace("[total]", "[pure]").replace(
        "-total([just/1]).", "-check({just/1,[pure]}).").replace(
        "-total([ignore/1]).", "-check({ignore/1,[pure]}).")
    pure_callbacks = pure_callbacks.replace("non_neg_integer().", "integer().").replace(
        "-> non_neg_integer()),", "-> integer()),").replace(
        "ebi:nat(0)", "integer()").replace("ebi:nat()", "integer()")
    dump = invoke("pure callback sources", pure_callbacks, "check",
                  "--dump-core", "--dump-runtime", no_prover=True)
    for expected in ("parameter 1 requires pure", "one/0 evidence pure", "maximum calls 0",
                     "maximum calls 1", "maximum calls many"):
        if expected not in dump:
            raise AssertionError(f"missing {expected!r} in dump\n{dump}")
    runtime = dump.split("runtime-core entry=", 1)[1]
    assert "call first -> callbacks:first/2" in runtime and "ref one -> callbacks:one/0" in runtime

    # Unbounded endpoints and array indices in ordinary callbacks must
    # preserve each invocation, including a directly applied reference.
    for domain in ("integer()", "non_neg_integer()", "neg_integer()"):
        program = f"""-module(callbacks).
-export([run/1]).
-check({{[id/1, run/1], [pure]}}).
-spec id({domain}) -> {domain}.
id(X) -> X.
-spec run({domain}) -> {domain}.
run(X) ->
    F = fun id/1,
    F((fun id/1)(X)).
"""
        dump = invoke(f"closed callback domain {domain}", program, "check",
                      "--dump-core", "--dump-runtime", no_prover=True)
        core, runtime = dump.split("runtime-core entry=", 1)
        assert core.count("callbacks:id/1 evidence pure invoked at") == 2, core
        assert runtime.count(" apply :: ") == 2, runtime

    program = """-module(callbacks).
-export([run/1]).
-check({[inspect/1, run/1], [pure]}).
-spec inspect(array(N,u32())) -> u32().
inspect(_) -> 3.
-spec run(array(N,u32())) -> u32().
run(A) ->
    F = fun inspect/1,
    F(A).
"""
    dump = invoke("array length without storage constraints", program, "check",
                  "--dump-core", "--dump-runtime", no_prover=True)
    core, runtime = dump.split("runtime-core entry=", 1)
    assert core.count("callbacks:inspect/1 evidence pure invoked at") == 1, core
    assert runtime.count(" apply :: ") == 1, runtime

    pure = """-module(callbacks).
-check({quot/2, [pure]}).
-spec quot(integer(), integer()) -> integer().
quot(X, Y) -> X div Y.
"""
    invoke("pure can throw", pure, no_prover=True)
    invoke("pure rejects effects", pure.replace("X div Y", "io:format(\"side effect\"), X div Y"),
           code="E_PURE", no_prover=True)
    invoke("pure callback", """-module(callbacks).
-check({apply_one/1, [pure]}).
-spec apply_one(fun(() -> integer())) -> integer().
apply_one(F) -> F().
-spec test() -> integer().
test() -> apply_one(fun() -> io:format("hi"), 1 end).
""", code="E_PURE_CALLBACK", no_prover=True)

    for name, body, code in [
        ("once unused", "use(_, _) -> 0.", None),
        ("once branches", "use(F, B) -> case B of true -> F(); false -> F() end.", None),
        ("once aliases", "use(F, _) -> G = F, F(), G().", "E_ONCE"),
        ("once forwarding", """use(F, _) -> twice(F).
-spec twice(fun(() -> integer())) -> integer().
twice(F) -> F(), F().""", "E_ONCE"),
        ("once closure", "use(F, _) -> G = fun() -> F() end, G(), G().", "E_ONCE"),
        ("once recursive", "use(F, true) -> F(), use(F, false); use(F, false) -> F().", "E_ONCE"),
    ]:
        invoke(name, ONCE + body + "\n", code=code, no_prover=True)

    # The transfer convention is part of the fixed callback signature.
    # Explicit read-only and default read-only are the same convention.
    modes = ("invoke", "invoke_write", "invoke_take")
    targets = ("inspect", "modify", "release")
    for i, receiver in enumerate(modes):
        for j, target in enumerate(targets):
            test = f"-spec use(unique(buffer())) -> ok.\nuse(B) -> {receiver}(fun {target}/1, B).\n"
            invoke(f"{receiver} with {target}", RESOURCE + test,
                   code=None if i == j else "E_CALLBACK_PERMISSION", no_prover=True)
    for name, test in [
        ("callback return", """-spec choose(boolean()) -> fun((buffer()) -> ok).
choose(B) -> case B of true -> fun inspect/1; false -> fun release/1 end."""),
        ("hidden callback escape", """-export([main/0]).
-spec main() -> term().
main() -> fun release/1."""),
        ("opaque callback input", """-spec leak(term()) -> ok.
leak(X) -> self() ! X, ok.
-spec use(unique(buffer())) -> ok.
use(B) -> invoke(fun leak/1, B)."""),
        ("opaque callback output", """-spec new() -> buffer().
new() -> {ok,B} = ebi_mem:alloc(1), B.
-spec wrap() -> fun(() -> term()).
wrap() -> fun new/0."""),
        ("map callback mode", """-spec wrap() -> #{f := fun((buffer()) -> ok)}.
wrap() -> #{f => fun release/1}."""),
        ("union callback mode", """-spec wrap() -> none | {ok,fun((buffer()) -> ok)}.
wrap() -> {ok,fun release/1}."""),
        ("indirect mode", """-spec use(unique(buffer())) -> ok.
use(B) -> G = fun invoke/2, G(fun modify/1, B)."""),
        ("generic mode", GENERIC + """-spec use(unique(buffer())) -> ok.
use(B) -> invoke(id(fun modify/1), B)."""),
    ]:
        invoke(name, RESOURCE + test + "\n", code="E_CALLBACK_PERMISSION", no_prover=True)

    invoke("explicit local read result", RESOURCE + """
-spec recv(local(buffer())) -> local(borrow(buffer())).
recv(B) -> B.
-spec wrap() -> fun((local(buffer())) -> local(buffer())).
wrap() -> fun recv/1.
""", no_prover=True)

    for argument, code in [("fun(() -> ok)", "E_ONCE"), ("once(fun(() -> ok))", None)]:
        invoke("forward once to " + argument, f"""-module(callbacks).
-spec use(fun(({argument}) -> ok), once(fun(() -> ok))) -> ok.
use(F,G) -> F(G).
""", code=code, no_prover=True)

    invoke("forward captured once", """-module(callbacks).
-spec use(fun((fun(() -> ok)) -> ok), once(fun(() -> ok))) -> ok.
use(F,G) -> F(fun() -> G() end).
""", code="E_ONCE", no_prover=True)

    checked = """-module(callbacks).
-export_ebi([secret/0]).
-spec secret() -> ok.
secret() -> ok.
"""
    (root / "outside.hrl").write_text("-spec outside:save(term()) -> ok.\n")
    for name, body in [
        ("return", "fun secret/0"),
        ("tuple", "{ok, fun secret/0}"),
        ("list", "[fun secret/0]"),
        ("map", "#{cb => fun secret/0}"),
        ("map key", "#{fun secret/0 => ok}"),
        ("captured", "F = fun secret/0, fun() -> F() end"),
        ("returned inner", "fun() -> fun secret/0 end"),
        ("sent", "self() ! fun secret/0, ok"),
        ("throw", "throw(fun secret/0)"),
        ("external", "outside:save(fun secret/0)"),
    ]:
        program = checked + f"""-include("outside.hrl").
-export([main/0]).
-spec main() -> term().
main() -> {body}.
"""
        invoke("checked reference " + name, program, code="E_CHECKED_ENTRY", no_prover=True)
    invoke("checked reference untrusted callback", checked + """
-export([leak/1]).
-spec leak(fun((fun(() -> ok)) -> ok)) -> ok.
leak(F) -> F(fun secret/0).
""", code="E_CHECKED_ENTRY", no_prover=True)
    (root / "provider.ebi").write_text(checked.replace("-module(callbacks).", "-module(provider)."))
    local = checked + """
-export([main/0]).
-spec main() -> ok.
main() -> F = fun secret/0, F(), call(fun provider:secret/0).
-spec call(fun(() -> ok)) -> ok.
call(F) -> F().
"""
    checked_calls = invoke("checked reference same batch", local, "check", "--dump-runtime",
                           no_prover=True)
    for mark in ("ref secret -> callbacks:secret/0", "provider:secret/0",
                 "apply :: ok", "call call -> callbacks:call/1"):
        assert mark in checked_calls, checked_calls

    # Widen projections in recursive groups without dropping possible targets.
    invoke("growing aggregate", """-module(callbacks).
-spec loop(A) -> ok.
loop(F) -> loop({F,F}).
""", no_prover=True)

    nested_once = """-module(callbacks).
-spec use({once(fun(() -> ok)), once(fun(() -> ok))}) -> ok.
"""
    invoke("independent once fields", nested_once + "use({F,G}) -> F(), G().\n", no_prover=True)
    invoke("same once field", nested_once + "use({F,_}) -> F(), F().\n",
           code="E_ONCE", no_prover=True)
    invoke("list once field", """-module(callbacks).
-spec use([once(fun(() -> ok))]) -> ok.
use([]) -> ok;
use([F|_]) -> F(), F().
""", code="E_ONCE", no_prover=True)
    invoke("map once field", """-module(callbacks).
-spec use(#{f := once(fun(() -> ok))}) -> ok.
use(#{f := F}) -> F(), F().
""", code="E_ONCE", no_prover=True)
