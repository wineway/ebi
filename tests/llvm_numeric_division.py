"""C15. Compare native / with integer arithmetic on exact binary ratios at O0–O3."""

import ctypes as c
from itertools import product
import json
import os
from pathlib import Path
import random
import re
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


SOURCE = """-module(division).
-export([ordinary/2, single/2, double/2, literal/0, direct/0, third/1,
         positive/2, alternative/2, reverse_guard/2, short/3, either/3,
         caught/2, cleanup/3, discarded/2, intermediate/2, left_first/2, right_first/2,
         converted/2, widened/2, integral/2, remainder/2]).
-type small() :: f32().
-check({single/2, [pure]}).

-spec ordinary(float(), float()) -> float().
ordinary(X,Y) -> X / Y.
-spec single(small(), f32()) -> small().
single(X,Y) -> X / Y.
-spec double(f64(), f64()) -> f64().
double(X,Y) -> X / Y.
-spec literal() -> float().
literal() -> 7.0 / 2.0.
-spec direct() -> f32().
direct() -> 1.00000005960464477539062500000001 / 1.0.
-spec third(f32()) -> f32().
third(X) -> X / 3.0.

-spec positive(f32(), f32()) -> boolean().
positive(X,Y) when X / Y > 0.0 -> true;
positive(_,_) -> false.
-spec alternative(f64(), f64()) -> boolean().
alternative(X,Y) when X / Y > 0.0; Y == 0.0 -> true;
alternative(_,_) -> false.
-spec reverse_guard(float(), float()) -> boolean().
reverse_guard(X,Y) -> if not (X / Y > 0.0) -> true; true -> false end.
-spec short(boolean(), f32(), f32()) -> boolean().
short(B,X,Y) -> B andalso X / Y > 0.0.
-spec either(boolean(), f64(), f64()) -> boolean().
either(B,X,Y) -> B orelse X / Y > 0.0.

-spec caught(f32(), f32()) -> f32().
caught(X,Y) -> try X / Y catch error:badarith -> -1.0 end.
-spec cleanup(f32(), f32(), i64()) -> f32().
cleanup(X,Y,K) -> try X / Y after 1 = K end.
-spec discarded(f64(), f64()) -> u8().
discarded(X,Y) -> X / Y, 42.
-spec intermediate(f32(), f32()) -> f32().
intermediate(X,Y) -> (X / Y) * Y.

-spec left(i64(), f64()) -> f64().
left(K,V) -> 1 div K, V.
-spec right(i64(), f64()) -> f64().
right(K,V) -> 1 = K, V.
-spec left_first(i64(), f64()) -> f64().
left_first(K,V) -> left(K,V) / right(K,V).
-spec right_first(i64(), f64()) -> f64().
right_first(K,V) -> right(K,V) / left(K,V).

-spec converted(i64(), i64()) -> f64().
converted(X,Y) ->
    {ok,A} = ebi_num:checked(f64,X), {ok,B} = ebi_num:checked(f64,Y), A / B.
-spec widened(f32(), f64()) -> f64().
widened(X,Y) -> {ok,A} = ebi_num:checked(f64,X), A / Y.
-spec integral(i32(), i32()) -> i64().
integral(X,Y) -> X div Y.
-spec remainder(i32(), i32()) -> i32().
remainder(X,Y) -> X rem Y.
"""


def quotient(a, b, width):
    """Return status and IEEE bits. Work in units of the smallest subnormal."""
    fraction, bias = (23, 127) if width == 32 else (52, 1023)
    sign = 1 << (width - 1)
    infinity = (2 * bias + 1) << fraction
    negative = (a ^ b) & sign
    a, b = a & (sign - 1), b & (sign - 1)
    if max(a, b) >= infinity:
        return "nonfinite", None
    if b == 0:
        return "badarith", None
    if a == 0:
        return "ok", negative

    def units(bits):
        exponent, mantissa = divmod(bits, 1 << fraction)
        return ((1 << fraction) + mantissa) << (exponent - 1) if exponent else mantissa

    n, d = units(a), units(b)
    exponent = n.bit_length() - d.bit_length()
    if n << max(-exponent, 0) < d << max(exponent, 0):
        exponent -= 1
    # At the subnormal boundary the spacing stops decreasing. Round only
    # once, including a possible carry into the next exponent or infinity.
    exponent = max(1 - bias, exponent)
    shift = fraction - exponent
    n <<= max(shift, 0)
    d <<= max(-shift, 0)
    q, r = divmod(n, d)
    if 2 * r > d or (2 * r == d and q & 1):
        q += 1
    magnitude = ((exponent + bias - 1) << fraction) + q
    if magnitude >= infinity:
        return "badarith", None
    return "ok", negative | magnitude


def vectors(width):
    fraction, bias = (23, 127) if width == 32 else (52, 1023)
    sign = 1 << (width - 1)
    values = {0, 1, 2, 3, 5}
    for exponent in (1, 2, bias // 2, bias - 1, bias, bias + 1, bias + 2,
                     bias + fraction, 2 * bias, 2 * bias + 1):
        values.update((exponent << fraction) + delta for delta in (-1, 0, 1))
    values.update([value | sign for value in values])
    inputs = sorted(values)
    pairs = list(product(inputs, repeat=2))
    rng = random.Random(width)
    pairs.extend((rng.getrandbits(width), rng.getrandbits(width)) for _ in range(3000))

    def decode(bits):
        return struct.unpack(">f" if width == 32 else ">d", bits.to_bytes(width // 8, "big"))[0]

    return [(decode(a), decode(b), *quotient(a, b, width)) for a, b in pairs]


def inspect_ir(folder):
    before = (folder / "division.before.ll").read_text()
    after = (folder / "division.ll").read_text()
    report = json.loads((folder / "division.opt.json").read_text())

    def body(ir, name):
        match = re.search(r"^define [^\n]+@ebi_8_division_" + name + r"_\d+\(.*?^}",
                          ir, re.M | re.S)
        assert match, name
        return match[0]

    for name, kind in (("single", "float"), ("double", "double"), ("ordinary", "double")):
        for stage, ir in (("before", before), ("after", after)):
            fn = body(ir, name)
            assert fn.count("fdiv " + kind + " ") == 1, fn
            assert not re.search(r"\b(fpext|fptrunc|sitofp|uitofp)\b", fn), fn
            sites = [row["float_operations"] for row in report[stage]
                     if row["symbol"] == f"ebi_8_division_{name}_2"]
            assert sites == [1], (stage, name, sites)
        assert "fcmp one " + kind in body(before, name)
    for name, order in (("left_first", ["left", "right"]), ("right_first", ["right", "left"])):
        calls = re.findall(r"call i32 @ebi_8_division_(left|right)_2", body(before, name))
        assert calls == order, (name, calls)
    assert "sitofp" in body(before, "converted")
    assert "fpext" in body(before, "widened")


def exercise(lib, report, cases):
    status = report["status"]
    entries = {e["function"].split(":")[1].split("/")[0]: e for e in report["entries"]}
    count = 0

    def entry(name, out, *args):
        fn = getattr(lib, entries[name]["symbol"])
        fn.argtypes = [c.POINTER(out), *args]
        return fn

    for name, width, kind in (("single", 32, "ebi:f32()"), ("double", 64, "ebi:f64()"),
                              ("ordinary", 64, "float()")):
        item = entries[name]
        assert [v["type"] for v in item["parameters"]] == [kind, kind]
        assert item["payload"]["type"] == kind and item["payload"]["bytes"] == width // 8
        bits, scalar = (c.c_uint32, c.c_float) if width == 32 else (c.c_uint64, c.c_double)
        fn = entry(name, bits, scalar, scalar)
        for x, y, reason, want in cases[width]:
            # A failing call must not modify even a byte in the result slot.
            out = bits(0xA5A5A5A5A5A5A5A5)
            before = out.value
            expected = status[reason], before if want is None else want
            actual = fn(c.byref(out), x, y), out.value
            assert actual == expected, (name, x, y, actual, expected)
            count += 1

    def test(name, out_type, args, rows):
        nonlocal count
        fn = entry(name, out_type, *args)
        for *inputs, reason, value in rows:
            out = out_type(97)
            actual = fn(c.byref(out), *inputs), out.value
            assert actual == (status[reason], value), (name, inputs, actual, reason, value)
            count += 1

    f, d, b, i, j = c.c_float, c.c_double, c.c_uint8, c.c_int32, c.c_int64
    large = 2.0**127
    test("literal", d, (), [("ok", 3.5)])
    # Just above the first binary32 midpoint after 1.0. Rounding to
    # binary64 before binary32 would drop the last digit and round down.
    test("direct", f, (), [("ok", 1.0 + 2.0**-23)])
    test("third", f, (f,), [(1.0, "ok", 0.3333333432674408), (6.0, "ok", 2.0)])
    test("positive", b, (f, f), [(1, 2, "ok", 1), (1, -0.0, "badarith", 97),
                                 (large, 0.5, "badarith", 97)])
    test("alternative", b, (d, d), [(1, 0, "badarith", 97), (-1, -0.0, "badarith", 97),
                                     (-1, 2, "ok", 0), (1e308, 0.1, "badarith", 97)])
    test("reverse_guard", b, (d, d), [(-1, 2, "ok", 1), (1, 0, "badarith", 97),
                                      (1e308, 0.1, "badarith", 97)])
    test("short", b, (b, f, f), [(0, 1, -0.0, "ok", 0), (1, 1, -0.0, "badarith", 97)])
    test("either", b, (b, d, d), [(1, 1, 0, "ok", 1), (0, 1, 0, "badarith", 97)])
    test("caught", f, (f, f), [(7, 2, "ok", 3.5), (1, 0, "ok", -1), (large, 0.5, "ok", -1)])
    test("cleanup", f, (f, f, j), [(7, 2, 1, "ok", 3.5), (7, 2, 0, "match", 97),
                                   (7, 0, 1, "badarith", 97), (7, 0, 0, "match", 97)])
    test("discarded", b, (d, d), [(7, 2, "ok", 42), (7, -0.0, "badarith", 97),
                                   (1e308, 0.1, "badarith", 97)])
    test("intermediate", f, (f, f), [(large, 0.5, "badarith", 97), (2.0**-149, 2, "ok", 0)])
    test("left_first", d, (j, d), [(1, 3, "ok", 1), (0, 3, "badarith", 97), (2, 0, "match", 97)])
    test("right_first", d, (j, d), [(0, 3, "match", 97), (1, 0, "badarith", 97)])
    test("converted", d, (j, j), [(7, 2, "ok", 3.5), (1, 0, "badarith", 97),
                                  (2**53 + 1, 2, "ok", 2**52)])
    test("widened", d, (f, d), [(7, 2, "ok", 3.5), (large, 0.5, "ok", 2.0**128)])
    test("integral", j, (i, i), [(7, 2, "ok", 3), (-7, 2, "ok", -3), (7, 0, "badarith", 97)])
    test("remainder", i, (i, i), [(-7, 2, "ok", -1), (7, 0, "badarith", 97)])
    return count


def main():
    compiler = Path(sys.argv[1]).resolve()
    cxx = os.environ.get("EBI_CXX", "clang++-21")
    cases = {width: vectors(width) for width in (32, 64)}
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "division.ebi").write_text(SOURCE)
        for level in range(4):
            dest = root / f"O{level}"
            subprocess.run([compiler, "build", "division.ebi", f"-O{level}", "--emit-llvm", "--opt-report",
                            "-o", dest], cwd=root, check=True)
            inspect_ir(dest)
            report = json.loads((dest / "division.abi.json").read_text())
            library = dest / "division.so"
            subprocess.run([cxx, "-shared", dest / "division.o", "-o", library],
                           cwd=root, check=True)
            print(f"O{level}: {exercise(c.CDLL(str(library)), report, cases)} native checks")


if __name__ == "__main__":
    main()
