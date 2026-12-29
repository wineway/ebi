"""Exact membership at native entries and zero repeated tests after refinement."""
import ctypes as c
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace

from module_contracts import invoke, source
from variant_local import check_result_transfer, function_ir, machine_code


FILE = Path(__file__).resolve().parent / "variants" / "integer_domains.ebi"
I8, U8, I16, U16 = c.c_int8, c.c_uint8, c.c_int16, c.c_uint16
I32, I64 = c.c_int32, c.c_int64


def load_native(path, *sources):
    so = path / "test.so"
    subprocess.run([os.environ.get("EBI_CXX", "clang++-21"), "-std=c++20", "-fPIC", "-shared",
                    *sources, *path.glob("*.o"), "-o", so], check=True)
    return c.CDLL(str(so))


def exercise(path, abi):
    lib = load_native(path, FILE.with_suffix(".cpp"))
    entries = {row["function"].split(":")[1].split("/")[0]: row for row in abi["entries"]
               if row["visibility"] == "external"}
    bad = abi["status"]["badarg"]
    assert not abi["runtime_imports"]
    lib.check_wide.argtypes = [c.c_int]
    lib.check_wide.restype = None
    lib.check_wide(bad)
    for name in ("wide_signed", "wide_unsigned", "nonzero", "reverse_open"):
        for layout in (entries[name]["parameters"][0], entries[name]["payload"]):
            assert layout["bits"] == 128 and layout["signed"] == (name != "wide_unsigned")
    first = entries["nonzero"]["parameters"][0]["domains"]
    assert first == ["-inf..-1", "pos_integer()"]
    assert entries["reverse_open"]["parameters"][0]["domains"] == first[::-1]
    numeric = entries["open_mixed"]["parameters"][0]["alternatives"][0]
    option = entries["open_option"]["parameters"][0]["constructors"][1]
    for layout in (numeric, option["layout"]["fields"][0]["layout"]):
        assert layout["bits"] == 128 and layout["signed"]

    def check(name, kind, args, expected, status=0):
        row = entries[name]
        fn = getattr(lib, row["symbol"])
        fn.argtypes = [c.c_void_p, *map(type, args)]
        assert [c.sizeof(x) for x in args] == [x["bytes"] for x in row["parameters"]]
        assert c.sizeof(kind) == row["payload"]["bytes"]
        data = (U8 * 16)(*([0xA5] * 16))
        wanted = bytearray(data)
        if not status:
            wanted[4:4 + c.sizeof(kind)] = bytes(kind(expected))
        rc = fn(c.byref(data, 4), *args)
        assert rc == status and bytes(data) == wanted, (name, args, rc, status, data[:], wanted)

    gap = entries["identity"]["parameters"][0]
    assert gap["passing"] == "scalar" and gap["signed"] and gap["bits"] == 8
    assert gap["domains"] == ["-128..-2", "1..4", "17", "19..127"]
    assert "tag_bits" not in gap
    assert entries["joint"]["parameters"][0]["signed"]
    unsigned = entries["unsigned"]["parameters"][0]
    assert not unsigned["signed"]
    assert unsigned["domains"] == ["0", "2..127", "128..255"]
    if not abi["variant_options"]["inline"]:
        private = next(entry for entry in abi["entries"]
                       if entry["function"].endswith(":read_nonzero/1"))
        arg = private["parameters"][0]
        assert (arg["bytes"], arg["encoding"], arg["zero_alternative"]) == (1, "zero-reserved", 0)
    for i in range(-128, 128):
        for name in ("reserved", "explicit_tag"):
            check(name, I16, [I8(i)], i if i else 128)
        legal = i <= -2 or 1 <= i <= 4 or i == 17 or 19 <= i
        check("identity", I8, [I8(i)], i, 0 if legal else bad)
        check("discard", U8, [I8(i)], 9, 0 if legal else bad)
        check("unsigned", U8, [U8(i)], i, bad if i == 1 else 0)
    for i in range(256):
        check("changed_sign", I8, [U8(i)], i, 0 if i < 128 else bad)
        check("changed_errors", U8, [U8(i)], i, 0 if i < 128 else bad)
        check("add1", U16, [U8(i)], i + 1)
        check("minus", I16, [U8(i)], i - 5)
        check("times", I32, [U8(i)], (i - 100) * 10)
        check("shifted", U8, [U8(i)], i + 1, 0 if 1 <= i <= 5 or 7 <= i <= 10 else bad)
    for x in (-32768, -3, -2, -1, 0, 1, 127, 128, 255, 256, 32767):
        check("signed", I16, [I16(x)], x, 0 if x else bad)
        check("joint", I16, [I16(x)], x, 0 if -2 <= x <= 255 else bad)
    for x in (-(1 << 31), -120, -1, 0, 1, 10, 11, 12, 44, 54, 55, 56, (1 << 31) - 1):
        check("increment", I64, [I32(x)], x + 1)
        check("neg", I64, [I32(x)], -x)
        for d in (-128, -1, 0, 1, 3, 127):
            result = int(x / d) if d else 0
            check("quotient", I64, [I32(x), I8(d)], result, 0 if d else abi["status"]["badarith"])
        for name in ("option", "scalar"):
            check(name, I32, [I32(x)], -1 if x == 11 else x)
        check("result", I32, [I32(x)], x, abi["atoms"]["missing"] if x == 11 else 0)
        check("endpoint", I32, [I32(x)], 7 if x == -(1 << 31) else x)
        check("carried", I32, [I32(x)], x or 1)
        check("many", I32, [I32(x)], {11: -1, 44: -3, 55: 22}.get(x, x))
    for flag in (0, 1):
        check("rejoin", I8, [U8(flag), I8(-2), I8(19)], -2 if flag else 19)
        check("rejoin", I8, [U8(flag), I8(-1), I8(19)], 0, bad)
        check("rejoin", I8, [U8(flag), I8(-2), I8(18)], 0, bad)


def prove_cost(path, abi, level):
    before = (path / "integer_domains.before.ll").read_text()
    code = machine_code(SimpleNamespace(objdump=sys.argv[2]), path / "integer_domains.o")
    # The entire module, including callers, has no outstanding
    # representation conversion that could fail with IntegerLimit.
    assert not re.search(r"ret i32 4\b", before)
    # Preserve a stricter postcondition when the bytes and status mean
    # the same thing. A reserved zero, a sign change or a different error
    # set still requires the ordinary call and result handling.
    positive = {"choose", "result", "scalar", "endpoint", "many", "carried",
                "unbounded", "nonnegative", "nonzero", "reverse_open"}
    negative = {"tagged", "changed_sign", "changed_errors"}
    symbols = {row["function"]: row["symbol"] for row in abi["entries"]}
    for name in sorted(positive | negative):
        symbol = symbols[f"integer_domains:{name}/1"]
        body = check_result_transfer(before, symbol, name in positive)
        if name == "choose":
            assert len(re.findall(r"icmp \w+ i\d+ ", body)) == 1, body
            cost = code[symbol]["machine"]
            if level:
                assert cost["tests"] == 1 and cost["branches"] <= 2, cost
                assert not any(cost[k] for k in ("calls", "conditional_moves", "allocations",
                                                 "loads")), cost
    seen = set()
    lines = FILE.read_text().splitlines()
    for row in abi["entries"]:
        if row["visibility"] != "internal":
            continue
        line = int(row["source"].rsplit(":", 2)[1])
        name = lines[line - 1].split("(")[0]
        if name not in {"some", "relay", "success"}:
            continue
        symbol = row["symbol"]
        text = function_ir(before, symbol)
        assert not re.search(r"icmp \w+ i\d+ |ret i32 4\b", text), text
        cost = code[symbol]["machine"]
        assert not any(cost[x] for x in ("conditional_moves", "calls", "allocations")), cost
        # Before optimization each definition checks its required result
        # pointer. No comparison of the integer can be added to this path.
        assert cost["tests"] <= int(level == 0), (level, symbol, cost)
        assert cost["branches"] <= (2 if level == 0 else 0), (level, symbol, cost)
        seen.add(name)
    assert seen == {"some", "relay", "success"}, seen


def delivery(root, level, inline):
    # The two mathematical results are members of nz() on both paths.
    # Only one fits its signed carrier. The private relay can return both
    # values in u128, so forwarding its result slot would lose the check.
    edge = 1 << 127
    module = source(root, ".", "delivery", f"""-export([low/1, high/1, transfer/1]).
-type nz() :: neg_integer() | pos_integer().
-spec low(0..1) -> nz().
low(N) -> {-edge} - N.
-spec high(0..1) -> nz().
high(N) -> {edge - 1} + N.
-spec relay(A) -> A.
relay(X) -> X.
-spec transfer(0..1) -> nz().
transfer(N) -> relay({edge - 1} + N).""")
    path = root / f"delivery-O{level}-{inline}"
    flags = [] if inline else ["--no-inline"]
    invoke(root, "build", module, f"-O{level}", "--emit-llvm", *flags, "-o", path)
    abi = json.loads((path / "delivery.abi.json").read_text())
    lib = load_native(path)
    entries = {row["function"]: row["symbol"] for row in abi["entries"]}
    if not inline:
        ir = (path / "delivery.before.ll").read_text()
        check_result_transfer(ir, entries["delivery:transfer/1"], False)
    for name in ("low", "high", "transfer"):
        fn = getattr(lib, entries[f"delivery:{name}/1"])
        fn.argtypes = [c.c_void_p, U8]
        for n, status in enumerate(("ok", "integer_limit", "badarg")):
            data = (c.c_longdouble * 3)()
            assert c.sizeof(data) == 48
            c.memset(data, 0xA5, 48)
            expected = bytearray(data)
            if n == 0:
                value = -edge if name == "low" else edge - 1
                expected[16:32] = value.to_bytes(16, "little", signed=True)
            assert fn(c.byref(data, 16), n) == abi["status"][status], (name, n)
            assert bytes(data) == expected, (name, n)


def main(root):
    for level in range(4):
        for inline in (False, True):
            delivery(root, level, inline)
            out = root / f"O{level}-{inline}"
            flags = [] if inline else ["--no-inline"]
            invoke(root, "build", FILE, *flags, f"-O{level}", "--emit-llvm", "-o", out)
            abi = json.loads((out / "integer_domains.abi.json").read_text())
            exercise(out, abi)
            if not inline:
                prove_cost(out, abi, level)
    reverse = source(root, ".", "reverse_range", """-export([bad/1]).
-spec wide(i32()) -> i32().
wide(X) -> X.
-spec bad(i32()) -> -2147483648..-1 | 1..2147483647.
bad(X) -> wide(X).""")
    invoke(root, "build", reverse, "--no-inline", "-o", root / "reverse",
           error="type mismatch in reverse_range:bad/1")
    for domain in ("-1 | u128()", "neg_integer() | u128()",
                   f"{1 << 127} | neg_integer()", f"pos_integer() | {-(1 << 127) - 1}"):
        huge = source(root, ".", "huge", f"""-export([id/1]).
-type u() :: {domain}.
-spec id(u()) -> u().
id(X) -> X.""")
        invoke(root, "build", huge, "-o", root / "bad", error="E_LLVM_RANGE")
    print("PASS integer interval unions, entry validation, private calls and native cost")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-integer-domains-") as root:
        main(Path(root))
