"""C15. Exercise numeric SSA joins, public slots and specialized native calls."""

import ctypes as c
from itertools import product
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
from tempfile import TemporaryDirectory

from llvm_integer_division import MAX, MIN, UMAX, Wide, qr
from module_contracts import inventory, invoke, package, source


VALUES = Path(__file__).with_suffix("") / "values.ebi"
TYPES = {"true | false": c.c_uint8, "ebi:i32()": c.c_int32, "ebi:u8()": c.c_uint8,
         "ebi:f32()": c.c_float, "ebi:f64()": c.c_double, "ebi:i128()": Wide}
WORDS = {32: c.c_uint32, 64: c.c_uint64, 128: Wide}
INTEGERS = (-(1 << 31), -67, -1, 0, 1, 7, 99, (1 << 31) - 1)
FLOATS = (0.0, -0.0, 1.0, 1.1, -1.5, 2.0**-1074, 2.0**-149, 2.0**128, -1.5 * 2.0**1023)


def bits(value, width=64):
    return int.from_bytes(struct.pack("<d" if width == 64 else "<f", value), "little")


def integer(n, width=32):
    return 0, n % (1 << width)


def double(n):
    return 1, bits(n)


def single(n):
    return 2, bits(n, 32)


def word(kind, n):
    return Wide(n, n >> 64) if kind is Wide else kind(n)


def layout(info, expected=None, passing="caller-owned result slot"):
    assert info["encoding"] == "numeric-union" and info["passing"] == passing, info
    formats = info["alternatives"]
    observed = [(x["tag"], x["kind"], x["bits"], x.get("signed")) for x in formats]
    if expected is not None:
        assert observed == expected, info
    width = max(x["bits"] for x in formats)
    assert all(x["domains"] for x in formats), info
    assert (info["tag_bits"], info["tag_offset"]) == (8, width // 8)
    assert (info["payload_bits"], info["payload_offset"]) == (width, 0)
    assert (info["bytes"], info["alignment"]) == (width // 4, width // 8)
    return observed


I32 = (0, "integer", 32, True)
I128 = (0, "integer", 128, True)
F32 = (2, "binary32", 32, None)
F64 = (1, "binary64", 64, None)


class Host:
    """Use exact native argument widths and compare every byte, including both guards."""

    def __init__(self, path, module):
        self.abi = json.loads((path / (module + ".abi.json")).read_text())
        assert not self.abi["resource_context"] and not self.abi["runtime_imports"]
        self.codes = self.abi["status"] | self.abi["atoms"] | self.abi["error_atoms"]
        self.codes["ok"] = 0
        library = path / "host.so"
        subprocess.run([os.environ.get("EBI_CXX", "clang++-21"), "-shared", *path.glob("*.o"),
                        "-o", library], check=True)
        self.lib = c.CDLL(str(library))
        self.entries = {e["function"].split(":")[1].split("/")[0]: e for e in self.abi["entries"]
                        if e["visibility"] == "external"}
        self.seen = set()
        self.count = 0

    def check(self, name, args, expected):
        entry = self.entries[name]
        fn = getattr(self.lib, entry["symbol"])
        params = []
        for value, p in zip(args, entry["parameters"], strict=True):
            if p.get("encoding") == "numeric-union":
                layout(p, passing="tag and payload")
                tag, raw = value
                params.extend((c.c_uint8(tag), word(WORDS[p["payload_bits"]], raw)))
            else:
                params.append(word(TYPES[p["type"]], value))
        output = (c.c_longdouble * 4)()
        c.memset(output, 0xA5, c.sizeof(output))
        wanted = bytearray(output)
        status = 0
        info = entry["payload"]
        size = info["bytes"]
        if isinstance(expected, str):
            status = self.codes[expected]
        else:
            if isinstance(expected, tuple):
                layout(info)
                tag, raw = expected
                data = raw.to_bytes(size // 2, "little") + tag.to_bytes(size // 2, "little")
            elif isinstance(expected, float):
                data = struct.pack("<f", expected)
            else:
                data = int(expected).to_bytes(size, "little")
            assert len(data) == size
            wanted[16:16 + size] = data
        actual = fn(c.byref(output, 16), *params)
        assert (actual, bytes(output)) == (status, wanted), (
            name, args, expected, actual, status, bytes(output).hex(), wanted.hex())
        self.seen.add(name)
        self.count += 1

    def finish(self):
        assert self.seen == self.entries.keys(), self.entries.keys() - self.seen
        return self.count


def boundaries(host):
    check = host.check
    for name, formats in {
        "id": [I32, F64], "small": [(0, "integer", 8, False), F32],
        "gaps": [(0, "integer", 8, True), F64], "triple": [I32, F64, F32], "fp": [F64, F32],
        "wide": [I128, F64], "large": [(0, "integer", 128, False), F32],
        "raw": [(0, "integer", 64, False), F64],
    }.items():
        entry = host.entries[name]
        assert not entry["tagged"]
        layout(entry["payload"], formats)
        layout(entry["parameters"][0], formats, "tag and payload")
    assert set(host.entries["gaps"]["payload"]["alternatives"][0]["domains"]) == {"-20..-1", "5..33"}
    assert host.lib.ebi_6_values_id_1(None, c.c_uint8(0), c.c_uint64(3)) == 2
    for tag in range(256):
        check("discard", [(tag, 0)], True if tag in (0, 1) else "badarg")
    for n in range(-128, 128):
        v = integer(n, 8)
        check("gaps", [v], v if -20 <= n <= -1 or 5 <= n <= 33 else "badarg")
        check("small", [v], v)
    for name, tag, width in (("gaps", 0, 8), ("small", 0, 8), ("id", 0, 32),
                             ("fp", 2, 32), ("large", 2, 32), ("wide", 1, 64)):
        for high in (1 << width, (1 << host.entries[name]["payload"]["payload_bits"]) - 1):
            check(name, [(tag, high)], "badarg")
    for raw in (0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000001234, 0x7FF0000000000001):
        for name in ("id", "discard", "triple", "fp", "wide"):
            check(name, [(1, raw)], "nonfinite")
        check("raw", [(0, raw)], (0, raw))
        check("wide", [(0, raw)], (0, raw))
    for raw in (0xFF800000, 0x7F800000, 0x7F800001, 0x7FC01234):
        for name in ("small", "triple", "fp", "large"):
            check(name, [(2, raw)], "nonfinite")
        check("triple", [(0, raw)], (0, raw))
    for n in (*INTEGERS, MIN, MIN + 1, MAX, 2**53 + 1, -(2**100 + 1)):
        value = integer(n, 128)
        check("wide", [value], value)
        check("large", [value], value)
        check("checked", [value], float(n))
        check("invariant", [True, n], integer(0, 128))
        check("edge", [True, n], integer(n * n, 128) if n * n <= MAX else "integer_limit")
        for name in ("edge", "invariant"):
            check(name, [False, n], double(-0.0))
    check("large", [(0, UMAX)], (0, UMAX))
    for x in FLOATS:
        check("wide", [double(x)], double(x))
        check("checked", [double(x)], x if abs(x) < 2**128 else "overflow")
    for x in (0.0, -0.0, 1.0, 1.1, -1.5, 2.0**-149, 3.4028234663852886e38):
        for name in ("fp", "small", "large"):
            check(name, [single(x)], single(x))
        check("sf", [single(x)], x == 1.1)
        check("literal", [single(x)], False)
    check("literal", [double(1.1)], True)
    check("sf", [integer(1)], False)
    for result, raw in enumerate((0x3F800001, 0x3F800000, 0xBF800001, 0xBF800000), 1):
        check("midpoint", [(2, raw)], result)
        check("midpoint", [(0, raw)], 0)


def selections(host):
    check = host.check
    values = [integer(n) for n in INTEGERS] + [double(x) for x in FLOATS]
    zeros = {integer(0): 5, double(0.0): 4, double(-0.0): 3}
    literals = zeros | {integer(1): 1, double(1.0): 2}
    for a, b in product(values, repeat=2):
        for name in ("matches", "same", "exact", "not_same"):
            check(name, [a, b], (a == b) != (name == "not_same"))
        for flag in (False, True):
            check("keep", [flag, a, b], a if flag else b)
    for n in INTEGERS:
        check("guarded", [integer(n)], 0 < n <= 10)
        check("narrowed", [integer(n)], integer(n + 1, 128))
        check("widen", [integer(n)], integer(n, 128))
        check("fp_check", [integer(n)], float(n))
        for flag in (True, False):
            check("widen_gap", [flag, 255, n], integer(255 if flag else n, 128))
    for x in FLOATS:
        check("guarded", [double(x)], True)
        check("narrowed", [double(x)], double(1.0) if x else "badarith")
        check("widen", [double(x)], double(x))
        check("fp_check", [double(x)], x if abs(x) < 2**128 else "overflow")
        for flag in (True, False):
            check("join_fp", [flag, -0.0, x], single(-0.0) if flag else double(x))
    for v in values:
        check("id", [v], v)
        check("distinct", [v], True)
        check("lit", [v], literals.get(v, 6))
        for flag in (False, True):
            check("joined_three", [flag, v, 1.1], v if flag else single(1.1))
            for name in ("merged_status", "reply"):
                assert host.entries[name]["tagged"]
                check(name, [flag, v], v if flag else "empty")
            check("read", [flag, v], v if flag else integer(42))
            check("optional", [flag, v], v if flag else integer(42))
            check("unwrap", [flag, v], v if flag else "match")
        for name in ("loop", "even", "odd"):
            check(name, [100001, v], v)
        check("ok_even", [100001, v], "empty")
        check("ok_odd", [100001, v], v)
        for n in (0, 1, 2, 100001):
            expected = double(1.0) if (v[0] == 0) == (n % 2 == 1) else integer(-1)
            check("rotate", [n, v], expected if n else v)
    for x in (0.0, -0.0, 1.0, 1.1, 2.0**-149):
        check("fp_check", [single(x)], x)
        for y in (0.0, -0.0, 1.0, 1.1, 2.0**-149):
            check("check_fp", [single(x), double(y)],
                  bits(struct.unpack("<f", struct.pack("<f", x))[0]) == bits(y))
        check("check_fp", [single(x), integer(1)], False)
    for v in values + [single(1.1), single(-0.0)]:
        check("triple", [v], v)
        check("kind", [v], 2 if v[0] == 0 else 1)
        check("precise", [v, -0.0], v if v[0] else double(-0.0))
    for x, y in product(INTEGERS, FLOATS):
        check("caught", [x, y], integer(qr(7, x)[0], 128) if x else double(y))
        check("abort", [x, y], "stop")
        for n, result in enumerate((integer(x), double(y), integer(-1))):
            check("tagged", [n, x, y], result)
        for flag in (False, True):
            expected = integer(x) if flag else double(y)
            for name in ("pick", "joined", "product", "field", "route"):
                check(name, [flag, x, y], expected)
            check("nested", [flag, x, y], integer(x))
            check("first", [flag, x, y], "left" if x == 0 else
                  "right" if bits(y) == 0 else expected)


def inspect_ir(ir):
    def body(name):
        return ir.split(f"define i32 @ebi_6_values_{name}_")[1].split("\n}")[0]

    for name in ("joined", "nested", "product", "join_fp", "joined_three", "invariant"):
        assert "phi i8" in body(name) and "alloca " not in body(name), name
        assert not re.search(r"\b(?:[su]itofp|fp(?:trunc|ext)) ", body(name)), name
    assert "phi i256" in body("invariant")
    for name, target in (("even", "odd"), ("odd", "even"),
                         ("ok_even", "ok_odd"), ("ok_odd", "ok_even")):
        assert f"musttail call i32 @ebi_6_values_{target}_2(ptr %out" in body(name)
    assert body("rotate").count("br label %loop") == 3
    assert "result.success" in body("read")


PROVIDER = """-export_ebi([pick/3]).
-spec pick(boolean(), A, A) -> A.
pick(true,X,_) -> X;
pick(false,_,Y) -> Y.
"""
REQUEST = "-specialize(pick/3, [{A,i32() | f64()}]).\n"
CLIENT = """-export([choose/3,rev/3,relay/3,pass/3]).
-type mixed() :: i32() | f64().
-spec choose(boolean(),i32(),f64()) -> mixed().
choose(B,X,Y) -> ship:pick(B,X,Y).
-spec rev(boolean(),i32(),f64()) -> f64() | i32().
rev(B,X,Y) -> ship:pick(B,Y,X).
-spec relay(boolean(),i32(),f64()) -> boolean().
relay(B,X,Y) -> Z = ship:pick(B,X,Y), is_integer(Z) andalso Z > 0.
-spec pass(boolean(),mixed(),mixed()) -> mixed().
pass(B,X,Y) -> ship:pick(B,X,Y).
"""


def specialized(root):
    calls = builds = 0
    for request in ("", REQUEST):
        path = root / ("explicit" if request else "inferred")
        provider = source(path, "lib", "ship", PROVIDER + request)
        interface = package(path, provider, "package")
        saved = inventory(interface.parent)
        client = source(path, "app", "client", CLIENT)
        local = source(path, "one", "client", PROVIDER + request + CLIENT.replace("ship:", ""))
        routes = ((local,), (client, provider), (client, interface))
        for files, level, partial in product(routes, range(4), (False, True)):
            with TemporaryDirectory(dir=path) as tmp:
                dest = Path(tmp) / "out"
                flags = [] if partial else ["--no-partial-specialization"]
                if level in (0, 2):
                    flags.extend(["--no-inline", "--no-variant-layout"])
                core = invoke(root, "build", *files, f"-O{level}", *flags, "-o", dest,
                              "--emit-llvm", "--dump-core")
                assert f"A=ebi:i32() | ebi:f64() requests={int(bool(request))}" in core, core
                assert "A=ebi:f64() | ebi:i32()" in core, core
                ir = (dest / "client.before.ll").read_text()
                before_call = ir.split("define i32 @ebi_6_client_choose_3(")[1].split(
                    "call i32 @ebi.private.", 1)[0]
                assert "insertvalue " not in before_call, before_call
                host = Host(dest, "client")
                instances = [e for e in host.abi["entries"] if "$ebi$inst$" in e["function"]]
                assert len(instances) == 2, instances
                for e in instances:
                    layout(e["payload"], [I32, F64])
                    for arg in e["parameters"][1:]:
                        layout(arg, [I32, F64], "tag and payload")
                for flag, x, y in product((False, True), INTEGERS, FLOATS):
                    chosen = integer(x) if flag else double(y)
                    host.check("choose", [flag, x, y], chosen)
                    host.check("rev", [not flag, x, y], chosen)
                    host.check("relay", [flag, x, y], flag and x > 0)
                    host.check("pass", [flag, integer(x), double(y)], chosen)
                for flag in (False, True):
                    host.check("pass", [flag, double(1), (3, 0)], "badarg")
                    host.check("pass", [flag, (1, bits(math.inf)), integer(2)], "nonfinite")
                calls += host.finish()
                builds += 1
        assert inventory(interface.parent) == saved
    print(f"PASS {calls} native calls across {builds} specialized builds")


def rejected(root):
    for arg, result, body, error in (
        ("i32() | f64()", "boolean()", "X == X", "E_NUMERIC_COMPARISON"),
        ("i32() | f64()", "boolean()", "X == 1.0", "E_NUMERIC_COMPARISON"),
        ("f32() | f64()", "boolean()", "X < 1.0", "E_NUMERIC_COMPARISON"),
        ("f32()", "number()", "X", "cannot preserve the numeric format"),
        ("u128() | -1 | f64()", "u128() | -1 | f64()", "X", "E_LLVM_RANGE"),
        ("i32() | ok", "i32() | ok", "X", "E_LLVM_UNSUPPORTED"),
    ):
        bad = source(root, "bad", "bad", f"""-export([run/1]).
-spec run({arg}) -> {result}.
run(X) -> {body}.""")
        dest = root / "rejected"
        invoke(root, "build", bad, "-o", dest, error=error)
        assert not dest.exists()


def main(root):
    rejected(root)
    for level in range(4):
        dest = root / f"values{level}"
        flags = ["--no-inline", "--no-monad-normalization"] if level in (0, 2) else []
        invoke(root, "build", VALUES, "--emit-llvm", f"-O{level}", *flags, "-o", dest)
        inspect_ir((dest / "values.before.ll").read_text())
        host = Host(dest, "values")
        boundaries(host)
        selections(host)
        print(f"PASS O{level} with {host.finish()} native union checks")
    specialized(root)


if __name__ == "__main__":
    with TemporaryDirectory() as directory:
        main(Path(directory))
