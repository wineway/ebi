"""PM25–29. Check generated and explicit binds against each selected implementation."""

from itertools import product
import json
from pathlib import Path
import sys
from types import SimpleNamespace

from llvm_host import Host, check
from monad_fixtures import MONAD
from monad_costs import compare, measure
from variant_local import cases


MARKS = """-module(marks).
-export_ebi([event/1]).
-spec event(u32()) -> ok.
event(N) -> {ok, B} = heap:zalloc(N), ebi_mem:free(B).
"""
OUTCOME = """-module(outcome).
-behaviour(monad, [result/1]).
-export_ebi([pure/1, bind/2, fail/1]).
-export_type([result/1]).
-type result(A) :: {error, atom()} | {ok, A}.

-spec pure(A) -> result(A).
pure(X) -> marks:event(6), {ok, X}.

-spec fail(atom()) -> result(A).
fail(Why) -> marks:event(3), {error, Why}.

-spec bind(result(A), fun((A) -> result(B))) -> result(B).
bind({error, Why}, _) -> {error, Why};
bind({ok, X}, F) -> BODY.
"""
OPERATIONS = {
    "standard": "F(X)",
    "redirect": "marks:event(5), case F(X) of {error, _} -> {error, translated}; R -> R end",
    "repeat": "marks:event(5), case F(X) of {error, _} -> F(X); R -> R end",
}
PROGRAM = """-module(steps).
-export([direct/2, explicit/2, statement/2, field/2, chain/1, version/1, compare/2, shadow/2,
         repeated/2, plain/1, nested/1, keep/1, skipped/1, projected/1]).
-record(r, {t :: i32(), other :: i32()}).

-spec permitted(i32()) -> boolean().
permitted(N) -> marks:event(7), N =/= -1.
-spec source(i32()) -> outcome:result(i32()).
source(I) ->
    marks:event(1),
    case I of 0 -> {error, missing}; _ -> {ok, I} end.
-spec gate(i32()) -> boolean().
gate(I) -> marks:event(2), I =/= 1.
-spec save(i32(), i32()) -> outcome:result(i32()).
save(I, D) ->
    marks:event(4),
    _ = 1 div D,
    case I of 2 -> {error, later}; _ -> {ok, D} end.

-spec direct(i32(), i32()) -> outcome:result(i32()).
direct(I, D) ->
    case permitted(I) of
        false -> outcome:fail(pattern_mismatch);
        true -> case source(I) of
            {error, Why} -> {error, Why};
            {ok, X} -> DIRECT
        end
    end.

-spec explicit(i32(), i32()) -> outcome:result(i32()).
explicit(I, D) ->
    case permitted(I) of
        false -> outcome:fail(pattern_mismatch);
        true -> outcome:bind(source(I), fun(X) -> REST end)
    end.

-spec statement(i32(), i32()) -> outcome:result(i32()).
statement(I, D) ->
    maybe
        true ?= permitted(I),
        A <- I,
        X ?= source(A),
        Y <- X,
        true ?= gate(Y),
        save(Y, D)
    end.

-spec field(i32(), i32()) -> outcome:result(i32()).
field(I, D) ->
    R = #r{t = I, other = D},
    maybe
        true ?= permitted(I),
        R := R#r{t <- source(R#r.t)},
        R := R#r{t <- R#r.t},
        true ?= gate(R#r.t),
        save(R#r.t, R#r.other)
    end.

-spec skipped(i32()) -> outcome:result(i32()).
skipped(I) ->
    R = #r{t = I, other = 1},
    maybe
        true ?= false,
        R := R#r{t <- begin source(R#r.t) end},
        save(R#r.t, R#r.other)
    end.

-spec wrap(A) -> M(A) when M :: monad().
wrap(V) -> M:pure(V).
-spec projected(i32()) -> outcome:result(i32()).
projected(I) ->
    R = #r{t = I, other = 1},
    maybe
        true ?= false,
        R := R#r{t <- map_get(k, #{k => wrap(R#r.t)})},
        save(R#r.t, R#r.other)
    end.

-spec chain(i32()) -> outcome:result(i32()).
chain(I) ->
    maybe A <- source(I), B ?= source(A), C <- source(B), D <- source(C), {ok, D} end.

-spec version(i32()) -> i32().
version(I) ->
    Saved = fun() -> I end,
    {ok, New} = maybe X <- source(2), I := X, {ok, I} end,
    2 = New, I = Saved(), I.

-spec compare(i32(), i32()) -> outcome:result(i32()).
compare(I, D) -> maybe I ?= source(D), {ok, I} end.
-spec shadow(i32(), i32()) -> outcome:result(i32()).
shadow(I, D) -> maybe I <- source(D), {ok, I} end.
-spec repeated(i32(), i32()) -> outcome:result(i32()).
repeated(I, D) -> maybe X <- source(D), {I, I} <- {I, X}, {ok, I} end.

-spec plain(i32()) -> outcome:result(i32()).
plain(I) -> maybe X <- source(I), Y <- X, outcome:pure(Y) end.
-spec nested(i32()) -> outcome:result(i32()).
nested(I) -> maybe X <- source(I), Y = maybe 42 ?= X, 42 end, {ok, Y} end.
-spec whole(T) -> T.
whole(X) -> maybe X1 ?= X, X1 end.
-spec keep(i32()) -> outcome:result(i32()).
keep(I) -> whole(source(I)).
"""
REST = "case gate(X) of false -> outcome:fail(pattern_mismatch); true -> save(X, D) end"


def exercise(host, root, tools, kind, flags):
    src = root / "steps.ebi"
    direct = OPERATIONS[kind].replace("F(X)", REST)
    src.write_text(PROGRAM.replace("DIRECT", direct).replace("REST", REST))
    (root / "outcome.ebi").write_text(OUTCOME.replace("BODY", OPERATIONS[kind]))
    out = root / kind / "-".join(flags)
    dump = host.run(host.ebi, "build", src, *flags, "--emit-llvm", "--opt-report", "--dump-core",
                    "--dump-runtime", "-o", out)
    (out / "checked.txt").write_text(dump)
    abi = json.loads((out / "steps.abi.json").read_text())
    tags = [abi["atoms"].get(atom, -1) for atom in ("missing", "pattern_mismatch", "later",
                                                  "translated")]
    host.link(root / "run", root / "host.o", *sorted(out.glob("*.o")),
              flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
    host.run(root / "run", kind, *map(str, tags))
    pairs = dict.fromkeys(("explicit", "statement", "field"), "direct")
    compare(tools, out, "steps", pairs)
    # The discarded source and projected producer both select fail/1.
    # Neither the map nor an extra bind should survive at any level.
    skipped = measure(tools, out, "steps", ("skipped", "projected"), arity=1)
    check(skipped["skipped"] == skipped["projected"], (out, skipped))


def journal(host, root, tools):
    # No Option/Result shape and no law declarations. The implementation
    # combines state after the call and has its own observable operations.
    tests = Path(__file__).parent
    host.compile(tests / "llvm_journal.cpp", root / "journal.o")
    for name in ("journal.ebi", "ledger.ebi"):
        (root / name).write_bytes((tests / "variants" / name).read_bytes())
    pairs = dict.fromkeys(("explicit", "statement", "field", "chain"), "direct")
    pairs.update(mapped="direct_map", applied="direct_ap")
    for level, inline in product(range(4), (False, True)):
        flags = [f"-O{level}"] + ([] if inline else ["--no-inline"])
        out = root / "journal" / "-".join(flags)
        dump = host.run(host.ebi, "build", root / "ledger.ebi", *flags, "--emit-llvm",
                        "--opt-report", "--allocation-report", "--dump-core", "--dump-runtime",
                        "-o", out)
        (out / "checked.txt").write_text(dump)
        for op in ("map", "ap", "bind", "pure"):
            check(f"instance journal:{op}/" in dump, op)
        host.link(root / "run", root / "journal.o", *sorted(out.glob("*.o")),
                  flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
        host.run(root / "run")
        compare(tools, out, "ledger", pairs)


def dispatch(host, root, tools):
    # Both status arms mark the same event before the custom operation
    # translates an error or runs the continuation twice. The control
    # spells the common event once, after evaluating both arguments.
    tests = Path(__file__).parent
    src = root / "dispatch.ebi"
    src.write_bytes((tests / "variants/dispatch.ebi").read_bytes())
    impl = OUTCOME.replace("-> {error, Why};", "-> marks:event(5), {error, translated};")
    (root / "outcome.ebi").write_text(impl.replace("BODY", "marks:event(5), F(X), F(X)"))
    host.compile(tests / "llvm_dispatch.cpp", root / "dispatch.o")
    for level, inline in product(range(4), (False, True)):
        pairs = dict.fromkeys(("explicit", "statement", "field"), "direct")
        if inline:
            pairs["direct"] = "unwrapped"
        flags = [f"-O{level}"] + ([] if inline else ["--no-inline"])
        out = root / "dispatch" / "-".join(flags)
        host.run(host.ebi, "build", src, *flags, "--emit-llvm", "--opt-report", "-o", out)
        abi = json.loads((out / "dispatch.abi.json").read_bytes())
        host.link(root / "run", root / "dispatch.o", *sorted(out.glob("*.o")),
                  flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
        host.run(root / "run", str(abi["atoms"]["translated"]), str(abi["status"]["case_clause"]),
                 str(abi["atoms"]["missing"]))
        costs = compare(tools, out, "dispatch", pairs)
        for name, row in costs.items():
            targets = row["before_targets"]
            check(targets["ebi_8_dispatch_source_1"] == int(not inline)
                  and targets["ebi_5_marks_event_1"] == 2 + int(inline)
                  and targets["ebi_8_dispatch_next_1"] == 2, (out, name, row))


def identity(host, root, tools, effects):
    tests = Path(__file__).parent
    source = (tests / "variants/identity_cost.ebi").read_text()
    impl = (tests / "variants/plainid.ebi").read_text()
    pairs = dict.fromkeys(("via_hkt", "explicit", "statement", "field", "mapped", "applied"),
                          "direct")
    if effects:
        impl = impl.replace("-> X.", "-> marks:event(6), X.")
        impl = impl.replace("-> F(X).", "-> marks:event(5), F(X).")
        # The derived ap binds the function before mapping the input.
        source = source.replace("direct/1,", "direct/1, direct_ap/1,")
        source = source.replace("direct(X) -> X > 0.", """direct(X) ->
    marks:event(6), marks:event(5), V = X > 0, marks:event(6), V.
-spec direct_ap(i32()) -> boolean().
direct_ap(X) ->
    marks:event(6), marks:event(5), marks:event(5), V = X > 0, marks:event(6), V.""")
        pairs["applied"] = "direct_ap"
    work = root / ("identity-effects" if effects else "identity")
    work.mkdir(exist_ok=True)
    src = work / "identity_cost.ebi"
    src.write_text(source)
    (work / "plainid.ebi").write_text(impl)
    (work / "monad.ebi").write_text(MONAD)
    (work / "marks.ebi").write_text(MARKS)
    host.compile(tests / "llvm_identity.cpp", work / "host.o", f"-DEFFECTS={int(effects)}")
    values = [str(x) for x, in cases(1)]

    def build(out, *flags):
        host.run(host.ebi, "build", src, *flags, "--emit-llvm", "--opt-report", "-o", out)
        host.link(work / "run", work / "host.o", *sorted(out.glob("*.o")),
                  flags=["-Wl,--wrap=ebi_rt_v1_alloc"] if effects else [])
        host.run(work / "run", *values)

    def check_producers(out, expand):
        # Only the mixed helper has a normal return that bypasses pure/1.
        info = json.loads((out / "identity_cost.opt.json").read_bytes())
        prefix = "ebi_13_identity_cost_"
        for name, source_name in (("argument", "argument"), ("result", "result"),
                                  ("joined", "join"), ("guarded", "guard"), ("mixed", "mixed")):
            row, = (r for r in info["before"] if r["symbol"] == prefix + name + "_1")
            call = prefix + "by_" + source_name + "_1"
            check(row["direct_calls"].count(call) == (not expand or name == "mixed"), row)

    for level, inline in product(range(4), (False, True)):
        flags = [f"-O{level}"] + ([] if inline else ["--no-inline"])
        out = work / "-".join(flags)
        build(out, *flags)
        check_producers(out, inline)
        controls = dict(pairs)
        if inline:
            controls.update(argument="direct", result="direct")
        costs = compare(tools, out, "identity_cost", controls, arity=1)
        if not effects:
            for cost in costs.values():
                check(not cost["before_targets"] and not cost["after_targets"], cost)
    if not effects:
        # Without normalization the explicitly named helpers stay out of
        # line. Neither a matching scalar layout nor a symbol name suffices.
        out = work / "disabled"
        build(out, "-O0", "--no-inline", "--no-monad-normalization")
        check_producers(out, False)
        normal = work / "disabled-inline"
        build(normal, "-O0", "--no-monad-normalization")
        check_producers(normal, False)
        info = json.loads((out / "identity_cost.opt.json").read_bytes())
        prefix = "ebi_13_identity_cost_"
        row, = (r for r in info["before"] if r["symbol"] == prefix + "via_hkt_1")
        check(row["direct_calls"] == [prefix + "start_1", prefix + "next_1"], row)


def introduction_budget(host, root):
    work = root / "identity-budget"
    work.mkdir(exist_ok=True)
    (work / "monad.ebi").write_text(MONAD)
    (work / "plainid.ebi").write_bytes((Path(__file__).parent / "variants/plainid.ebi").read_bytes())
    source = work / "budget.ebi"
    # One parameter, three terms in V=X and four in the final pure(V)
    # including the body of pure/1. Each occurrence of inner(V) costs
    # seven more terms. An additional read of V crosses the limit of 64.
    items = "inner(V), " * 8
    source.write_text(f"""-module(budget).
-export([edge/1, over/1]).
-spec inner(i32()) -> plainid:identity(i32()).
inner(X) -> plainid:pure(X).
-spec exact(i32()) -> plainid:identity(i32()).
exact(X) -> V = X, {items}plainid:pure(V).
-spec extra(i32()) -> plainid:identity(i32()).
extra(X) -> V = X, {items}V, plainid:pure(V).
-spec edge(i32()) -> i32().
edge(X) -> plainid:bind(exact(X), fun(Y) -> plainid:pure(Y) end).
-spec over(i32()) -> i32().
over(X) -> plainid:bind(extra(X), fun(Y) -> plainid:pure(Y) end).
""")
    for inline in (False, True):
        out = work / f"inline-{int(inline)}"
        flags = [] if inline else ["--no-inline"]
        host.run(host.ebi, "build", source, "-O0", *flags, "--emit-llvm", "--opt-report", "-o", out)
        info = json.loads((out / "budget.opt.json").read_bytes())
        calls = {row["symbol"]: row["direct_calls"] for row in info["before"]}
        check(calls["ebi_6_budget_edge_1"] == ([] if inline else ["ebi_6_budget_exact_1"]), calls)
        check(calls["ebi_6_budget_over_1"] == ["ebi_6_budget_extra_1"], calls)


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[6:])
    tools = SimpleNamespace(objdump=sys.argv[5])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "host.o")
    (root / "monad.ebi").write_text(MONAD)
    (root / "marks.ebi").write_text(MARKS)
    for kind, level, inline in product(OPERATIONS, range(4), (False, True)):
        flags = [f"-O{level}"] + ([] if inline else ["--no-inline"])
        exercise(host, root, tools, kind, flags)
    journal(host, root, tools)
    dispatch(host, root, tools)
    introduction_budget(host, root)
    for effects in (False, True):
        identity(host, root, tools, effects)


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve().parent / "monad-maybe-evidence")
