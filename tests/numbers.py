#!/usr/bin/env python3
"""C12-C15. Numeric boundaries, operation order and explicit machine formats."""

import argparse
import json
from pathlib import Path
import re
import sys

from frontend_cases import (Suite, artifacts, call_targets, require, run_scalar, runtime_enabled,
                            runtime_function)

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "benchmarks"))
from vectors import generate, pack


def run_probe(s, module, code):
    report = json.loads((s.work / f"out/{module}.abi.json").read_text())
    constants = {**report["status"], **report["atoms"]}
    header = """
        #include <cassert>
        #include <bit>
        #include <cmath>
        #include <cstdint>
        #include <limits>
        using i128 = __int128;
        using u128 = unsigned __int128;
    """
    for name in ("badarith", "length", "nonfinite", "overflow"):
        if name in constants:
            header += f"constexpr int {name} = {constants[name]};\n"
    run_scalar(s.work, [f"out/{module}.o"], header + code)


def subset(module, source, exports):
    """Reuse the checked bodies with signatures supported by the scalar ABI."""
    selected = {name.split("/")[0] for name in exports}
    result = f"-module({module}).\n-export([" + ",".join(exports) + "]).\n"
    for definition in source.split("-spec ")[1:]:
        if definition.split("(")[0] in selected:
            result += "-spec " + definition.split("-check(")[0]
    return result


def reject(s, name, declaration, definition, diagnostic="type mismatch"):
    with s.case(name, {"line": 3, "diagnostic": diagnostic}):
        s.input("bad.ebi", f"-module(bad).\n-spec {declaration}.\n{definition}.\n")
        result = s.run(s.ebi, "build", "bad.ebi", "-o", "out", status=1)
        require(re.search(r"bad\.ebi:3:\d+: error: " + diagnostic, result), result)
        require(not artifacts(s.work), f"unexpected target for {name}")


def integer_widths(s):
    exports, functions, declarations, checks = [], [], [], []
    for signed in [False, True]:
        for width in [8, 16, 32, 64, 128, "size"]:
            fmt = ("i" if signed else "u") + str(width)
            bits = 64 if width == "size" else width
            limit = 1 << (bits - int(signed))
            lo, hi = -limit if signed else 0, limit - 1
            for side, value in [("below", lo - 1), ("above", hi + 1)]:
                reject(s, fmt + "_" + side, f"f() -> {fmt}()", f"f() -> {value}")
            exports.extend([f"pass_{fmt}/1", f"cast_{fmt}/1", f"edges_{fmt}/0"])
            functions.append(f"""
                -spec pass_{fmt}({fmt}()) -> ebi:{fmt}().
                pass_{fmt}(X) -> X.
                -spec cast_{fmt}(integer()) -> {{ok,{fmt}()}} | {{error,overflow}}.
                cast_{fmt}(X) -> ebi_num:checked({fmt}, X).
                -spec edges_{fmt}() -> {{{fmt}(), {fmt}()}}.
                edges_{fmt}() -> {{{lo},{hi}}}.
            """)
            ctype = ("int" if signed else "uint") + str(bits) + "_t" if bits < 128 else fmt
            declarations.append(f"""
                int ebi_6_widths_pass_{fmt}_1({ctype}*, {ctype});
                int ebi_6_widths_cast_{fmt}_1({ctype}*, i128);
                int ebi_6_widths_edges_{fmt}_0({ctype}*);
            """)
            checks.append(f"""probe<{ctype}>(ebi_6_widths_pass_{fmt}_1,
                ebi_6_widths_cast_{fmt}_1, ebi_6_widths_edges_{fmt}_0);""")
    with s.case("integer_widths", "all signed, unsigned and word-sized boundaries"):
        source = "-module(widths).\n-export([" + ",".join(exports) + "]).\n"
        s.input("widths.ebi", source + "".join(functions))
        s.run(s.ebi, "build", "widths.ebi", "-o", "out")
        run_probe(s, "widths", """
            extern "C" {
        """ + "".join(declarations) + """
            }
            template <typename T>
            void probe(int (*pass)(T*, T), int (*cast)(T*, i128), int (*edges)(T*)) {
                constexpr T lo = std::numeric_limits<T>::min();
                constexpr T hi = std::numeric_limits<T>::max();
                T pair[2]{};
                assert(edges(pair) == 0 && pair[0] == lo && pair[1] == hi);
                T out = 0;
                for (T value : pair) {
                    assert(pass(&out, value) == 0 && out == value);
                    // The native integer() input covers signed 128-bit values.
                    if (value == lo || std::numeric_limits<T>::is_signed || sizeof(T) < 16)
                        assert(cast(&out, static_cast<i128>(value)) == 0 && out == value);
                }
                out = 42;
                if constexpr (sizeof(T) < 16) {
                    assert(cast(&out, i128(lo) - 1) == overflow && out == 42);
                    assert(cast(&out, i128(hi) + 1) == overflow && out == 42);
                } else if constexpr (!std::numeric_limits<T>::is_signed) {
                    assert(cast(&out, -1) == overflow && out == 42);
                    const i128 high = std::numeric_limits<i128>::max();
                    assert(cast(&out, high) == 0 && out == static_cast<T>(high));
                }
            }
            int main() {
        """ + "\n".join(checks) + "\n}")


ARITHMETIC = """-module(arithmetic_cases).
-export([main/0, add/2, product/2, neg/1, quotient/2, remainder/2, mask/1, guard/1,
         signed_product/2, signs/2, complement/1, magnitude/1, shifts/1,
         clamp/1, divide/2, guarded_divide/2, wide_intermediate/1, unsigned/1]).
-spec add(u32(), u32()) -> u64().
add(X, Y) -> X + Y.
-spec product(u64(), u32()) -> u128().
product(X, Y) -> X * Y.
-spec signed_product(-7..3, -4..9) -> -63..28.
signed_product(X, Y) -> X * Y.
-spec signs(-7..3, -4..9) -> {-7..7, -7..3}.
signs(X, Y) -> {X div Y, X rem Y}.
-spec complement(u8()) -> -256..-1.
complement(X) -> bnot X.
-spec magnitude(i8()) -> 0..128.
magnitude(X) -> abs(X).
-spec shifts(i8()) -> {-256..254, -64..63}.
shifts(X) -> {X bsl 1, X bsr 1}.
-spec neg(i8()) -> -127..128.
neg(X) -> -X.
-spec quotient(i8(), -1) -> -127..128.
quotient(X, Y) -> X div Y.
-spec remainder(i16(), 10) -> -9..9.
remainder(X, Y) -> X rem Y.
-spec mask(integer()) -> byte().
mask(X) -> X band 255.
-spec guard(integer()) -> u8() | invalid.
guard(X) when X >= 0, X =< 255 -> X;
guard(_) -> invalid.
-spec clamp(integer()) -> u8().
clamp(X) -> min(max(X, 0), 255).
-spec divide(integer(),integer()) -> integer() | zero.
divide(X,Y) -> try X div Y catch error:badarith -> zero end.
-spec guarded_divide(integer(),integer()) -> boolean().
guarded_divide(X,Y) when X div Y > 0 -> true;
guarded_divide(_,_) -> false.
-spec wide_intermediate(u64()) -> u64().
wide_intermediate(X) -> (X * 2) div 2.
-check({unsigned/1, [pure]}).
-spec unsigned(integer()) -> {ok,u8()} | {error,overflow}.
unsigned(X) -> ebi_num:checked(u8, X).
-spec main() -> tuple().
main() -> {add(4294967295,4294967295), product(18446744073709551615,4294967295),
           -128 div -1, -13 rem 10, 0 - 1, 1.0 == 1.0, 1 =:= 1.0,
           (1 bsl 256) + 1, mask(-1) =:= guard(255)}.
"""


def arithmetic(s):
    with s.case("arithmetic", "intervals, widened results and exceptions"):
        s.input("arithmetic_cases.ebi", ARITHMETIC)
        dump = s.run(s.ebi, "check", "arithmetic_cases.ebi", "--dump-core")
        uncached = s.run(s.ebi, "check", "arithmetic_cases.ebi", "--dump-core", "--no-normalization-cache")
        require(re.sub(r"(?m)^normalization-cache .*", "", dump)
                == re.sub(r"(?m)^normalization-cache .*", "", uncached),
                "integer intervals changed with normalization cache disabled")
        for fragment in ["0..8589934590", "0..79228162495817593515539431425", "ebi:u8()", "0..255"]:
            require(fragment in dump, f"missing {fragment} in typed Core")
        runtime = s.run(s.ebi, "check", "arithmetic_cases.ebi", "--dump-runtime")
        for name, op in (("complement/1", "unary bnot"), ("magnitude/1", "call abs"),
                         ("shifts/1", "binary_op bsl"), ("shifts/1", "binary_op bsr"),
                         ("divide/2", "binary_op div"), ("clamp/1", "call max"),
                         ("guard/1", "atom invalid"), ("main/0", "int 256")):
            body = runtime_function(runtime, "arithmetic_cases:" + name)
            require(op in body, body)
        source = subset("arith", ARITHMETIC, [
            "add/2", "product/2", "signed_product/2", "signs/2", "neg/1", "quotient/2",
            "remainder/2", "mask/1", "guarded_divide/2", "wide_intermediate/1", "unsigned/1",
        ])
        # Fix the tuple storage and limit guarded division to a machine width
        # for which the backend can represent the intermediate quotient.
        source = source.replace("{-7..7, -7..3}", "{i8(),i8()}")
        source = source.replace("guarded_divide(integer(),integer())", "guarded_divide(i32(),i32())")
        s.input("arith.ebi", source)
        s.run(s.ebi, "build", "arith.ebi", "-o", "out")
        run_probe(s, "arith", """
            extern "C" {
                int ebi_5_arith_add_2(uint64_t*, uint32_t, uint32_t);
                int ebi_5_arith_product_2(u128*, uint64_t, uint32_t);
                int ebi_5_arith_signed_product_2(int8_t*, int8_t, int8_t);
                int ebi_5_arith_signs_2(int8_t*, int8_t, int8_t);
                int ebi_5_arith_neg_1(int16_t*, int8_t);
                int ebi_5_arith_quotient_2(int16_t*, int8_t, int8_t);
                int ebi_5_arith_remainder_2(int8_t*, int16_t, int8_t);
                int ebi_5_arith_mask_1(uint8_t*, i128);
                int ebi_5_arith_guarded_divide_2(uint8_t*, int32_t, int32_t);
                int ebi_5_arith_wide_intermediate_1(uint64_t*, uint64_t);
                int ebi_5_arith_unsigned_1(uint8_t*, i128);
            }
            int main() {
                uint64_t wide = 0;
                u128 product = 0;
                assert(!ebi_5_arith_add_2(&wide, UINT32_MAX, UINT32_MAX) && wide == 8589934590ULL);
                assert(!ebi_5_arith_product_2(&product, UINT64_MAX, UINT32_MAX) &&
                       product == u128(UINT64_MAX) * UINT32_MAX);
                assert(!ebi_5_arith_wide_intermediate_1(&wide, UINT64_MAX) && wide == UINT64_MAX);
                int8_t small = 0;
                for (int x = -7; x <= 3; ++x) {
                    for (int y = -4; y <= 9; ++y) {
                        assert(!ebi_5_arith_signed_product_2(&small, x, y) && small == x*y);
                        int8_t pair[2]{42,42};
                        int status = ebi_5_arith_signs_2(pair, x, y);
                        if (y) assert(!status && pair[0] == x/y && pair[1] == x%y);
                        else assert(status == badarith && pair[0] == 42 && pair[1] == 42);
                    }
                }
                int16_t result = 0;
                for (int i = -128; i <= 127; ++i) {
                    assert(!ebi_5_arith_quotient_2(&result, i, -1) && result == -i);
                    assert(!ebi_5_arith_neg_1(&result, i) && result == -i);
                    assert(!ebi_5_arith_remainder_2(&small, i, 10) && small == i % 10);
                }
                uint8_t byte = 0;
                assert(!ebi_5_arith_mask_1(&byte, -1) && byte == 255);
                assert(ebi_5_arith_unsigned_1(&byte, -1) == overflow && byte == 255);
                assert(ebi_5_arith_guarded_divide_2(&byte, 1, 0) == badarith && byte == 255);
                assert(!ebi_5_arith_guarded_divide_2(&byte, -7, 2) && !byte);
                assert(!ebi_5_arith_guarded_divide_2(&byte, 7, 2) && byte);
            }
        """)
    reject(s, "addition_wrap", "f(u32(),u32()) -> u32()", "f(X,Y) -> X + Y")
    reject(s, "product_wrap", "f(u64(),u32()) -> u64()", "f(X,Y) -> X * Y")
    reject(s, "subtraction_wrap", "f(u8()) -> u8()", "f(X) -> X - 1")
    reject(s, "division_wrap", "f(i8()) -> i8()", "f(X) -> X div -1")
    reject(s, "negation_wrap", "f(i8()) -> i8()", "f(X) -> -X")
    reject(s, "product_crossing", "f(-7..3,-4..9) -> -62..28", "f(X,Y) -> X * Y")
    reject(s, "remainder_sign", "f(i16()) -> u8()", "f(X) -> X rem 10")
    reject(s, "format_name", "f() -> tuple()", "f() -> ebi_num:checked(i7, 1)", "E_NUMERIC_FORMAT")
    reject(s, "format_variable", "f(atom()) -> tuple()", "f(T) -> ebi_num:checked(T, 2)", "E_NUMERIC_FORMAT")
    reject(s, "truncate", "f() -> tuple()", "f() -> ebi_num:checked(u8, 0.5)")


FLOATS = """-module(float_cases).
-export([main/0, single/1, double/1, times/2, diff/2, mul_add64/3, literals/0, nested/1, bits/2]).
-spec single(number()) -> {ok,f32()} | {error,overflow}.
single(X) -> ebi_num:checked(f32, X).
-spec double(number()) -> {ok,f64()} | {error,overflow}.
double(X) -> ebi_num:checked(f64, X).
-spec times(f32(), f32()) -> f32().
times(X,Y) -> X * Y.
-spec diff(f32(), f32()) -> f32().
diff(X,Y) -> X - Y.
-spec mul_add64(f64(), f64(), f64()) -> f64().
mul_add64(X,Y,Z) -> X * Y + Z.
-spec literals() -> {f32(), f32(), f32(), f64()}.
literals() -> {1.000000059604644775390625, 1.0000000596046447753906250001,
               (16777216.0 + 1.0) - 16777216.0, 16777217.0}.
-spec nested({f32(),u8()}) -> f32().
nested({X,_}) -> X.

-spec decode([u32()]) -> [f32()] | nonfinite.
decode([]) -> [];
decode([B|Bs]) ->
    case <<B:32>> of
        <<X:32/float>> ->
            {ok,F} = single(X),
            case decode(Bs) of
                nonfinite -> nonfinite;
                Tail -> [F|Tail]
            end;
        _ -> nonfinite
    end.
-spec loop([f32()], [f32()], f32()) -> f32().
loop([], [], Acc) -> Acc;
loop([X|Xs], [Y|Ys], Acc) -> loop(Xs,Ys,Acc + X * Y);
loop(_, _, _) -> erlang:error(length).
-spec bits([u32()], [u32()]) -> f32() | length | nonfinite.
bits(A,B) when length(A) =/= length(B) -> length;
bits(A,B) ->
    case decode(A) of
        nonfinite -> nonfinite;
        Xs -> case decode(B) of
            nonfinite -> nonfinite;
            Ys -> loop(Xs,Ys,0.0)
        end
    end.
-spec main() -> tuple().
main() -> {single(16777217), double(16777217), single(3.5e38)}.
"""


def floats(s):
    with s.case("floats", "289 dot products, explicit conversions, ties and nested boundaries"):
        s.input("float_cases.ebi", FLOATS)
        dump = s.run(s.ebi, "check", "float_cases.ebi", "--dump-core", "--dump-runtime")
        loop = runtime_function(dump, "float_cases:loop/3")
        require(re.findall(r"\] binary_op (\S+) :: ebi:f32", loop) == ["+", "*"], loop)
        require(call_targets(dump, "float_cases:main/0") == [
            "float_cases:single/1", "float_cases:double/1", "float_cases:single/1"], dump)

        # Exercise the same binary32 multiply and add as separate native calls.
        # A shared slice length checks shape and finiteness before arithmetic.
        source = subset("fp", FLOATS, [
            "single/1", "double/1", "times/2", "diff/2", "mul_add64/3", "literals/0", "nested/1",
            "single_unsigned/1", "narrow/1", "validate/2", "plus/2",
        ]).replace("number()", "integer()")
        s.input("fp.ebi", source + """
-spec single_unsigned(u128()) -> {ok,f32()} | {error,overflow}.
single_unsigned(X) -> ebi_num:checked(f32, X).
-spec narrow(f64()) -> {ok,f32()} | {error,overflow}.
narrow(X) -> ebi_num:checked(f32, X).
-spec validate(slice(N,f32()),slice(N,f32())) -> u8().
validate(_,_) -> 0.
-spec plus(f32(),f32()) -> f32().
plus(X,Y) -> X + Y.
""")
        s.run(s.ebi, "build", "fp.ebi", "-o", "out")
        abi = json.loads((s.work / "out/fp.abi.json").read_text())
        rows = []
        for case in generate():
            if case.op != "dot":
                continue
            n, m, *values = map(int, case.line.split()[1:])
            require(n + m == len(values), case.name)
            status = 0 if case.expected.isdigit() else abi["status"][case.expected]
            result = 0 if status else int(case.expected)
            rows.append(" ".join(map(str, (n, m, status, result, *values))))
        require(len(rows) == 289, "incomplete floating-point corpus")
        s.input("vectors.txt", "\n".join(rows) + "\n")

        # Exact integer inputs probe ties, carries and discarded low bits.
        # Positive values beyond signed 128-bit storage use the unsigned entry.
        sticky = []
        for exponent in (24, 53, 64, 96, 127):
            half = 1 << (exponent - 24)
            for odd in (0, 1):
                for delta in (-1, 0, 1):
                    n = (1 << exponent) + (2 * odd + 1) * half + delta
                    sticky.append(f"check((u128({n >> 64}ULL) << 64) | {n % (1 << 64)}ULL, "
                                  f"{pack(n << 149, 149)}u);")
        run_probe(s, "fp", """
            #include <fstream>
            #include <vector>
            struct Nested { float f; uint8_t tag; };
            struct Literals { float a, b, c; double d; };
            extern "C" {
                int ebi_2_fp_times_2(float*, float, float);
                int ebi_2_fp_plus_2(float*, float, float);
                int ebi_2_fp_diff_2(float*, float, float);
                int ebi_2_fp_mul_add64_3(double*, double, double, double);
                int ebi_2_fp_single_1(float*, i128);
                int ebi_2_fp_double_1(double*, i128);
                int ebi_2_fp_single_unsigned_1(float*, u128);
                int ebi_2_fp_narrow_1(float*, double);
                int ebi_2_fp_literals_0(Literals*);
                int ebi_2_fp_nested_1(float*, const Nested*);
                int ebi_2_fp_validate_2(uint8_t*, const uint32_t*, uint64_t, const uint32_t*, uint64_t);
            }
            uint32_t bits(float x) { return std::bit_cast<uint32_t>(x); }
            void check(u128 n, uint32_t expected) {
                float out = 0;
                assert(!ebi_2_fp_single_unsigned_1(&out, n) && bits(out) == expected);
                if (n <= u128(std::numeric_limits<i128>::max())) {
                    assert(!ebi_2_fp_single_1(&out, n) && bits(out) == expected);
                    assert(!ebi_2_fp_single_1(&out, -i128(n)) && bits(out) == (expected ^ 0x80000000));
                }
            }
            int main() {
                float out = 0;
                double wide = 0;
                assert(!ebi_2_fp_single_1(&out, 16777217) && out == 16777216.f);
                assert(!ebi_2_fp_double_1(&wide, 16777217) && wide == 16777217.);
                assert(!ebi_2_fp_double_1(&wide, (i128(1)<<53) + 1) && wide == 9007199254740992.);
                assert(!ebi_2_fp_double_1(&wide, (i128(1)<<53) + 3) && wide == 9007199254740996.);
                assert(ebi_2_fp_narrow_1(&out, 3.5e38) == overflow && out == 16777216.f);
                assert(!ebi_2_fp_mul_add64_3(&wide, 1.0000000000000002, 0.9999999999999998, -1.) &&
                       wide == 0. && !std::signbit(wide));
                constexpr double max = std::numeric_limits<double>::max();
                assert(ebi_2_fp_mul_add64_3(&wide, max, 2., -max) == badarith);
                Literals values{};
                assert(!ebi_2_fp_literals_0(&values));
                assert(values.a == 1.f && bits(values.b) == 0x3f800001 && bits(values.c) == 0 &&
                       values.d == 16777217.);
                Nested nested{1.25f, 255};
                assert(!ebi_2_fp_nested_1(&out, &nested) && out == nested.f);
                nested.f = INFINITY;
                assert(ebi_2_fp_nested_1(&out, &nested) == nonfinite && out == 1.25f);
                const u128 end = u128(0) - (u128(1) << 103);
                assert(!ebi_2_fp_single_unsigned_1(&out, end - 1) && bits(out) == 0x7f7fffff);
                assert(ebi_2_fp_single_unsigned_1(&out, end) == overflow);
                assert(!ebi_2_fp_diff_2(&out, -0.f, 0.f) && bits(out) == 0x80000000);
                assert(!ebi_2_fp_times_2(&out, -0x1p-149f, 0.5f) && bits(out) == 0x80000000);
                STICKY

                std::ifstream cases("vectors.txt");
                for (int row = 0; row < 289; ++row) {
                    uint32_t n, m, expected_status, expected_bits;
                    assert(cases >> n >> m >> expected_status >> expected_bits);
                    std::vector<uint32_t> xs(n), ys(m);
                    for (auto& x : xs) assert(cases >> x);
                    for (auto& y : ys) assert(cases >> y);
                    uint8_t valid = 99;
                    int code = ebi_2_fp_validate_2(&valid, xs.data(), n, ys.data(), m);
                    float sum = 0;
                    for (uint32_t i = 0; !code && i < n; ++i) {
                        float product = 0;
                        code = ebi_2_fp_times_2(&product, std::bit_cast<float>(xs[i]),
                                               std::bit_cast<float>(ys.at(i)));
                        if (!code) code = ebi_2_fp_plus_2(&sum, sum, product);
                    }
                    assert(code == expected_status && (code || bits(sum) == expected_bits));
                }
            }
        """.replace("STICKY", "\n".join(sticky)))
    reject(s, "no_integer_promotion", "f() -> f32()", "f() -> 1")
    reject(s, "no_float_truncation", "f(float()) -> f32()", "f(X) -> X")
    reject(s, "cross_precision", "f(f32(),f64()) -> float()", "f(X,Y) -> X + Y", "E_NUMERIC_FORMAT")
    reject(s, "mixed_precision", "f(f32()) -> f32()", "f(X) -> X * 2", "E_NUMERIC_FORMAT")
    reject(s, "huge_f32", "f() -> f32()", "f() -> 3.5e38", "E_NUMERIC_RANGE")
    reject(s, "huge_float", "f() -> float()", "f() -> 1.0e999", "float is out of range")


GUARDS = """-module(float_guards).
-export([route/3, chain/3, choose/2, body/2, fused/3]).
-spec route(atom(),f32(),f32()) -> atom().
route(add, X, Y) when X + Y =:= X, Y > 0.0 -> tie;
route(add, X, Y) when X * Y =:= X -> identity;
route(mul, X, Y) when X * Y > 0.0 -> positive;
route(mul, _, _) -> fallback;
route(_, _, _) -> other.
-spec chain(f32(),f32(),integer()) -> atom().
chain(X, Y, D) when X * Y > 0.0, 1 div D > 0; Y > 0.0 -> yes;
chain(_, _, _) -> no.
-spec choose(f32(),f32()) -> atom().
choose(X, Y) ->
    if X * Y < 0.0 -> negative;
       X + Y =:= X -> tie;
       true -> other
    end.
-spec body(f32(),f32()) -> atom().
body(X, Y) when X + Y =:= X -> erlang:error(body_error);
body(_, _) -> fallback.
-spec fused(f32(),f32(),f32()) -> boolean().
fused(X, Y, Z) when abs(X * Y + Z) =:= 0.0 -> true;
fused(_, _, _) -> false.
"""


def guards(s):
    with s.case("float_guards", "function and if guards preserve order, alternatives and errors"):
        s.input("float_guards.ebi", GUARDS)
        dump = s.run(s.ebi, "check", "float_guards.ebi", "--dump-runtime")
        for name, operations in (
            ("route/3", ["=:=", "+", ">", "=:=", "*", ">", "*"]),
            ("chain/3", [">", "*", ">", "div", ">"]),
            ("choose/2", ["<", "*", "=:=", "+"]),
            ("body/2", ["=:=", "+"]),
            ("fused/3", ["=:=", "+", "*"]),
        ):
            body = runtime_function(dump, "float_guards:" + name)
            require(re.findall(r"\] binary_op (\S+)", body) == operations, body)
        chain = runtime_function(dump, "float_guards:chain/3")
        require("guard[0][1]" in chain and "guard[1][0]" in chain, chain)
        body = runtime_function(dump, "float_guards:body/2")
        require("body[0] call erlang:error" in body and "atom body_error" in body, body)
        error = s.run(s.ebi, "build", "float_guards.ebi", "-o", "out", status=1)
        require("E_LLVM_UNSUPPORTED" in error and "atom()" in error, error)
        require(not artifacts(s.work), "unsupported guard entry published an object")
    for name, body in (("non_exhaustive_guard", "when X * Y > 0.0 -> yes"),
                        ("non_exhaustive_if", "-> if X * Y > 0.0 -> yes end")):
        with s.case(name, "diagnose incomplete coverage and keep the runtime failure"):
            s.input("partial.ebi", "-module(partial).\n-spec f(f32(),f32()) -> atom().\n"
                                   f"f(X,Y) {body}.\n")
            s.run(s.ebi, "build", "partial.ebi", "-o", "out")
            warning = s.record["commands"][-1]["stderr"]
            require("W_NON_EXHAUSTIVE" in warning and "coverage not proved" in warning, warning)
    with s.case("resource_guard", "both branches drop the consumed buffer"):
        s.input("guard_owned.ebi", """-module(guard_owned).
-spec f(unique(buffer()),f32(),f32()) -> ok.
f(_,X,Y) when X + Y =:= X -> ok; f(_,_,_) -> ok.
""")
        dump = s.run(s.ebi, "check", "guard_owned.ebi", "--dump-core", "--dump-runtime")
        require(dump.count("scope-exit at guard_owned.ebi") == 2, dump)
        require("effect now={drop}" in dump and "guard[0][0] binary_op =:=" in dump, dump)
        if runtime_enabled(s.ebi):
            s.run(s.ebi, "build", "guard_owned.ebi", "-o", "out")
            abi = json.loads((s.work / "out/guard_owned.abi.json").read_text())
            require(abi["entries"][0]["parameters"][0]["ownership"] == "consumed", abi)
            drops = [entry["resource_id"] for entry in abi["ownership"] if entry["action"] == "drop"]
            require(drops == [1, 2], abi)
    reject(s, "invalid_list_guard", "f(f32(),f32()) -> boolean()",
           "f(X,Y) when X+Y =:= X, [1] ++ [2] =:= [1,2] -> true; f(_,_) -> false",
           "E_LLVM_UNSUPPORTED")
    reject(s, "no_conversion_in_guard", "f(f32(),f32()) -> boolean()",
           "f(X,Y) when X * Y > 0.0, ebi_num:checked(f32,X) =:= {ok,X} -> true; f(_,_) -> false",
           "E_NUMERIC_CONTEXT")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi")
    args = parser.parse_args()
    args.suite = "numbers"
    s = Suite(args)
    if not s.tools("ebi"):
        return s.save()
    s.env["EBI_ROCQ"] = str(s.output / "absent")
    integer_widths(s)
    arithmetic(s)
    floats(s)
    guards(s)
    return s.save()


if __name__ == "__main__":
    raise SystemExit(main())
