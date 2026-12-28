"""C15. Compare normal SSA binds with exceptions in expressions and call arguments."""

import ctypes as c
from itertools import product
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_integer_division import Wide, qr

HERE = Path(__file__).resolve().parent / "llvm_exceptions"
INPUTS = (-(1 << 31), -99, -10, -3, -1, 0, 1, 2, 3, 7, 10, 11, 97, (1 << 31) - 1)


def exercise(lib, abi):
    statuses = abi["status"] | abi["error_atoms"]
    assert abi["atoms"]["zero"] != statuses["zero"]
    entries = {}
    observed = set()
    for entry in abi["entries"]:
        if entry["visibility"] != "external":
            continue
        name = entry["function"].split(":")[1].split("/")[0]
        fn = getattr(lib, entry["symbol"])
        inputs = {"ebi:i32()": c.c_int32, "true | false": c.c_uint8,
                  "ebi:f32()": c.c_float, "ebi:i128()": Wide}
        kinds = [inputs[p["type"]] for p in entry["parameters"]]
        fn.argtypes = [c.c_void_p, *kinds]
        entries[name] = fn, kinds, entry["payload"]["bytes"]

    count = 0

    def check(name, args, expected):
        nonlocal count
        fn, kinds, size = entries[name]
        values = [Wide(v, v >> 64) if t is Wide else t(v)
                  for v, t in zip(args, kinds, strict=True)]
        storage = (c.c_longdouble * 3)()
        c.memset(storage, 0xA5, c.sizeof(storage))
        wanted = bytearray(storage)
        status = statuses["ok"]
        if isinstance(expected, str):
            status = statuses[expected]
        elif isinstance(expected, float):
            assert size == 4
            wanted[16:20] = struct.pack("<f", expected)
        else:
            wanted[16:16 + size] = expected.to_bytes(size, "little", signed=expected < 0)
        actual = fn(c.byref(storage, 16), *values)
        assert (actual, bytes(storage)) == (status, wanted), (
            name, args, expected, actual, status, bytes(storage).hex(), wanted.hex())
        observed.add(name)
        count += 1

    for x in INPUTS:
        q = qr(10, x)[0] if x else 0
        for name in ("caught", "guarded"):
            check(name, [x], q)
        for name in ("increment", "manual"):
            check(name, [x], q + 1)
        for name, reason in (("lhs", "left"), ("rhs", "right"), ("remainder", "right"),
                             ("middle", "middle"), ("negated", "left")):
            check(name, [x], reason)
        check("first", [x], "right" if x else "badarith")
        check("compare", [x], x < 7)
        check("selected", [x], ("left" if not x else 4 if x == 1 else 21))
        check("no_value", [x], 20 if x else 10)
        check("outside", [x], q if x else "badarith")
        check("rethrow", [x], x or "second")
        check("fallthrough", [x], x or "zero")
        check("of_miss", [x], "try_clause" if x else 1)
        check("result", [x], (x or 10) + 1)
        check("unmatched", [x], x + 1 if x else "zero")
        check("normal_error", [x], x if x else 6)
        check("tagged", [x], q if x else 19)
        check("destructure", [x], q + 2 * x if x else 6)
        check("plain", [x], q if x else "badarith")
        check("abort", [x], "cleanup")
        check("missed", [x], 11 if x == 1 else 32)
        check("callback", [x], x or 91)
        for b in (False, True):
            check("skip", [b, x], "right" if b and not x else not (b and q > 0))
            check("strict", [b, x], "right")
    for x in (-8.0, -1.0, -0.0, 0.0, 1.0, 4.0, 8.0):
        check("floating", [x], "right")
        check("caught_float", [x], 1.0 + (4.0 / x if x else 0.0))
    for x, y in product(INPUTS, repeat=2):
        q = qr(20, x)[0] if x else None
        r = qr(20, y)[1] if y else 8
        check("callee", [x, y], 2 * (qr(10, x)[0] if x else y))
        check("both", [x, y], (q if x else 99) + r)
        check("tuple", [x, y], (q if x else 7) * 10 + r)
        check("arguments", [x, y], 10 * (x or 17) + (y or 19))
        check("discard", [x, y], x if y else "badarith")
        check("cleanup", [x, y], qr(10, x)[0] + 1 if x and y else "badarith")
        check("overriding", [x, y], (x or "zero") if y > 0 else "cleanup")
        check("pending", [x, y], (x or 123) if y else "badarith")
        check("of_guard", [x, y], 5 if not x else "badarith" if not y else x if y == 1 else 3)
        check("of_body", [x, y], (y or "zero") if x else 77)
        check("handler", [x, y], x or y or "zero")
        check("handler_guard", [x, y], x or ("badarith" if not y else 3 if 0 < y <= 10 else 4))
        check("nested", [x, y], 2 * (5 if not y else x + 1 if x else 6))
    edges = (-(1 << 127), -(1 << 64), -1, 0, 1, (1 << 127) - 1)
    for x, y in product(edges, repeat=2):
        check("wide", [x, y], qr(qr(x, y)[0], 97)[1] if y else 1)
    assert observed == entries.keys(), entries.keys() - observed
    return count


def machine_code(objdump, obj):
    dump = subprocess.check_output([objdump, "-d", obj], text=True)

    def code(name):
        body = dump.split(f"<ebi_6_values_{name}_1>:\n")[1].split("\n\n")[0]
        raw = bytearray()
        for line in body.splitlines():
            match = re.match(r"\s*[\da-f]+:\s+((?:[\da-f]{2} )*[\da-f]{2})\s+(\S+)", line)
            assert match, line
            hexes, op = match.groups()
            if "nop" in op:
                continue
            assert not op.startswith("call"), line
            raw.extend(bytes.fromhex(hexes))
        assert raw
        return raw

    for left, right in (("caught", "guarded"), ("increment", "manual")):
        a, b = code(left), code(right)
        assert a == b, (left, right, a.hex(), b.hex())
        print(f"  {left} and {right} have identical machine code ({len(a)} bytes)")


def rejected(compiler, root):
    cases = [
        ("", "when (try X catch error:badarg -> 1 end) > 0 -> X",
         "expression is not allowed in a guard"),
        ("-total([f/1]).", "-> try X div X catch error:badarith -> 1 end",
         "effectful expression in verified function"),
        ("", "-> Y = try X catch error:_ -> 1 end, Y", "catch requires a literal"),
        ("", "-> X div erlang:error(X)", "cannot lower erlang:error/1"),
        ("", "-> try X div erlang:error({bad,X}) catch error:badarg -> 1 end",
         "cannot lower erlang:error/1"),
        ("", "-> try error(first) div 1.0 catch error:first -> X end", "type mismatch"),
        ("", "-> X div (try X catch error:other -> 2.0 end)", "type mismatch"),
        ("", "-> A = try X catch error:other -> 3 end, if A == 1.0 -> 1; true -> 2 end",
         "E_NUMERIC_COMPARISON"),
    ]
    for i, (attribute, body, diagnostic) in enumerate(cases):
        out = root / f"reject{i}"
        (root / "bad.ebi").write_text(
            f"-module(bad).\n-export([f/1]).\n{attribute}\n"
            f"-spec f(i32()) -> integer().\nf(X) {body}.\n")
        p = subprocess.run([compiler, "build", "bad.ebi", "-o", out], cwd=root,
                           text=True, capture_output=True)
        assert p.returncode == 1 and diagnostic in p.stderr, (body, p.stderr)
        assert not list(out.glob("*.o"))


def main():
    compiler = Path(sys.argv[1]).resolve()
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        rejected(compiler, root)
        for level in range(4):
            out = root / f"O{level}"
            flags = ["--no-inline", "--no-monad-normalization"] if level in (0, 2) else []
            subprocess.run([compiler, "build", "values.ebi", "raises.ebi", "--emit-llvm",
                            *flags, "-o", out, f"-O{level}"], cwd=HERE, check=True)
            abi = json.loads((out / "values.abi.json").read_text())
            assert not abi["resource_context"] and not abi["runtime_imports"]
            assert abi["error_atoms"] == json.loads((out / "raises.abi.json").read_text())["error_atoms"]
            before = (out / "values.before.ll").read_text()
            assert "try.join" in before and "unreachable.bool" not in before
            for name in ("lhs", "rhs", "middle", "negated"):
                body = before.split(f"@ebi_6_values_{name}_1(")[1].split("\n}")[0]
                assert not re.search(r"\b(?:sdiv|udiv|srem|urem|store|poison)\b", body), body
            library = out / "values.so"
            subprocess.run([os.environ.get("EBI_CXX", "clang++-21"), "-shared", out / "values.o",
                            out / "raises.o", "-o", library], check=True)
            print(f"O{level}: {exercise(c.CDLL(str(library)), abi)} native checks")
            if level >= 2:
                machine_code(sys.argv[2], out / "values.o")


if __name__ == "__main__":
    main()
