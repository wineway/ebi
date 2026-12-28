"""C15. Check integer div and rem against unbounded Python arithmetic at O0–O3."""

import ctypes as c
from itertools import product
import json
import os
from pathlib import Path
import random
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


EBI = Path(sys.argv[1]).resolve()
MIN = -(1 << 127)
MAX = (1 << 127) - 1
UMAX = (1 << 128) - 1
FACTOR = (1 << 521) + 17
LITERAL = (1 << 1024) - 11
HIGH = (1 << 896) - 9  # A u128 times both factors fills the 2048-bit SSA limit.
FORMATS = [f"{prefix}{bits}" for bits in (8, 16, 32, 64, 128) for prefix in ("i", "u")]
PAIRS = [(t, t) for t in (*FORMATS, "integer", "non_neg_integer")]
PAIRS += [("i128", "u128"), ("u128", "i128")]


def unsigned_pair(a, b):
    return a == b and (a.startswith("u") or a == "non_neg_integer")


def source():
    names, bodies = [], []
    for i, (a, b) in enumerate(PAIRS):
        for op in ("div", "rem"):
            name = f"pair{i}_{op}"
            names.append(f"{name}/2")
            # The quotient of a signed minimum and -1 can require an extra bit.
            result = a if op == "rem" or unsigned_pair(a, b) else "integer"
            bodies.append(f"-spec {name}({a}(), {b}()) -> {result}().\n"
                          f"{name}(X,Y) -> X {op} Y.")
    return f"""-module(intdiv).
-export([{','.join(names)}]).
-export([multiply/2, square/2, distance/2, reduced/2, restore/2, negative/2, scale/1,
         full_div/2, full_rem/2, full_after/2, small/2, literal_zero/1,
         shifted/1, mask/1, huge/1, constant/0, checked/2, signed/2, positive/2,
         skip/2, caught/2, cleanup/2, discard/2, zero/1, left_first/2, right_first/2]).
{chr(10).join(bodies)}

-spec multiply(u128(), u128()) -> non_neg_integer().
multiply(X,Y) -> (X * Y) div Y.
-spec square(integer(), integer()) -> integer().
square(X,Y) -> (X * X) div (Y * Y - 11).
-spec distance(integer(), integer()) -> integer().
distance(X,Y) -> (X * Y) rem (X - Y).
-spec reduced(integer(), integer()) -> integer().
reduced(X,Y) -> ((X * X) div Y) rem 97.
-spec restore(integer(), integer()) -> integer().
restore(X,Y) -> (X div Y) * Y + X rem Y.
-spec negative(u128(), i128()) -> integer().
negative(X,Y) -> (X div Y) rem 127.
-spec scale(u128()) -> u128().
scale(X) -> (X * {FACTOR}) div {FACTOR}.
-spec full_div(u128(), u128()) -> non_neg_integer().
full_div(X,Y) -> (X * {LITERAL} * {HIGH}) div (Y * {LITERAL} * {HIGH - 9}).
-spec full_rem(u128(), u128()) -> u128().
full_rem(X,Y) -> (X * {LITERAL} * {HIGH}) rem Y.
-spec full_after(u128(), byte()) -> integer().
full_after(X,D) ->
    try 1 div D of _ -> X * {LITERAL} * {HIGH}
    catch error:badarith -> -1 after ok end.
-spec small(u8(), i128()) -> integer().
small(X,Y) -> X div (Y * {FACTOR}).
-spec literal_zero(i128()) -> integer().
literal_zero(X) -> X rem 0.
-spec shifted(integer()) -> integer().
shifted(X) -> (X * 16) div -8.
-spec mask(integer()) -> integer().
mask(X) -> (X * 17) rem -16.
-spec huge(integer()) -> integer().
huge(X) -> -{LITERAL} rem X.
-spec constant() -> i32().
constant() -> (-{LITERAL} div {FACTOR}) rem 65537.

-spec checked(i128(), i128()) -> {{ok,u128()}} | {{error,overflow}}.
checked(X,Y) -> ebi_num:checked(u128, X div Y).
-spec signed(u128(), u128()) -> {{ok,i128()}} | {{error,overflow}}.
signed(X,Y) -> ebi_num:checked(i128, X div Y).
-spec positive(integer(), integer()) -> boolean().
positive(X,Y) when X div Y > 0 -> true;
positive(_,_) -> false.
-spec skip(integer(), integer()) -> boolean().
skip(X,Y) -> Y =:= 0 orelse X rem Y > 0.
-spec caught(integer(), integer()) -> integer().
caught(X,Y) -> try X rem Y catch error:badarith -> 42 end.
-spec cleanup(integer(), integer()) -> integer().
cleanup(X,Y) -> try X div Y after 1 = X end.
-spec discard(integer(), integer()) -> u8().
discard(X,Y) -> X rem Y, 11.
-spec zero(integer()) -> integer().
zero(X) -> try X div 0 catch error:badarith -> 7 end.

-spec left(integer(), integer()) -> integer().
left(K,V) -> 1 rem K, V.
-spec right(integer(), integer()) -> integer().
right(K,V) -> 1 = K, V.
-spec left_first(integer(), integer()) -> integer().
left_first(K,V) -> left(K,V) div right(K,V).
-spec right_first(integer(), integer()) -> integer().
right_first(K,V) -> right(K,V) rem left(K,V).
"""


def incompatible(root):
    for types, result, expr in (
        ("i128(), i128()", "i128()", "X div Y"),
        ("integer(), i128()", "u128()", "X rem Y"),
        ("integer(), f32()", "integer()", "X div Y"),
        ("f64(), integer()", "integer()", "X rem Y"),
    ):
        (root / "bad.ebi").write_text(f"-module(bad).\n-spec f({types}) -> {result}.\n"
                                       f"f(X,Y) -> {expr}.\n")
        for mode in ("check", "verify", "build"):
            p = subprocess.run([EBI, mode, "bad.ebi", "-o", "out"], cwd=root, text=True,
                               capture_output=True)
            assert p.returncode == 1 and "bad.ebi:3:" in p.stderr and "type mismatch" in p.stderr, p
            assert not (root / "out").exists(), p

    for expr, diagnostic in (
        (f"{1 << 1024} rem X", "integer literal exceeds"),
        (f"(X * {LITERAL} * {HIGH * 2}) div 3", "arithmetic expression exceeds"),
    ):
        (root / "bad.ebi").write_text("-module(bad).\n-export([f/1]).\n"
                                       f"-spec f(u128()) -> integer().\nf(X) -> {expr}.\n")
        subprocess.run([EBI, "check", "bad.ebi"], cwd=root, check=True)
        p = subprocess.run([EBI, "build", "bad.ebi", "-o", "out"], cwd=root, text=True,
                           capture_output=True)
        assert p.returncode == 1 and "E_LLVM_UNSUPPORTED" in p.stderr and diagnostic in p.stderr, p
        assert not (root / "out").exists(), p


def inspect_ir(folder):
    before = (folder / "intdiv.before.ll").read_text()
    for width in re.findall(r"\b[us](?:div|rem) i(\d+)", before):
        assert int(width) <= 128, width
    assert not re.search(r"\b[us](?:div|rem) i\d+ [^,\n]+, 0\b", before)
    for name, order in (("left_first", ["left", "right"]), ("right_first", ["right", "left"])):
        fn = re.search(r"^define [^\n]+@ebi_6_intdiv_" + name + r"_2\(.*?^}", before, re.M | re.S)
        calls = re.findall(r"call i32 @ebi_6_intdiv_(left|right)_2", fn[0])
        assert calls == order, (name, calls)


def qr(x, y):
    q = abs(x) // abs(y)
    if (x < 0) != (y < 0):
        q = -q
    return q, x - q * y


def limits(kind):
    if kind == "integer":
        return MIN, MAX
    if kind == "non_neg_integer":
        return 0, UMAX
    bits = int(kind[1:])
    lo = -(1 << (bits - 1)) if kind.startswith("i") else 0
    return lo, lo + (1 << bits) - 1


def pairs(a, b):
    def edges(kind):
        lo, hi = limits(kind)
        points = {lo, lo + 1, -7, -2, -1, 0, 1, 2, 7, hi - 1, hi}
        for k in (1 << 63, 1 << 64, 1 << 127):
            points.update((k - 1, k, k + 1, -k - 1, -k, -k + 1))
        return sorted(x for x in points if lo <= x <= hi)

    yield from product(edges(a), edges(b))
    rng = random.Random(a + b)
    for _ in range(128):
        yield rng.randint(*limits(a)), rng.randint(*limits(b))


class Wide(c.Structure):
    # The System V x86-64 entries below pass at most two 128-bit parameters,
    # each in two consecutive integer registers after the result pointer.
    _fields_ = [("low", c.c_uint64), ("high", c.c_uint64)]


def exercise(lib, report):
    # A cleanup may return the ordinary atom ok, distinct from ABI success.
    status = report["status"] | {"overflow": report["atoms"]["overflow"]}
    entries = {}
    count = 0
    for info in report["entries"]:
        if info["visibility"] != "external":
            continue
        name = info["function"].split(":")[1].split("/")[0]
        fn = getattr(lib, info["symbol"])
        types = [Wide if p["bytes"] == 16 else getattr(c, f"c_uint{8 * p['bytes']}")
                 for p in info["parameters"]]
        fn.argtypes = [c.c_void_p, *types]
        entries[name] = fn, types, info["payload"]["bytes"]

    def check(name, args, value=None, reason="ok"):
        nonlocal count
        fn, types, size = entries[name]
        inputs = [Wide(x, x >> 64) if t is Wide else t(x) for t, x in zip(types, args, strict=True)]
        storage = (c.c_longdouble * 3)()
        c.memset(storage, 0xA5, c.sizeof(storage))
        expected = bytearray(storage)
        if reason == "ok":
            expected[16:16 + size] = value.to_bytes(size, "little", signed=value < 0)
        actual = fn(c.byref(storage, 16), *inputs)
        assert actual == status[reason] and bytes(storage) == expected, (
            name, args, actual, bytes(storage).hex(), reason, value)
        count += 1

    def integer(name, args, value):
        check(name, args, value, "ok" if MIN <= value <= MAX else "integer_limit")

    for i, (a, b) in enumerate(PAIRS):
        for x, y in pairs(a, b):
            if not y:
                for op in ("div", "rem"):
                    check(f"pair{i}_{op}", (x, y), reason="badarith")
                continue
            q, r = qr(x, y)
            if unsigned_pair(a, b):
                check(f"pair{i}_div", (x, y), q)
            else:
                integer(f"pair{i}_div", (x, y), q)
            check(f"pair{i}_rem", (x, y), r)

    for x, y in pairs("integer", "integer"):
        integer("square", (x, y), qr(x * x, y * y - 11)[0])
        if x == y:
            check("distance", (x, y), reason="badarith")
        else:
            integer("distance", (x, y), qr(x * y, x - y)[1])
        if y:
            q, r = qr(x, y)
            check("reduced", (x, y), qr(qr(x * x, y)[0], 97)[1])
            check("restore", (x, y), x)
            check("checked", (x, y), q, "overflow" if q < 0 else "ok")
            check("positive", (x, y), int(q > 0))
            check("skip", (x, y), int(r > 0))
            check("caught", (x, y), r)
        else:
            for name in ("reduced", "restore", "checked", "positive"):
                check(name, (x, y), reason="badarith")
            check("skip", (x, y), 1)
            check("caught", (x, y), 42)

    # The full unsigned product and the signed handler need distinct
    # cleanup paths. A shared signed phi would require 2049 bits.
    for x, d in product((0, 1, UMAX), (0, 1, 255)):
        integer("full_after", (x, d), x * LITERAL * HIGH if d else -1)
    for x, y in pairs("u128", "u128"):
        if y:
            check("multiply", (x, y), x)
            check("signed", (x, y), x // y, "overflow" if x // y > MAX else "ok")
        else:
            check("multiply", (x, y), reason="badarith")
            check("signed", (x, y), reason="badarith")
    for x, y in pairs("u128", "i128"):
        if y:
            check("negative", (x, y), qr(qr(x, y)[0], 127)[1])
        else:
            check("negative", (x, y), reason="badarith")
    for x in (0, 1, 23, MAX, MAX + 1, UMAX):
        check("scale", (x,), x)
        for y in (0, 1, 2, 97, MAX + 1, UMAX):
            if y:
                check("full_div", (x, y), (x * HIGH) // (y * (HIGH - 9)))
                check("full_rem", (x, y), (x * LITERAL * HIGH) % y)
            else:
                check("full_div", (x, y), reason="badarith")
                check("full_rem", (x, y), reason="badarith")
    check("literal_zero", (MIN,), reason="badarith")
    check("small", (255, -1), 0)
    check("small", (255, 0), reason="badarith")
    for x in (MIN, MIN + 1, -121, -1, 0, 1, 123, MAX):
        integer("shifted", (x,), -2 * x)
        check("mask", (x,), qr(x * 17, -16)[1])
        check("zero", (x,), 7)
        if x:
            check("huge", (x,), qr(-LITERAL, x)[1])
        else:
            check("huge", (x,), reason="badarith")
    check("constant", (), qr(qr(-LITERAL, FACTOR)[0], 65537)[1])
    check("discard", (MIN, -1), 11)
    check("discard", (MIN, 0), reason="badarith")
    check("cleanup", (1, -1), -1)
    check("cleanup", (1, 0), reason="badarith")
    check("cleanup", (0, 0), reason="match")
    check("cleanup", (0, 1), reason="match")
    check("left_first", (0, 3), reason="badarith")
    check("right_first", (0, 3), reason="match")
    check("left_first", (1, 0), reason="badarith")
    check("right_first", (1, 0), reason="badarith")
    return count


def linked(root):
    # A scalar import may call into a 128-bit division. The LTO objects have
    # to link without compiler-rt, even with inlining disabled.
    (root / "peer.ebi").write_text("""-module(peer).
-export([quotient/2, remainder/2]).
-spec quotient(integer(), integer()) -> integer().
quotient(X,Y) -> X div Y.
-spec remainder(i64(), i64()) -> i64().
remainder(X,Y) -> X rem Y.
""")
    (root / "client.ebi").write_text("""-module(client).
-export([run/2]).
-spec run(integer(), integer()) -> i64().
run(X,Y) -> peer:remainder(peer:quotient(X,Y) rem 97, -11).
""")
    cxx = os.environ.get("EBI_CXX", "clang++-21")
    args = [EBI, "build", "client.ebi", "peer.ebi", "-O2", "--no-inline"]
    subprocess.run([*args, "-o", "plain"], cwd=root, check=True)
    for mode in ("thin", "full"):
        dest = root / mode
        command = [*args, "--lto", mode, "-o", dest]
        subprocess.run(command, cwd=root, check=True)
        subprocess.run([*command, "--verify-only"], cwd=root, check=True)
        for name in ("client.o", "peer.o"):
            assert (dest / name).read_bytes() == (root / "plain" / name).read_bytes()
        library = dest / "client.so"
        subprocess.run([cxx, "-fno-lto", "-shared", "-nostdlib", "-Wl,--no-undefined",
                        *dest.glob("*.lto.obj"), "-o", library], cwd=root, check=True)
        run = c.CDLL(str(library)).ebi_6_client_run_2
        run.argtypes = [c.POINTER(c.c_int64), Wide, Wide]
        count = 0
        for x, y in pairs("integer", "integer"):
            out = c.c_int64(97)
            status = run(c.byref(out), Wide(x, x >> 64), Wide(y, y >> 64))
            if not y:
                expected = 1, 97
            elif x == MIN and y == -1:
                expected = 4, 97
            else:
                q, _ = qr(x, y)
                reduced = qr(q, 97)[1]
                expected = 0, qr(reduced, -11)[1]
            assert (status, out.value) == expected, (mode, x, y, status, out.value, expected)
            count += 1
        print(f"{mode} LTO passed {count} linked calls", flush=True)


def main():
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        incompatible(root)
        linked(root)
        (root / "intdiv.ebi").write_text(source())
        for mode in ("check", "verify"):
            subprocess.run([EBI, mode, "intdiv.ebi"], cwd=root, check=True)
        for level in range(4):
            dest = root / f"O{level}"
            subprocess.run([EBI, "build", "intdiv.ebi", f"-O{level}", "--emit-llvm", "-o", dest],
                           cwd=root, check=True)
            inspect_ir(dest)
            report = json.loads((dest / "intdiv.abi.json").read_text())
            lib = dest / "intdiv.so"
            subprocess.run([os.environ.get("EBI_CXX", "clang++-21"), "-shared", dest / "intdiv.o",
                            "-o", lib], cwd=root, check=True)
            print(f"O{level}: {exercise(c.CDLL(str(lib)), report)} native checks", flush=True)


if __name__ == "__main__":
    main()
