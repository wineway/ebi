"""C14. Compare native scalar entries with exact finite rational values."""

import ctypes as c
import math
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


OPS = ("==", "/=", "=:=", "=/=", "<", "=<", ">", ">=")
TYPES = {"i32": "int32_t", "u32": "uint32_t", "i64": "int64_t", "u64": "uint64_t",
         "i128": "__int128", "u128": "unsigned __int128", "f32": "float", "f64": "double"}
PAIRS = [(x, y) for x in ("i32", "u32", "i64", "u64", "i128", "u128")
         for y in ("f32", "f64")] + [("f32", "f64")]
MASK = (1 << 64) - 1


def expected(x, y):
    if not math.isfinite(x) or not math.isfinite(y):
        return -1
    a, b = x.as_integer_ratio()
    c, d = y.as_integer_ratio()
    diff = a * d - b * c
    exact = (diff == 0 and type(x) is type(y) and
             (x != 0 or math.copysign(1, x) == math.copysign(1, y)))
    flags = (not diff, bool(diff), exact, not exact, diff < 0, diff <= 0, diff > 0, diff >= 0)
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


def vectors(integer, floating):
    if integer == "f32":
        for x in floats("f32"):
            for y in (x, -x, math.nextafter(x, math.inf), 0.0):
                yield x, y
        return
    width = int(integer[1:])
    lo = -(1 << (width - 1)) if integer[0] == "i" else 0
    hi = lo + (1 << width) - 1
    rng = random.Random(width)
    for y in floats(floating):
        candidates = {lo, hi, -1, 0, 1, rng.randint(lo, hi)}
        if math.isfinite(y):
            candidates.update((int(y) - 1, int(y), int(y) + 1))
        for x in sorted(candidates):
            if lo <= x <= hi:
                yield x, y
    for _ in range(256):
        x = rng.randint(lo, hi)
        y = c.c_float(x).value if floating == "f32" else float(x)
        yield x, y


def sources(root):
    declarations, bodies, wrappers = [], [], []
    for number, (a, b) in enumerate(PAIRS):
        calls = []
        for i, op in enumerate(OPS * 2):
            name = f"pair{number}op{i}"
            declarations.append(f"{name}/2")
            left, right = ("X", "Y") if i < len(OPS) else ("Y", "X")
            bodies.append(f"-spec {name}({a}(), {b}()) -> boolean().\n"
                          f"{name}(X, Y) -> {left} {op} {right}.")
            symbol = f"ebi_7_numeric_{name}_2"
            wrappers.append(f'extern "C" int {symbol}(uint8_t*, {TYPES[a]}, {TYPES[b]});')
            calls.append(f"    probe({symbol}, {i});")
        # The C++ adapter handles the native 128-bit calling convention. Each
        # Ebi expression is still an independent, externally callable entry.
        wrapper = """
extern "C" int test_NUM(uint64_t hi, uint64_t lo, double value) {
    const auto x = LEFT;
    const auto y = static_cast<RIGHT>(value);
    const bool valid = std::isfinite(static_cast<double>(x)) && std::isfinite(y);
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
        left = ("std::bit_cast<float>(uint32_t(lo))" if a == "f32" else
                f"static_cast<{TYPES[a]}>((static_cast<unsigned __int128>(hi) << 64) | lo)")
        wrappers.append(wrapper.replace("NUM", str(number)).replace("LEFT", left)
                        .replace("RIGHT", TYPES[b]).replace("CALLS", "\n".join(calls)))
    extras = {
        "guarded": ("i64(), f64()", "X, Y", " when X < Y -> true;\nguarded(_, _) -> false"),
        "single": ("f32(), f32()", "X, Y",
                   " -> case X of _ when X * Y > 0.0 -> true; _ -> false end"),
        "nested": ("i64(), f64()", "X, Y", " -> {1,{X,42}} == {1,{Y,42}}"),
        "strict": ("i64(), f64()", "X, Y", " -> (1 div X) =:= right(X,Y)"),
        "reverse": ("i64(), f64()", "X, Y", " -> right(X,Y) =:= (1 div X)"),
        "wide": ("u64(), f64()", "X, Y", " -> X * X > Y"),
    }
    for name, (types, args, body) in extras.items():
        declarations.append(f"{name}/2")
        bodies.append(f"-spec {name}({types}) -> boolean().\n{name}({args}){body}.")
    bodies.append("-spec right(i64(), f64()) -> f64().\nright(X,Y) -> 1 = X, Y.")
    for name, expr in (("loose", "1 == 1.0"), ("exact", "1 =:= 1.0"),
                       ("adjacent", "9007199254740993 > 9007199254740992.0")):
        declarations.append(f"{name}/0")
        bodies.append(f"-spec {name}() -> boolean().\n{name}() -> {expr}.")
    (root / "numeric.ebi").write_text("-module(numeric).\n-export([" + ",".join(declarations) +
                                      "]).\n" + "\n".join(bodies) + "\n")
    (root / "probe.cpp").write_text("#include <bit>\n#include <cassert>\n#include <cmath>\n"
                                    "#include <cstdint>\n" + "\n".join(wrappers) + "\n")


def exercise(lib):
    count = 0
    for i, pair in enumerate(PAIRS):
        probe = getattr(lib, f"test_{i}")
        probe.argtypes = [c.c_uint64, c.c_uint64, c.c_double]
        for x, y in vectors(*pair):
            bits = x if isinstance(x, int) else int.from_bytes(struct.pack(">f", x), "big")
            actual = probe(bits >> 64, bits & MASK, y)
            low = expected(x, y)
            want = -1 if low == -1 else low | (expected(y, x) << len(OPS))
            assert actual == want, (pair, x, y, hex(actual), hex(want))
            count += 2 * len(OPS)
    for name, x, y, status, result in (
        ("guarded", 2**53 + 1, float(2**53), 0, 0),
        ("guarded", -2**53 - 1, -float(2**53), 0, 1),
        ("nested", 2**53, float(2**53), 0, 1),
        ("nested", 2**53 + 1, float(2**53), 0, 0),
        ("strict", 0, 1.0, 1, 99),
        ("strict", 1, 1.0, 0, 0),
        ("strict", 2, 1.0, 3, 99),
        ("reverse", 0, 1.0, 3, 99),
        ("wide", 2**64 - 1, 2.0**127, 0, 1),
    ):
        fn = getattr(lib, f"ebi_7_numeric_{name}_2")
        fn.argtypes = [c.POINTER(c.c_uint8), c.c_uint64 if name == "wide" else c.c_int64, c.c_double]
        out = c.c_uint8(99)
        assert (fn(c.byref(out), x, y), out.value) == (status, result), name
        count += 1
    single = lib.ebi_7_numeric_single_2
    single.argtypes = [c.POINTER(c.c_uint8), c.c_float, c.c_float]
    for x, y, value in ((2, 3, 1), (-1, 1, 0), (-0.0, 2, 0), (2.0**120, 256.0, 0)):
        out = c.c_uint8(99)
        assert (single(c.byref(out), x, y), out.value) == (0, value), (x, y)
        count += 1
    for name, value in (("loose", 1), ("exact", 0), ("adjacent", 1)):
        out = c.c_uint8(99)
        fn = getattr(lib, f"ebi_7_numeric_{name}_0")
        assert (fn(c.byref(out)), out.value) == (0, value), name
        count += 1
    return count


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
            subprocess.run([compiler, "build", "numeric.ebi", f"-O{level}", "-o", dest],
                           cwd=root, check=True)
            library = dest / "probe.so"
            subprocess.run([cxx, "-shared", "probe.o", dest / "numeric.o", "-o", library],
                           cwd=root, check=True)
            print(f"O{level}: {exercise(c.CDLL(str(library)))} native comparisons")


if __name__ == "__main__":
    main()
