"""C14. Check same-type and exact numeric comparisons with native entries at O0–O3."""

import ctypes as c
import math
import os
from pathlib import Path
import random
import re
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


EXACT = ("=:=", "=/=")
OPS = ("==", "/=", *EXACT, "<", "=<", ">", ">=")
TYPES = {"i8": "int8_t", "u8": "uint8_t", "byte": "uint8_t",
         "i32": "int32_t", "u32": "uint32_t", "i64": "int64_t", "u64": "uint64_t",
         "i128": "__int128", "u128": "unsigned __int128", "f32": "float", "f64": "double"}
# Only the exact operators may take two differently typed numeric arguments.
PAIRS = [(t, t) for t in TYPES]
PAIRS += [(i, f) for i in ("i32", "u32", "i64", "u64", "i128", "u128") for f in ("f32", "f64")]
PAIRS += [("byte", "u8"), ("i32", "u64"), ("i128", "u128"), ("f32", "f64")]
MASK = (1 << 64) - 1


def expected(x, y, ops):
    if not math.isfinite(x) or not math.isfinite(y):
        return -1
    if type(x) is not type(y):
        assert ops == EXACT
        return 0b10  # Different numeric categories, only =/= is true.
    a, b = x.as_integer_ratio()
    numerator, denominator = y.as_integer_ratio()
    diff = a * denominator - numerator * b
    exact = diff == 0 and (a != 0 or math.copysign(1, x) == math.copysign(1, y))
    flags = (exact, not exact)
    if ops == OPS:
        flags = (not diff, bool(diff), *flags, diff < 0, diff <= 0, diff > 0, diff >= 0)
    return sum(int(flag) << i for i, flag in enumerate(flags))


def floats(kind):
    width = int(kind[1:])
    fmt = "f" if width == 32 else "d"
    mantissa = 23 if width == 32 else 52
    bias = 127 if width == 32 else 1023
    for sign in (1, -1):
        for exponent in (-bias, 1 - bias, -1, 0, 1, 23, 24, 52, 53, 63, 64, 127, 128, bias + 1):
            if exponent > bias + 1:
                continue
            midpoint = (exponent + bias) << mantissa
            for bits in (midpoint - 1, midpoint, midpoint + 1):
                if bits >= 0:
                    yield sign * struct.unpack(">" + fmt, bits.to_bytes(width // 8, "big"))[0]


def integers(kind):
    width = 8 if kind == "byte" else int(kind[1:])
    lo = -(1 << (width - 1)) if kind[0] == "i" else 0
    hi = lo + (1 << width) - 1
    points = {lo, lo + 1, -1, 0, 1, hi - 1, hi}
    for bit in (7, 8, 24, 31, 32, 53, 63, 64, 127):
        for delta in (-1, 0, 1):
            n = (1 << bit) + delta
            points.update((n, -n))
    return sorted(x for x in points if lo <= x <= hi)


def vectors(a, b):
    if a.startswith("f"):
        ys = list(floats(b))
        for i, x in enumerate(floats(a)):
            for y in (x, -x, 0.0, -0.0, ys[i % len(ys)], ys[(i + 1) % len(ys)]):
                yield x, y
            if b == "f64":
                yield x, math.nextafter(x, math.inf)
        return
    xs = integers(a)
    if b.startswith("f"):
        rng = random.Random(len(xs))
        for y in floats(b):
            candidates = {xs[0], xs[-1], -1, 0, 1, rng.randint(xs[0], xs[-1])}
            if math.isfinite(y):
                candidates.update((int(y) - 1, int(y), int(y) + 1))
            for x in sorted(candidates):
                if xs[0] <= x <= xs[-1]:
                    yield x, y
    else:
        for x in xs:
            for y in integers(b):
                yield x, y


def unpack(name, kind):
    if kind == "f32":
        return f"std::bit_cast<float>(uint32_t({name}lo))"
    if kind == "f64":
        return f"std::bit_cast<double>({name}lo)"
    return (f"static_cast<{TYPES[kind]}>((static_cast<unsigned __int128>({name}hi) << 64)"
            f" | {name}lo)")


def sources(root):
    declarations, bodies, wrappers = [], [], []
    for number, (a, b) in enumerate(PAIRS):
        calls = []
        ops = OPS if a == b else EXACT
        for i, op in enumerate(ops * 2):
            name = f"pair{number}op{i}"
            declarations.append(f"{name}/2")
            left, right = ("X", "Y") if i < len(ops) else ("Y", "X")
            bodies.append(f"-spec {name}({a}(), {b}()) -> boolean().\n"
                          f"{name}(X, Y) -> {left} {op} {right}.")
            symbol = f"ebi_7_numeric_{name}_2"
            wrappers.append(f'extern "C" int {symbol}(uint8_t*, {TYPES[a]}, {TYPES[b]});')
            calls.append(f"    probe({symbol}, {i});")
        # Keep all 128 bits of both inputs across the Python/C++ boundary.
        wrapper = """
extern "C" int test_NUM(uint64_t xhi, uint64_t xlo, uint64_t yhi, uint64_t ylo) {
    const auto x = LEFT;
    const auto y = RIGHT;
    const bool valid = std::isfinite(static_cast<double>(x)) && std::isfinite(static_cast<double>(y));
    int mask = 0;
    auto probe = [&](auto entry, unsigned bit) {
        uint8_t out = 99;
        int status = entry(&out, x, y);
        assert(status == (valid ? 0 : 6));
        assert(valid ? out <= 1 : out == 99);
        if (valid)
            mask |= out << bit;
    };
CALLS
    return valid ? mask : -1;
}"""
        wrappers.append(wrapper.replace("NUM", str(number)).replace("LEFT", unpack("x", a))
                        .replace("RIGHT", unpack("y", b)).replace("CALLS", "\n".join(calls)))
    extras = {
        "guarded": ("i64(), i64()", "X, Y", " when X < Y -> true;\nguarded(_, _) -> false"),
        "single": ("f32(), f32()", "X, Y",
                   " -> case X of _ when X * Y > 0.0 -> true; _ -> false end"),
        "nested": ("i64(), i64()", "X, Y", " -> {1,{X,42}} == {1,{Y,42}}"),
        "strict": ("i64(), f64()", "X, Y", " -> (1 div X) =:= right(X,Y)"),
        "reverse": ("i64(), f64()", "X, Y", " -> right(X,Y) =:= (1 div X)"),
        "different": ("i64(), f64()", "X, Y", " -> {X} =/= {right(X,Y)}"),
        "rounded_equal": ("i64(), f64()", "X, Y", " -> case ebi_num:checked(f64, X) of "
                          "{ok,F} -> F == Y; {error,overflow} -> false end"),
        "widen": ("f32(), f64()", "X, Y", " -> case ebi_num:checked(f64, X) of "
                  "{ok,F} -> F < Y; {error,overflow} -> false end"),
        "integral": ("i32(), u64()", "X, Y", " -> {ok,A} = ebi_num:checked(i128, X), "
                     "{ok,B} = ebi_num:checked(i128, Y), A < B"),
        "bounded": ("i32(), u8()", "X, Y", " -> case ebi_num:checked(u8, X) of "
                    "{ok,Z} -> Z == Y; {error,overflow} -> false end"),
        "literal": ("f32()", "X", " -> X == 1.1"),
        "signed": ("f32()", "X", " -> -1.1 == X"),
        # Just above the midpoint between 1.0f and its successor. Rounding the
        # spelling to binary64 first would lose the last digit and round down.
        "direct": ("f32()", "X", " -> 1.00000005960464477539062500000001 == X"),
        "field": ("f32()", "X", " -> {ok,{X}} == {ok,{1.1}}"),
        "small": ("i8()", "X", " -> -128 == X"),
        "large": ("u8()", "X", " -> X < 255"),
        "wide": ("u64()", "X", " -> X * X > 170141183460469231731687303715884105728"),
        "zero": ("", "", " -> 0.0 == -0.0"),
        "sign": ("", "", " -> 0.0 =:= -0.0"),
        "exact": ("", "", " -> 1 =:= 1.0"),
        "unequal": ("", "", " -> 1 =/= 1.0"),
    }
    for name, (types, args, body) in extras.items():
        arity = len(args.split(",")) if args else 0
        declarations.append(f"{name}/{arity}")
        bodies.append(f"-spec {name}({types}) -> boolean().\n{name}({args}){body}.")
    bodies.append("-spec right(i64(), f64()) -> f64().\nright(X,Y) -> 1 = X, Y.")
    (root / "numeric.ebi").write_text("-module(numeric).\n-export([" + ",".join(declarations) +
                                      "]).\n" + "\n".join(bodies) + "\n")
    (root / "probe.cpp").write_text("#include <bit>\n#include <cassert>\n#include <cmath>\n"
                                    "#include <cstdint>\n" + "\n".join(wrappers) + "\n")


def words(value, kind):
    if kind.startswith("f"):
        value = int.from_bytes(struct.pack(">f" if kind == "f32" else ">d", value), "big")
    return (value >> 64) & MASK, value & MASK


def exercise(lib):
    count = 0
    for i, (a, b) in enumerate(PAIRS):
        probe = getattr(lib, f"test_{i}")
        probe.argtypes = [c.c_uint64] * 4
        ops = OPS if a == b else EXACT
        for x, y in vectors(a, b):
            actual = probe(*words(x, a), *words(y, b))
            low = expected(x, y, ops)
            want = -1 if low == -1 else low | (expected(y, x, ops) << len(ops))
            assert actual == want, (a, b, x, y, hex(actual), hex(want))
            count += 2 * len(ops)

    def test(name, types, cases):
        nonlocal count
        fn = getattr(lib, f"ebi_7_numeric_{name}_{len(types)}")
        fn.argtypes = [c.POINTER(c.c_uint8), *types]
        for *inputs, status, result in cases:
            out = c.c_uint8(99)
            got = fn(c.byref(out), *inputs), out.value
            assert got == (status, result), (name, inputs, got, status, result)
            count += 1

    longs = (c.c_int64, c.c_int64)
    mixed = (c.c_int64, c.c_double)
    test("guarded", longs, [(2**53 + 1, 2**53, 0, 0), (-2**53 - 1, -2**53, 0, 1)])
    test("nested", longs, [(2**53, 2**53, 0, 1), (2**53 + 1, 2**53, 0, 0)])
    test("strict", mixed, [(0, 1.0, 1, 99), (1, 1.0, 0, 0), (2, 1.0, 3, 99)])
    test("reverse", mixed, [(0, 1.0, 3, 99)])
    test("different", mixed, [(1, 1.0, 0, 1), (2, 1.0, 3, 99)])
    test("rounded_equal", mixed, [(2**53 + 1, float(2**53), 0, 1),
                                  (2**53 + 2, float(2**53), 0, 0)])
    test("widen", (c.c_float, c.c_double), [(1.0, math.nextafter(1.0, math.inf), 0, 1),
                                            (1.0, 1.0, 0, 0)])
    test("integral", (c.c_int32, c.c_uint64), [(-1, 0, 0, 1), (2**31 - 1, MASK, 0, 1),
                                               (123, 123, 0, 0)])
    test("bounded", (c.c_int32, c.c_uint8), [(255, 255, 0, 1), (256, 0, 0, 0), (-1, 255, 0, 0)])
    test("single", (c.c_float, c.c_float), [(2, 3, 0, 1), (-1, 1, 0, 0),
                                            (-0.0, 2, 0, 0), (2.0**120, 256.0, 1, 99)])
    for name in ("literal", "field"):
        test(name, (c.c_float,), [(1.1, 0, 1), (1.0, 0, 0)])
    test("signed", (c.c_float,), [(-1.1, 0, 1), (1.1, 0, 0)])
    test("direct", (c.c_float,), [(1.0, 0, 0), (1.0 + 2.0**-23, 0, 1)])
    test("small", (c.c_int8,), [(-128, 0, 1), (0, 0, 0)])
    test("large", (c.c_uint8,), [(255, 0, 0), (254, 0, 1)])
    test("wide", (c.c_uint64,), [(MASK, 0, 1), (2**63, 0, 0)])
    for name, value in (("zero", 1), ("sign", 0), ("exact", 0), ("unequal", 1)):
        test(name, (), [(0, value)])
    return count


def inspect_ir(ir):
    def body(name):
        match = re.search(r"^define [^\n]+@ebi_7_numeric_" + name + r"_\d+\(.*?^}", ir, re.M | re.S)
        assert match, name
        return match[0]

    for name in ("literal", "signed", "direct", "field"):
        fragment = body(name)
        assert "fcmp oeq float" in fragment and "fpext" not in fragment, fragment
    assert "sitofp" in body("rounded_equal")
    assert "fpext" in body("widen")
    for number, (a, b) in enumerate(PAIRS):
        ops = OPS if a == b else EXACT
        for i in range(len(ops) * 2):
            fragment = body(f"pair{number}op{i}")
            assert "sitofp" not in fragment and "uitofp" not in fragment, fragment


def main():
    compiler = Path(sys.argv[1]).resolve()
    cxx = os.environ.get("EBI_CXX", "clang++-21")
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        sources(root)
        subprocess.run([cxx, "-std=c++20", "-O2", "-fPIC", "-c", "probe.cpp"],
                       cwd=root, check=True)
        for level in range(4):
            dest = root / f"O{level}"
            subprocess.run([compiler, "build", "numeric.ebi", f"-O{level}", "--emit-llvm", "-o", dest],
                           cwd=root, check=True)
            inspect_ir((dest / "numeric.before.ll").read_text())
            library = dest / "probe.so"
            subprocess.run([cxx, "-shared", "probe.o", dest / "numeric.o", "-o", library],
                           cwd=root, check=True)
            print(f"O{level}: {exercise(c.CDLL(str(library)))} native comparisons")


if __name__ == "__main__":
    main()
