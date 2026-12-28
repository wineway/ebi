"""C15. Test ordered dispatch, match exceptions and result delivery in native code."""

import ctypes as c
from itertools import product
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


SOURCE = """-module(ordered).
-export([pick/1, by_case/1, by_if/1, by_of/1, by_match/1, caught/2, replaced/2,
         joined/2, choose/2, signed/1, wide/1, same/2, nested/2, interval/1, logic/2,
         partial/2, forwarded/1, atom_reason/1, skipped/2, projected/2, local/1,
         captured/2, capture_fun/2, capture_hole/2]).

-spec pick(boolean()) -> u8().
pick(true) -> 11.
-spec by_case(boolean()) -> u8().
by_case(B) -> case B of true -> 12 end.
-spec by_if(boolean()) -> u8().
by_if(B) -> if B -> 13 end.
-spec by_of(boolean()) -> u8().
by_of(B) -> try B of true -> 14 catch error:{try_clause,_} -> 98 end.
-spec by_match(boolean()) -> u8().
by_match(B) -> true = B, 15.
-spec forwarded(boolean()) -> u8().
forwarded(B) -> pick(B).

-spec local(boolean()) -> u8().
local(B) ->
    try
        F = fun(X) when X -> 7 end,
        F(B)
    catch error:function_clause -> 8 end.
-spec caught(u8(),boolean()) -> u8().
caught(K,B) ->
    try
        case K of
            0 -> pick(B);
            1 -> by_case(B);
            2 -> by_if(B);
            3 -> by_of(B);
            4 -> by_match(B);
            _ -> erlang:error(case_clause)
        end
    catch
        error:case_clause -> 26;
        error:function_clause -> 21;
        error:{case_clause,_} when K == 0 -> 99;
        error:{case_clause,_} -> 22;
        error:if_clause -> 23;
        error:{try_clause,_} -> 24;
        error:{badmatch,_} -> 25
    end.
-spec replaced(boolean(),i32()) -> u8().
replaced(B,X) ->
    try
        try pick(B) after _ = 1 div X end
    catch
        error:badarith -> 27;
        error:function_clause -> 28
    end.

-spec joined(boolean(),boolean()) -> u8().
joined(A,B) ->
    X = case A of true -> 5 end,
    Y = if B -> 6 end,
    X + Y.

%% Non-adjacent identical keys share the first test, but keep distinct
%% later tests. The fifth result must stay behind the guarded rows.
-spec choose(i32(),i32()) -> u8().
choose(-2,1) -> 1;
choose(0,X) when 12 div X > 0 -> 2;
choose(1,X) when X < 0 -> 3;
choose(-2,X) when X > 0 -> 4;
choose(0,-1) -> 5;
choose(1,_) -> 6;
choose(_,42) -> 7;
choose(0,_) -> 8;
choose(_,_) -> 9.

-spec signed(i8()) -> u8().
signed(-128) -> 1;
signed(-1) -> 2;
signed(0) -> 3;
signed(127) -> 4;
signed(_) -> 5.
-spec wide(u64()) -> u8().
wide(0) -> 1;
wide(9223372036854775808) -> 2;
wide(18446744073709551615) -> 3;
wide(_) -> 4.
-spec same(boolean(),boolean()) -> u8().
same(X,X) -> 1;
same(true,false) -> 2;
same(false,true) -> 3.
-spec captured(boolean(),boolean()) -> u8().
captured(A,B) -> case B of A -> 1; _ when A xor B -> 2 end.
-spec capture_fun(boolean(),boolean()) -> u8().
capture_fun(A,B) ->
    F = fun(true) when A -> 1; (true) when not A -> 2; (false) -> 3 end,
    F(B).
-spec capture_hole(boolean(),boolean()) -> u8().
capture_hole(A,B) -> case B of _ when A -> 1; true -> 2 end.
-spec nested(i32(),i32()) -> u8().
nested(A,B) ->
    case {A,{B,A}} of
        {0,{0,_}} -> 1;
        {X,{X,_}} -> 2;
        {_,{0,_}} -> 3;
        _ -> 4
    end.
-spec projected(i32(),i32()) -> u8().
projected(A,B) ->
    C = case {A,{B,A}} of
        {1,{1,_}} -> 1;
        {2,{N,_}} when 1 div N > 0 -> 2;
        {1,{X,_}} when X < 0 -> 3;
        {_,{0,_}} -> 4;
        _ -> 5
    end,
    C.
-spec interval(i32()) -> u8().
interval(X) when X < 0 orelse X > 2 -> 1;
interval(X) when X >= 0, X =< 2 -> 2.
-spec logic(boolean(),boolean()) -> u8().
logic(A,B) when A xor B -> 3;
logic(false,false) -> 4;
logic(true,true) -> 5.
-spec partial(i32(),i32()) -> u8().
partial(0,X) when 1 div X > 0 -> 4;
partial(1,0) -> 5.
-spec atom_reason(u8()) -> u8().
atom_reason(K) ->
    try
        case K of
            0 -> erlang:error(try_clause);
            1 -> erlang:error(badmatch);
            2 -> erlang:error(if_clause);
            _ -> erlang:error(function_clause)
        end
    catch
        error:{try_clause,_} -> 97;
        error:{badmatch,_} -> 98;
        error:try_clause -> 31;
        error:badmatch -> 32;
        error:if_clause -> 33;
        error:function_clause -> 34
    end.
-spec skipped(i32(),i32()) -> u8().
skipped(K,X) ->
    case K of
        0 when 1 div X > 0 -> 1;
        1 -> 2;
        0 -> 3;
        _ -> 4
    end.
"""


def check_dispatch(out, abi):
    ir = (out / "ordered.before.ll").read_text()
    for name in ("choose", "signed", "wide", "partial", "skipped", "projected"):
        symbol, = [e["symbol"] for e in abi["entries"]
                   if e["function"].startswith(f"ordered:{name}/")]
        body, = re.findall(rf"^define [^\n]+@{re.escape(symbol)}\(.*?^}}", ir, re.S | re.M)
        assert body.count("switch i") == 1, (symbol, body)
        assert "clause.key" in body
        if name == "wide":
            assert "switch i64 " in body
    status = abi["status"]
    expected = {"function_clause": 14, "case_clause": -(2**31), "if_clause": 15,
                "try_clause": -(2**31) + 1, "match": 3}
    assert expected.items() <= status.items(), status
    codes = list(status.values()) + list(abi["error_atoms"].values())
    assert len(set(codes)) == len(codes) and all(-(2**31) <= k < 16 for k in codes)
    assert set(abi["error_atoms"]) == {"badmatch", "case_clause", "try_clause"}


def exercise(lib, abi):
    types = {"true | false": c.c_uint8, "ebi:i8()": c.c_int8, "ebi:u8()": c.c_uint8,
             "ebi:i32()": c.c_int32, "ebi:u64()": c.c_uint64}
    entries = {}
    for row in abi["entries"]:
        fn = getattr(lib, row["symbol"])
        fn.argtypes = [c.POINTER(c.c_uint8), *(types[p["type"]] for p in row["parameters"])]
        fn.restype = c.c_int32
        assert row["payload"]["bytes"] == 1
        entries[row["function"].split(":")[1].split("/")[0]] = fn
    count = 0

    def check(name, args, expected):
        nonlocal count
        result = c.c_uint8(211)
        status = entries[name](c.byref(result), *args)
        want = (abi["status"][expected], 211) if isinstance(expected, str) else (0, expected)
        assert (status, result.value) == want, (name, args, status, result.value, want)
        count += 1

    for flag in (False, True):
        for i, (name, miss) in enumerate((("pick", "function_clause"), ("by_case", "case_clause"),
                                          ("by_if", "if_clause"), ("by_of", "try_clause"),
                                          ("by_match", "match"))):
            check(name, (flag,), i + 11 if flag else miss)
            check("caught", (i, flag), i + 11 if flag else i + 21)
        check("forwarded", (flag,), 11 if flag else "function_clause")
        check("local", (flag,), 7 if flag else 8)
        check("caught", (5, flag), 26)
        check("replaced", (flag, 0), 27)
        check("replaced", (flag, 1), 11 if flag else 28)
    for a, b in product((False, True), repeat=2):
        check("joined", (a, b), "case_clause" if not a else 11 if b else "if_clause")
        check("same", (a, b), 1 if a == b else 2 if a else 3)
        check("logic", (a, b), 3 if a != b else 5 if a else 4)
        check("captured", (a, b), 1 if a == b else 2)
        check("capture_fun", (a, b), 3 if not b else 1 if a else 2)
        check("capture_hole", (a, b), 1 if a else 2 if b else "case_clause")
    for i in range(4):
        check("atom_reason", (i,), 31 + i)
    for x in range(-128, 128):
        check("signed", (x,), {-128: 1, -1: 2, 0: 3, 127: 4}.get(x, 5))
    for x in (0, 1, 2**63 - 1, 2**63, 2**63 + 1, 2**64 - 2, 2**64 - 1):
        check("wide", (x,), {0: 1, 2**63: 2, 2**64 - 1: 3}.get(x, 4))
    values = (-(2**31), -3, -2, -1, 0, 1, 2, 3, 12, 13, 42, 2**31 - 1)
    for k in values:
        check("interval", (k,), 2 if 0 <= k <= 2 else 1)
        for x in values:
            if k == -2 and x == 1:
                want = 1
            elif k == 0 and x == 0:
                want = "badarith"
            elif k == 0 and 0 < x <= 12:
                want = 2
            elif k == 1 and x < 0:
                want = 3
            elif k == -2 and x > 0:
                want = 4
            elif k == 0 and x == -1:
                want = 5
            elif k == 1:
                want = 6
            elif x == 42:
                want = 7
            else:
                want = 8 if k == 0 else 9
            check("choose", (k, x), want)
            check("nested", (k, x), 1 if k == x == 0 else 2 if k == x else 3 if x == 0 else 4)
            miss = "badarith" if k == x == 0 else "function_clause"
            check("partial", (k, x), 4 if k == 0 and x == 1 else 5 if (k, x) == (1, 0) else miss)
            if k == 2 and x == 0:
                projected = "badarith"
            elif k in (1, 2) and x == 1:
                projected = k
            elif k == 1 and x < 0:
                projected = 3
            else:
                projected = 4 if x == 0 else 5
            check("projected", (k, x), projected)
            zero = "badarith" if x == 0 else 1 if x == 1 else 3
            check("skipped", (k, x), zero if k == 0 else 2 if k == 1 else 4)
    return count


def main():
    compiler = Path(sys.argv[1]).resolve()
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "ordered.ebi").write_text(SOURCE)
        for level in range(4):
            out = root / f"O{level}"
            run = subprocess.run([compiler, "build", "ordered.ebi", "-o", out,
                                  "--emit-llvm", f"-O{level}"], cwd=root, text=True,
                                 capture_output=True)
            assert run.returncode == 0, run.stderr
            assert run.stderr.count("W_NON_EXHAUSTIVE") == 9, run.stderr
            abi = json.loads((out / "ordered.abi.json").read_text())
            check_dispatch(out, abi)
            library = out / "ordered.so"
            subprocess.run([os.environ.get("EBI_CXX", "clang++-21"), "-shared",
                            out / "ordered.o", "-o", library], cwd=root, check=True)
            print(f"O{level}: {exercise(c.CDLL(str(library)), abi)} ordered pattern checks")


if __name__ == "__main__":
    main()
