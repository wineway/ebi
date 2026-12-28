"""Run anonymous tuple joins through the public scalar ABI at O0 through O3."""

import ctypes as c
from itertools import product
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_integer_division import qr


SOURCE = """\
-module(agg).
-export([join/2, bound/2, nested/2, handler/2, projected/2, singleton/2, empty/2,
         checked/2, interrupted/2, partial/2, split/2, negative/2, only/2, choose/2,
         direct/2, returned/2, recovered/2]).

-spec sub({i32(),i32()}) -> integer().
sub({A,B}) -> A - B.

-spec pair(i32(),i32()) -> {i32(),i32()}.
pair(X,Y) -> case Y of 0 -> {X,Y}; _ -> {Y,X} end.

-spec direct(i32(),i32()) -> integer().
direct(X,Y) -> sub(case Y of 0 -> {X,Y}; _ -> {Y,X} end).

-spec returned(i32(),i32()) -> integer().
returned(X,Y) -> T = pair(X,Y), sub(T).

-spec recovered(i32(),i32()) -> integer().
recovered(X,Y) ->
    T = try case Y of 0 -> {X,Y}; _ -> error(swap) end
        catch error:swap -> {Y,X} end,
    sub(T).

-spec join(i32(),i32()) -> integer().
join(X,Y) ->
    T = case Y of 0 -> {X,1}; _ -> {2,X} end,
    {A,B} = T, A - B.

-spec bound(i32(),i32()) -> integer().
bound(X,Y) ->
    case Y of 0 -> T = {X,1}, ok; _ -> T = {2,X}, ok end,
    {A,B} = T, A - B.

-spec nested(i32(),i32()) -> integer().
nested(X,Y) ->
    {A,{B,C}} = if X > 0 -> {X,{Y,1}}; true -> {Y,{X,2}} end,
    A - B + C.

-spec handler(i32(),i32()) -> integer().
handler(X,Y) ->
    {A,{B,C}} = try {10 div Y,{X,1}} catch error:badarith -> {Y,{X,2}} end,
    A - B + C.

-spec projected(i32(),i32()) -> integer().
projected(X,Y) ->
    T = case Y of 0 -> {X,1}; _ -> {2,X} end,
    element(1,T) - element(2,T).

-spec singleton(i32(),i32()) -> integer().
singleton(X,Y) ->
    {A} = case X of 0 -> {Y}; _ -> {X} end, A.

-spec empty(i32(),i32()) -> integer().
empty(X,Y) ->
    T = case Y of 0 -> {}; _ -> {} end,
    {} = T, X + tuple_size(T).

-spec checked(i32(),i32()) -> integer().
checked(X,Y) ->
    T = case X of 0 -> {X, Y div X}; _ -> {Y, X} end,
    element(1,T).

-spec interrupted(i32(),i32()) -> integer().
interrupted(X,Y) ->
    T = case X of 0 -> {error(first), error(second)}; _ -> {Y, X} end,
    element(1,T).

-spec partial(i32(),i32()) -> integer().
partial(X,Y) ->
    T = case X of 0 -> {1,Y}; 1 -> {2,X} end,
    element(2,T).

-spec split(i32(),i32()) -> integer().
split(X,Y) ->
    T = if Y < 0 -> {X,Y}; true -> {Y,X} end,
    {A,B} = T, diff(A,B).
-spec diff(i32(),i32()) -> integer().
diff(X,Y) -> X - Y.

-spec negative(i32(),i32()) -> integer().
negative(X,Y) ->
    {A,B} = case Y of 0 -> {-1,X}; _ -> {4294967295,Y} end, A + B.

-spec only(i32(),i32()) -> integer().
only(X,Y) ->
    T = case X of 0 -> {X,Y}; _ -> {2,Y} end,
    tuple_size(T).

-spec choose(i32(),i32()) -> integer().
choose(X,Y) ->
    {B,V} = if X < 0 -> {X =:= Y, Y}; true -> {X =/= Y, X} end,
    if B -> V; true -> -V end.
"""

INPUTS = (-(1 << 31), -23, -2, -1, 0, 1, 2, 17, (1 << 31) - 1)


def expected(x, y):
    pair = (x, 1) if y == 0 else (2, x)
    diff = pair[0] - pair[1]
    selected = y - x if y else x - y
    return {
        "direct": selected,
        "returned": selected,
        "recovered": selected,
        "join": diff,
        "bound": diff,
        "projected": diff,
        "nested": x - y + 1 if x > 0 else y - x + 2,
        "handler": qr(10, y)[0] - x + 1 if y else 2 - x,
        "singleton": x or y,
        "empty": x,
        "checked": y if x else "badarith",
        "interrupted": y if x else "first",
        "partial": y if x == 0 else x if x == 1 else "case_clause",
        "split": x - y if y < 0 else y - x,
        "negative": x - 1 if y == 0 else 4294967295 + y,
        "only": 2,
        "choose": (y if x == y else -y) if x < 0 else (x if x != y else -x),
    }


def exercise(lib, abi):
    status = abi["status"] | abi["error_atoms"]
    calls = {}
    for entry in abi["entries"]:
        if entry["visibility"] != "external":
            continue
        assert entry["payload"]["type"] == "integer()" and entry["payload"]["bytes"] == 16
        assert [p["type"] for p in entry["parameters"]] == ["ebi:i32()"] * 2
        fn = getattr(lib, entry["symbol"])
        fn.argtypes = [c.c_void_p, c.c_int32, c.c_int32]
        fn.restype = c.c_int32
        calls[entry["function"].split(":")[1].split("/")[0]] = fn
    assert calls.keys() == expected(0, 0).keys()

    storage = (c.c_longdouble * 3)()
    guard = b"\xa5" * 16
    for x, y in product(INPUTS, repeat=2):
        for name, value in expected(x, y).items():
            c.memset(storage, 0xA5, c.sizeof(storage))
            result = calls[name](c.byref(storage, 16), x, y)
            want = status[value] if isinstance(value, str) else status["ok"]
            payload = guard if isinstance(value, str) else value.to_bytes(16, "little", signed=True)
            assert (result, bytes(storage)) == (want, guard + payload + guard), (
                name, x, y, value, result, bytes(storage).hex())
    return len(calls) * len(INPUTS)**2


def main():
    compiler = Path(sys.argv[1]).resolve()
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / "agg.ebi"
        source.write_text(SOURCE)
        for level in range(4):
            out = root / f"O{level}"
            flags = ["--no-inline", "--no-variant-layout"] if level in (0, 2) else []
            subprocess.run([compiler, "build", source, "-o", out, "--emit-llvm",
                            f"-O{level}", *flags], check=True, cwd=root)
            abi = json.loads((out / "agg.abi.json").read_text())
            assert not abi["resource_context"] and not abi["runtime_imports"]
            ir = (out / "agg.before.ll").read_text()
            for name in ("join", "bound", "projected", "nested"):
                body = ir.split(f"@ebi_3_agg_{name}_2(")[1].split("\n}")[0]
                columns = re.findall(r"%selection\.value\d* = phi ", body)
                assert len(columns) == (3 if name == "nested" else 2), body
                assert "alloca " not in body, body
            library = out / "agg.so"
            subprocess.run([os.environ.get("EBI_CXX", "clang++-21"), "-shared", out / "agg.o",
                            "-o", library], check=True)
            print(f"O{level}: {exercise(c.CDLL(str(library)), abi)} native checks")


if __name__ == "__main__":
    main()
