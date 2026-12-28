"""C15. Distinguish false guards, skipped operands and propagated exceptions."""

import ctypes as c
from itertools import product
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


SOURCE = """-module(guards).
-export([positive/1, safe_positive/1, alternatives/2, skip/2, either/2,
         strict/2, strict_or/2, strict_xor/2, nested/2, pattern/2, selected/1,
         caught/1, guarded_catch/2, guarded_of/2, outer/2, cleanup/3,
         never/1, always/1, first/1, add/2, multiply/2, subtract/2]).

-spec positive(i32()) -> boolean().
positive(X) when 10 div X > 0 -> true;
positive(_) -> false.

-spec safe_positive(i32()) -> boolean().
safe_positive(X) when X /= 0 andalso 10 div X > 0 -> true;
safe_positive(_) -> false.

-spec alternatives(i32(), i32()) -> u8().
alternatives(X,Y) when X /= 0, 10 div X > 0; 10 rem Y /= 0 -> 1;
alternatives(_,_) -> 2.

-spec skip(boolean(), i32()) -> boolean().
skip(B,X) when B andalso 10 div X > 0 -> true;
skip(_,_) -> false.
-spec either(boolean(), i32()) -> boolean().
either(B,X) when B orelse 10 div X > 0 -> true;
either(_,_) -> false.
-spec strict(boolean(), i32()) -> boolean().
strict(B,X) when B and (10 div X > 0) -> true;
strict(_,_) -> false.
-spec strict_or(boolean(), i32()) -> boolean().
strict_or(B,X) when B or (10 div X > 0) -> true;
strict_or(_,_) -> false.
-spec strict_xor(boolean(), i32()) -> boolean().
strict_xor(B,X) when B xor (10 div X > 0) -> true;
strict_xor(_,_) -> false.
-spec nested(boolean(), i32()) -> boolean().
nested(B,X) when not ((B andalso 10 div X > 0) orelse X < 0) -> true;
nested(_,_) -> false.

-spec pattern(boolean(), i32()) -> u8().
pattern(B,X) -> case B of
    true when 10 div X > 0 -> 1;
    _ -> 2
end.
-spec selected(i32()) -> u8().
selected(X) -> A = if 10 div X > 0 -> 1; true -> 2 end, A.
-spec caught(i32()) -> u8().
caught(X) ->
    try if 10 div X > 0 -> 1; true -> 2 end
    catch error:badarith -> if X == 0 -> 3; true -> 4 end end.

-spec origin(i32()) -> u8().
origin(0) -> erlang:error(original);
origin(_) -> 11.
-spec guarded_catch(i32(), i32()) -> u8().
guarded_catch(A,X) ->
    try origin(A)
    catch
        error:original when 10 div X > 0 -> 12;
        error:original when X < 0 -> 13;
        error:badarith -> 14
    end.
-spec guarded_of(i32(), i32()) -> u8().
guarded_of(X,Y) ->
    try X div Y of
        K when 10 div K > 0 -> 1;
        _ -> 2
    catch error:badarith -> 3 end.
-spec outer(i32(), i32()) -> u8().
outer(X,K) ->
    try
        try erlang:error(original)
        catch
            error:original when 10 div X > 0 -> 1;
            error:original -> 2;
            error:badarith -> 3
        after 1 = K end
    catch error:badarith -> 4 end.

-spec cleanup(i32(), i32(), i32()) -> u8().
cleanup(X,Y,Z) ->
    try
        try if 10 div X > 0 -> 1; true -> 2 end
        after if 10 div Y > 0 -> ok; true -> erlang:error(inner) end end
    after if 10 div Z > 0 -> ok; true -> erlang:error(outer) end end.

-spec never(boolean()) -> boolean().
never(B) -> B andalso erlang:error(operand).
-spec always(boolean()) -> boolean().
always(B) -> B orelse erlang:error(operand).
-spec first(boolean()) -> boolean().
first(B) -> erlang:error(first) andalso B.

-spec add(f32(),f32()) -> boolean().
add(X,Y) when X + Y > 0.0 -> true; add(_,_) -> false.
-spec multiply(f64(),f64()) -> boolean().
multiply(X,Y) when X * Y > 0.0 -> true; multiply(_,_) -> false.
-spec subtract(float(),float()) -> boolean().
subtract(X,Y) when X - Y > 0.0 -> true; subtract(_,_) -> false.
"""


def exercise(lib, abi):
    codes = abi["status"] | abi["error_atoms"]
    entries = {row["function"].split(":")[1].split("/")[0]: row for row in abi["entries"]}
    count = 0

    def check(name, args, want):
        nonlocal count
        entry = entries[name]
        fn = getattr(lib, entry["symbol"])
        kinds = {"true | false": c.c_uint8, "ebi:i32()": c.c_int32,
                 "float()": c.c_double, "ebi:f32()": c.c_float, "ebi:f64()": c.c_double}
        fn.argtypes = [c.POINTER(c.c_uint8), *(kinds[t["type"]] for t in entry["parameters"])]
        assert entry["payload"]["bytes"] == 1
        slot = c.c_uint8(97)
        actual = fn(c.byref(slot), *args), slot.value
        expected = (codes[want], 97) if isinstance(want, str) else (codes["ok"], int(want))
        assert actual == expected, (name, args, actual, expected)
        count += 1

    error = "badarith"
    values = [-(2**31), -11, -3, -1, 0, 1, 2, 3, 10, 11, 2**31 - 1]
    for x in values:
        positive = 1 <= x <= 10
        check("positive", (x,), positive if x else error)
        check("safe_positive", (x,), positive)
        check("selected", (x,), (1 if positive else 2) if x else error)
        check("caught", (x,), (1 if positive else 2) if x else 3)
        for b in (False, True):
            check("skip", (b, x), error if b and not x else b and positive)
            check("either", (b, x), error if not b and not x else b or positive)
            check("strict", (b, x), (b and positive) if x else error)
            check("strict_or", (b, x), (b or positive) if x else error)
            check("strict_xor", (b, x), (b != positive) if x else error)
            check("nested", (b, x), error if b and not x else not ((b and positive) or x < 0))
            check("pattern", (b, x), error if b and not x else (1 if b and positive else 2))
        for y in values:
            # The second sequence runs only after a normal false result.
            alt = (1 if 10 % y else 2) if y else error
            check("alternatives", (x, y), 1 if positive else alt)
            if y == 0:
                expected = 3
            else:
                magnitude = abs(x) // abs(y)
                same_sign = (x < 0) == (y < 0)
                expected = error if not magnitude else (1 if same_sign and magnitude <= 10 else 2)
            check("guarded_of", (x, y), expected)
        check("guarded_catch", (1, x), 11)
        handled = 12 if positive else 13 if x < 0 else "original"
        check("guarded_catch", (0, x), handled if x else error)
        check("outer", (x, 1), 4 if not x else 1 if positive else 2)
        check("outer", (x, 0), "match")

    for x, y, z in product((-1, 0, 1), repeat=3):
        outcome = error if not x else 1 if x > 0 else 2
        if y <= 0:
            outcome = "inner" if y else error
        if z <= 0:
            outcome = "outer" if z else error
        check("cleanup", (x, y, z), outcome)
    for b in (False, True):
        check("never", (b,), "operand" if b else False)
        check("always", (b,), True if b else "operand")
        check("first", (b,), "first")
    for name, args in (("add", (2.0**127, 2.0**127)),
                       ("multiply", (1e308, 2.0)), ("subtract", (1e308, -1e308))):
        check(name, args, error)
        check(name, (2, 1), True)
        check(name, (-2, 1), False)
    return count


def main():
    compiler = Path(sys.argv[1]).resolve()
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "guards.ebi").write_text(SOURCE)
        for level in range(4):
            out = root / f"O{level}"
            subprocess.run([compiler, "build", "guards.ebi", "-o", out, f"-O{level}"],
                           cwd=root, check=True)
            abi = json.loads((out / "guards.abi.json").read_text())
            library = out / "guards.so"
            subprocess.run([os.environ.get("EBI_CXX", "clang++-21"), "-shared",
                            out / "guards.o", "-o", library], cwd=root, check=True)
            print(f"O{level}: {exercise(c.CDLL(str(library)), abi)} guard and exception checks")


if __name__ == "__main__":
    main()
