#!/usr/bin/env python3
"""R02 checks for tuple lowering, projection, equality and native ABI field order."""

import argparse
import re

from frontend_cases import (Suite, artifacts, call_targets, executable, proof_enabled, require, run_scalar,
                            runtime_function)
from repair.check import evidence


SHAPES = """-module(shapes).
-export([main/0]).
-total([main/0, swap/1, view/1, single/1, pair/1, zero/0, call/1]).
-spec swap({integer(), integer()}) -> {integer(), integer()}.
swap({X,Y}) -> {Y,X}.
-spec view({{integer()}, {integer(), integer()}, {}}) -> {integer(), integer(), integer()}.
view({{X},{Y,Z},{}}) -> {X,Y,Z}.
-spec single(integer()) -> {integer()}.
single(X) -> {X}.
-spec pair(integer()) -> {integer(), integer()}.
pair(X) -> {X, X+1}.
-spec zero() -> ebi:nat(0).
zero() -> 0.
-spec call(fun(() -> non_neg_integer())) -> non_neg_integer().
call(F) -> F().
-spec main() ->
    {{}, {integer()}, {{integer()}}, {integer(), integer(), integer()},
     {integer(), {integer(), integer()}},
     {boolean(), boolean(), boolean(), boolean(), boolean(), boolean()},
     {integer(), integer(), integer(), integer(), integer(), integer(), integer()},
     {integer(), integer(), integer()}}.
main() ->
    {{A},{B,C},{}} = {{1}, {2,3}, {}},
    X = view({{A}, {B, C}, {}}),
    Y = swap({B,C}),
    {{}, single(1), {single(1)}, X, {A, pair(2)},
     {{} == {}, {} =/= {{}}, pair(2) =/= Y, pair(2) == {2,3}, {a,b} /= {b,a},
      {<<1>>, [1], []} == {<<1>>, [1], []}},
     {tuple_size({}), size(<<1, 2>>), tuple_size(X), size(single(1)), element(1, Y),
      element(2, X), element(2, element(2,{0, pair(2)}))},
     {zero(), call(fun zero/0), call(fun() -> 42 end)}}.
"""

FORWARDED = """-module(forwarded).
-export([main/0]).
-total([eq/2,wrapped/2,shape/1,compare/2,generic/3,zero/0,main/0]).
-spec eq({A},{A}) -> boolean().
eq(L,R) -> L =:= R.
-spec wrapped({B},{B}) -> boolean().
wrapped(L,R) -> eq(L,R).
-spec shape({A}) -> boolean().
shape(T) -> is_tuple(T).
-spec compare({K,V},K) -> boolean().
compare({X,_},Y) -> eq({X},{Y}).
-spec generic(Guard,T,T) -> boolean().
generic(G,L,R) -> compare({L,G},R).
-spec zero() -> integer().
zero() -> 0.
-spec main() -> {boolean(),boolean(),boolean(),boolean(),boolean()}.
main() -> {eq({1},{2}),wrapped({1},{1}),shape({fun zero/0}),generic(fun zero/0,1,1),eq({{1}},{{1}})}.
"""

NUMBERS = """-module(numbers).
-export([main/0]).
-total([main/0, rel/2]).
-spec rel(integer(), float()) -> boolean().
rel(I,F) -> I =:= F.
-spec main() ->
    {{boolean(), boolean(), boolean(), boolean(), boolean(), boolean()},
     {boolean(), boolean(), boolean(), boolean(), boolean(), boolean()},
     {boolean(), boolean(), boolean(), boolean(), boolean(), boolean()},
     [float()]}.
main() ->
    {{1 == 1, 1 =:= 1.0, 1 =/= 1.0, 1.0 /= 1.0, -1 == -1, -1.0 /= 1.0},
     {0.0 =:= -0.0, -0.0 == 0.0, 0 == 0, 0 =:= 0.0, 0.1 =:= 0.1, 1.0 == 1.0001},
     {{1, [2.0]} == {1, [2.0]}, {1} =/= {1.0}, 0.0 =/= 5.0e-324,
      rel(9007199254740993,9007199254740993.0), rel(9007199254740992,9007199254740993.0),
      rel(18446744073709551616,18446744073709551616.0)},
     [0.0, -0.0, 1.0, 100.0, 1000.0, 0.0001, 0.00001, 1.2, 0.1, 9007199254740992.0, 5.0e-324]}.
"""

PAIR = """-module(dependent_pair).
-export([main/0]).
-total([pack/1]).
-spec pack(ebi:vec(N, A)) -> ebi:sigma(ebi:nat(L), ebi:vec(L, A)).
pack(Xs) -> {length(Xs), Xs}.
"""

PAIR_MODEL = PAIR + """-total([main/0, inspect/1]).
-spec inspect(ebi:sigma(ebi:nat(L), ebi:vec(L, ebi:nat()))) -> boolean().
inspect({N, Xs}) -> N =:= length(Xs).
-spec main() -> {boolean(), boolean(), boolean(), non_neg_integer(), non_neg_integer(), non_neg_integer()}.
main() ->
    P = pack([1, 2, 3]),
    {inspect(P), P =:= {3, [1,2,3]}, P =/= {3, 1, 2, 3},
     element(1, P), length(element(2,P)), tuple_size(P)}.
"""

PAIR_ZIP = PAIR + """-total([zip/2]).
-spec zip(ebi:vec(N, A), ebi:vec(N, B)) -> ebi:vec(N, {A, B}).
zip([], []) -> [];
zip([X | Xs], [Y | Ys]) -> [{X, Y} | zip(Xs, Ys)].
-spec main() -> [{integer(), integer()}].
main() ->
    P = pack([1, 2, 3]),
    Q = P,
    zip(element(2, P), element(2, Q)).
"""

EFFECTS = """-module(effects).
-export([main/0]).
-spec left() -> {integer()}.
left() -> self() ! left, {1}.
-spec right() -> integer().
right() -> self() ! right, 1.
-spec stop() -> {integer()}.
stop() -> error(stop).
-spec fail() -> integer().
fail() -> error(fail).
-spec main() -> {boolean(), atom(), atom(), atom()}.
main() ->
    Value = left() =:= right(),
    L = receive left -> left; right -> right after 0 -> missing end,
    R = receive left -> left; right -> right after 0 -> missing end,
    E = try stop() =:= fail() of _ -> missing catch error:stop -> stop; error:fail -> fail end,
    {Value, L, R, E}.
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi", type=executable)
    args = parser.parse_args()
    args.suite = "tuples"
    suite = Suite(args)
    ebi = args.ebi

    with suite.case("native_swap", "all 65,536 pairs of bytes reversed"):
        suite.input("native_swap.ebi", """-module(native_swap).
-export([swap/2]).
-spec swap(u8(), u8()) -> {u8(),u8()}.
swap(X,Y) -> {Y,X}.
""")
        suite.run(ebi, "build", "native_swap.ebi", "-o", "out")
        run_scalar(suite.work, ["out/native_swap.o"], """
            #include <cstdint>
            extern "C" int ebi_11_native_swap_swap_2(uint8_t*, uint8_t, uint8_t);
            int main() {
                for (int x = 0; x < 256; ++x)
                    for (int y = 0; y < 256; ++y) {
                        uint8_t result[2] = {};
                        if (ebi_11_native_swap_swap_2(result, x, y) ||
                            result[0] != y || result[1] != x) return 1;
                    }
            }
        """)

    # Keep checking the ordinary expressions independently of Rocq's supported
    # value types. A separate group below checks the original total signatures.
    for name, source, operations in (
        ("shapes", SHAPES, "== =/= =/= == /= =="),
        ("forwarded", FORWARDED, ""),
        ("numbers", NUMBERS, "== =:= =/= /= == /= =:= == == =:= =:= == == =/= =/="),
        ("effects", EFFECTS, "=:= =:="),
    ):
        with suite.case(name, "Runtime IR projections, comparisons and call order"):
            plain = re.sub(r"^-total.*$", "", source, flags=re.M).replace("ebi:nat(0)", "non_neg_integer()")
            suite.input(name + ".ebi", plain)
            dump = suite.run(ebi, "check", name + ".ebi", "--dump-core", "--dump-runtime")
            body = runtime_function(dump, name + ":main/0")
            targets = call_targets(dump, name + ":main/0")
            require(re.findall(r"\] binary_op (\S+)", body) == operations.split(), body)
            if name == "shapes":
                require(targets[:2] == ["shapes:view/1", "shapes:swap/1"], body)
                require(targets.count("element") == 4 and targets.count("tuple_size") == 2, body)
                require(targets[-3:] == ["shapes:zero/0", "shapes:call/1", "shapes:call/1"], body)
                swap = runtime_function(dump, "shapes:swap/1")
                require(re.findall(r"arg\[\d+\] var (\w+)", swap)[-2:] == ["Y", "X"], swap)
            elif name == "forwarded":
                require(targets == ["forwarded:eq/2", "forwarded:wrapped/2", "forwarded:shape/1",
                                    "forwarded:generic/3", "forwarded:eq/2"], body)
            elif name == "numbers":
                require(targets == ["numbers:rel/2"] * 3, body)
                for literal in ("int 9007199254740993", "float 9007199254740992.0", "float 5.0e-324"):
                    require(literal in body, body)
            else:
                require(targets == ["effects:left/0", "effects:right/0", "effects:stop/0",
                                    "effects:fail/0"], body)
                require(body.count("] receive ::") == 2 and "] try ::" in body, body)

    def reject(name, filename, source, location, marker):
        with suite.case(name, {"position": location, "diagnostic": marker}):
            suite.input(filename, source)
            error = suite.run(ebi, "build", filename, "-o", "out", "--dump-core",
                              "--emit-rocq", "generated.v", status=1)
            require(f"{filename}:{location}:" in error and marker in error, error)
            require(not artifacts(suite.work) and not (suite.work / "generated.v").exists(),
                    "failed verification produced an artifact")

    for name, source, line, unsupported in (
        ("total_shapes", SHAPES, 22, "true | false"),
        ("total_forwarded", FORWARDED, 5, "{A}"),
        ("total_numbers", NUMBERS, 5, "float()"),
        ("dependent_pair", PAIR_MODEL, 8, "ebi:sigma"),
    ):
        module = source.split("(", 1)[1].split(")", 1)[0]
        reject(name, module + ".ebi", source, f"{line}:1", f"E_ROCQ_UNSUPPORTED: value type {unsupported}")
    if proof_enabled():
        for name, alias in (("pair_alias", True), ("independent_pairs", False)):
            with suite.case(name, {"same_length_witness": alias}):
                source = PAIR_ZIP if alias else PAIR_ZIP.replace("Q = P,", "Q = pack([1]),")
                suite.input("dependent_pair.ebi", source)
                core = suite.run(ebi, "verify", "dependent_pair.ebi", "--dump-core",
                                 "--emit-rocq", "generated.v", status=0 if alias else 1)
                goals = re.findall(r"goal #\d+ dependent_pair\.ebi:14:24 .*? (sigma_v\d+) = (sigma_v\d+)", core)
                require(goals and all((x == y) == alias for x, y in goals), core)
                model = (suite.work / "generated.v").read_text()
                require("existT (fun n : nat => {xs : list" in model and
                        "List.length (proj1_sig p_1)" in model, model)
                if alias:
                    evidence(core, model)
                    for target in ("pack/1", "zip/2"):
                        require(f"rocq verified total dependent_pair:{target} by " in core, core)
                else:
                    require("dependent_pair.ebi:14:24: error: E_INDEX_EVIDENCE:" in core and
                            "unverified obligations" in core and "rocq verified" not in core, core)
    for name, expression, column, marker in (
        ("projection", "element(2, {true})", 19, "E_TUPLE_INDEX"),
        ("rounding", "0.1 + 0.2 == 0.3", 1, "E_ROCQ_UNSUPPORTED: value type true | false"),
    ):
        source = (f"-module({name}).\n-export([main/0]).\n-total([main/0]).\n"
                  f"-spec main() -> boolean().\nmain() -> {expression}.\n")
        reject(name, name + ".ebi", source, f"5:{column}", marker)

    # A statically different tuple shape cannot make either operand lazy.
    wildcard = """-module(wildcard).
-export([main/0]).
-total([main/0]).
-spec main() -> boolean().
main() -> {case 1 div 0 of _ -> 1 end} =:= 1.
"""
    with suite.case("native_wildcard", "badarith with untouched output slot"):
        suite.input("wildcard.ebi", wildcard.replace("-total([main/0]).", ""))
        suite.run(ebi, "build", "wildcard.ebi", "-O3", "-o", "out")
        run_scalar(suite.work, ["out/wildcard.o"], """
            #include <cstdint>
            extern "C" int ebi_8_wildcard_main_0(uint8_t*);
            int main() {
                uint8_t slot = 42;
                return ebi_8_wildcard_main_0(&slot) != 1 || slot != 42;
            }
        """)
    if proof_enabled():
        with suite.case("wildcard", "discarded division retains its nonzero premise"):
            suite.input("wildcard.ebi", wildcard)
            error = suite.run(ebi, "build", "wildcard.ebi", "-o", "out", "--dump-core",
                              "--emit-rocq", "generated.v", status=1)
            require("wildcard.ebi:5:19: error: E_DIV_ZERO:" in error and
                    "goal #1 wildcard.ebi:5:19 wildcard:main/0 0 < 0" in error, error)
            require(not artifacts(suite.work) and "rocq verified" not in error, error)
            model = (suite.work / "generated.v").read_text()
            require(re.search(r"let (v_\d+) : \(0 < 0\) := ltac:\(ebi_auto\) in\n"
                              r"  let v_\d+ := \(ebi_div 1 0 \1\) in\n  let tuple_left", model), model)
    return suite.save()


if __name__ == "__main__":
    raise SystemExit(main())
