"""PM25–29. Check generated and explicit binds against each selected implementation."""

from itertools import product
import json
from pathlib import Path
import sys
from types import SimpleNamespace

from llvm_host import Host, check
from monad_fixtures import MONAD
from variant_local import excess, ir_cost, machine_code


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
         repeated/2, plain/1, nested/1, keep/1]).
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
    opt = json.loads((out / "steps.opt.json").read_text())
    tags = [abi["atoms"].get(atom, -1) for atom in ("missing", "pattern_mismatch", "later",
                                                  "translated")]
    host.link(root / "run", root / "host.o", *sorted(out.glob("*.o")),
              flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
    host.run(root / "run", kind, *map(str, tags))
    symbols = machine_code(tools, out / "steps.o")
    costs = {}
    for name in ("direct", "explicit", "statement", "field"):
        symbol = f"ebi_5_steps_{name}_2"
        measurement = symbols[symbol]
        costs[name] = {"machine": measurement["machine"], "bytes": len(measurement["code"]) // 2}
        for stage in ("before", "after"):
            row, = (r for r in opt[stage] if r["symbol"] == symbol)
            check(not row["indirect_calls"], row)
            costs[name][stage] = ir_cost(row)
    (out / "costs.json").write_text(json.dumps(costs, indent=2, sort_keys=True) + "\n")
    return costs


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[6:])
    tools = SimpleNamespace(objdump=sys.argv[5])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "host.o")
    (root / "monad.ebi").write_text(MONAD)
    (root / "marks.ebi").write_text(MARKS)
    for kind, level, inline in product(OPERATIONS, range(4), (False, True)):
        flags = [f"-O{level}"] + ([] if inline else ["--no-inline"])
        costs = exercise(host, root, tools, kind, flags)
        if level >= 2:
            for name in ("explicit", "statement", "field"):
                for stage in ("after", "machine"):
                    extra = excess(costs[name][stage], costs["direct"][stage])
                    check(not extra, (kind, flags, name, stage, extra, costs))


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve().parent / "monad-maybe-evidence")
