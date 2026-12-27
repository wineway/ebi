#!/usr/bin/env python3
"""C04 and D13. Borrowed byte ranges, checked return provenance and final use."""

import argparse
import json
import re

from frontend_cases import Suite, artifacts, call_targets, executable, require, run_scalar, runtime_function

WINDOWS = """-module(windows).
-export([read/1]).
-export_ebi([view/1,choose/3]).
-spec read(slice(u8())) -> {ok,u8()} | {error,bounds}.
read(S) -> ebi_slice:at(S,0).
-spec view(buffer()) -> {ok,slice(2,u8())} | {error,bounds}.
view(B) -> ebi_slice:checked_sub(B,1,2).
-spec choose(boolean(),buffer(),buffer()) -> {ok,slice(2,u8())} | {error,bounds}.
choose(true,X,_) -> view(X);
choose(false,_,Y) -> view(Y).
"""

LOANS = """-module(loans).
-export([main/0]).
-spec identity(slice(1,u8())) -> slice(1,u8()).
identity(S) -> S.
-spec main() -> term().
main() ->
    {ok,A}=ebi_mem:alloc(4),
    {ok,B}=ebi_mem:alloc(4),
    ok=ebi_mem:write(A,0,<<3,4,5,6>>),
    ok=ebi_mem:write(B,0,<<7,8,9,10>>),
    {ok,Snapshot}=ebi_mem:read(A,0,1),
    {ok,S}=windows:view(A),
    T=identity(ebi_slice:sub(S,1,1)),
    ok=ebi_mem:write(A,0,<<"AB">>),
    ok=ebi_mem:write(B,2,<<13>>),
    ok=ebi_mem:copy(B,0,A,3,1),
    V=ebi_slice:get(T,0),
    ok=ebi_mem:write(A,2,<<14>>),
    {ok,Other}=windows:choose(false,A,B),
    W=ebi_slice:at(Other,1),
    {ok,Empty}=ebi_slice:checked_sub(B,4,0),
    ok=ebi_mem:write(B,0,<<0,0,0,0>>),
    N=ebi_slice:length(Empty),
    Bad=case ebi_slice:checked_sub(B,5,0) of
            {ok,_} -> unexpected;
            {error,bounds} -> ebi_mem:free(B), bounds
        end,
    Frozen=ebi_mem:freeze(A),
    {Snapshot,V,W,N,Bad,Frozen}.
"""

PATHS = """-module(paths).
-ebi([arena]).
-export([main/0]).
-spec repeat(unique(buffer())) -> u8() | short.
repeat(B) ->
    R=windows:view(B),
    case R of {ok,_} -> ok; {error,bounds} -> ebi_mem:free(B) end,
    case R of {ok,S} -> ebi_slice:get(S,0); {error,bounds} -> short end.
-spec may_fail(boolean(),buffer()) -> {ok,slice(2,u8())} | {error,bounds}.
may_fail(false,B) -> windows:view(B);
may_fail(true,_) -> error(unavailable).
-spec attempt(boolean(),unique(buffer())) -> u8() | short | unavailable.
attempt(Throw,B) ->
    R=try may_fail(Throw,B)
      catch error:unavailable -> ebi_mem:free(B), unavailable end,
    case R of
        {ok,S} -> ebi_slice:get(S,1);
        {error,bounds} -> short;
        unavailable -> unavailable
    end.
-spec final_read(unique(buffer())) -> u8() | short.
final_read(B) ->
    try windows:view(B) of
        {ok,S} -> ebi_slice:get(S,0);
        {error,bounds} -> short
    after ebi_mem:free(B)
    end.
-spec create(usize()) -> buffer().
create(N) ->
    {ok,B}=ebi_mem:alloc(N),
    ebi_mem:write(B,0,<<1,2,3>>),
    B.
-spec pass(slice(u8())) -> slice(u8()).
pass(S) -> S.
-spec relay(unique(buffer())) -> buffer().
relay(B) -> B.
-spec extent() -> {{ok,u8()} | {error,bounds},u8()}.
extent() ->
    {ok,S}=windows:view(B=create(4)),
    T=pass(S),
    ok=ebi_mem:write(B,3,<<4>>),
    Result=ebi_slice:at(T,1),
    C=relay(B),
    ok=ebi_mem:write(C,1,<<10>>),
    {ok,U}=windows:view(C),
    {Result,ebi_slice:get(U,0)}.
-spec immutable(array(2,u8())) -> {ok,u8()} | {error,bounds}.
immutable(A) -> windows:read(ebi_slice:sub(A,1,1)).
-spec pair() -> array(2,u8()).
pair() -> ebi_array:from_tuple({2,8}).
-spec peek(slice(2,u8())) -> u8().
peek(S) -> ebi_slice:get(S,1).
-spec tail_read(unique(buffer())) -> u8().
tail_read(B) -> {ok,S}=windows:view(B),peek(S).
-spec region() -> u8() | {error,atom()}.
region() ->
    arena 4 of A ->
        {ok,B}=ebi_mem:alloc(A,3),
        ok=ebi_mem:write(B,0,<<4,5,6>>),
        {ok,S}=windows:view(B),
        ebi_slice:get(S,1)
    end.
-spec main() -> term().
main() ->
    {repeat(create(3)),repeat(create(2)),
     attempt(false,create(3)),attempt(true,create(3)),attempt(false,create(2)),
     final_read(create(3)),final_read(create(2)),region(),extent(),immutable(pair()),
     tail_read(create(3))}.
"""

def exercise(s):
    with s.case("windows", "checked loans, disjoint writes and final moves"):
        s.input("windows.ebi", WINDOWS)
        s.input("loans.ebi", LOANS)
        files = ("loans.ebi", "windows.ebi")
        core = s.run(s.ebi, "check", *files, "--dump-core", "--dump-runtime")
        for source in ("argument 1 [1,3)", "argument 2 [1,3)", "argument 3 [1,3)"):
            require(source in core, core)
        require(re.findall(r"Borrow resource=(\d+) value=\d+ loan=\d+ windows:choose/3", core) ==
                ["1", "2"], core)
        require(re.findall(r"Move resource=(\d+) value=\d+ ebi_mem:(\w+)", core) ==
                [("2", "free"), ("1", "freeze")], core)
        targets = call_targets(core, "loans:main/0")
        require(targets.count("ebi_mem:read") == 1, targets)
        require(targets[5:12] == ["windows:view/1", "loans:identity/1", "ebi_slice:sub",
                                  "ebi_mem:write", "ebi_mem:write", "ebi_mem:copy",
                                  "ebi_slice:get"], targets)
        require(targets[-4:] == ["ebi_slice:length", "ebi_slice:checked_sub", "ebi_mem:free",
                                 "ebi_mem:freeze"], targets)

    with s.case("paths", "branch, exception, region and caller-owned view lifetimes"):
        s.input("paths.ebi", PATHS)
        s.input("windows.ebi", WINDOWS)
        dump = s.run(s.ebi, "check", "paths.ebi", "windows.ebi", "--dump-core", "--dump-runtime")
        require("call ebi_mem:read" not in dump, "borrowed views were lowered as snapshots")
        require(call_targets(dump, "paths:extent/0") == [
            "windows:view/1", "paths:create/1", "paths:pass/1", "ebi_mem:write", "ebi_slice:at",
            "paths:relay/1", "ebi_mem:write", "windows:view/1", "ebi_slice:get",
        ], dump)
        for name in ("attempt/2", "repeat/1", "final_read/1"):
            body = runtime_function(dump, "paths:" + name)
            require(body.count("call ebi_mem:free") == body.count("call ebi_slice:get") == 1, body)
        require(call_targets(dump, "paths:region/0")[-3:] ==
                ["windows:view/1", "ebi_slice:get", "ebi_mem:__close_arena"], dump)
        require(call_targets(dump, "paths:tail_read/1") == ["windows:view/1", "paths:peek/1"], dump)

    with s.case("native_view", "checked subview returns the current byte or bounds"):
        s.input("views.ebi", """-module(views).
-export([probe/1]).
-export_ebi([view/1]).
-spec view(slice(u8())) -> {ok,slice(2,u8())} | {error,bounds}.
view(B) -> ebi_slice:checked_sub(B,1,2).
-spec probe(slice(u8())) -> {ok,u8()} | {error,bounds}.
probe(A) -> case view(A) of
    {ok,S} -> ebi_slice:at(S,0);
    {error,bounds} -> {error,bounds}
end.
""")
        s.run(s.ebi, "build", "views.ebi", "-o", "out")
        abi = json.loads((s.work / "out/views.abi.json").read_text())
        run_scalar(s.work, ["out/views.o"], f'constexpr int bounds = {abi["atoms"]["bounds"]};\n' + """
            #include <cstdint>
            extern "C" int ebi_5_views_probe_1(uint8_t*, const uint8_t*, uint64_t);
            int main() {
                uint8_t data[]{1,2,3,4}, result = 99;
                for (int n = 0; n <= 2; ++n)
                    if (ebi_5_views_probe_1(&result, data, n) != bounds || result != 99) return 1;
                if (ebi_5_views_probe_1(&result, data, 3) || result != 2) return 2;
                data[1] = 10;
                if (ebi_5_views_probe_1(&result, data, 4) || result != 10) return 3;
            }
        """)


def reject(s, name, body, diagnostic="E_BORROW_CONFLICT"):
    with s.case(name, diagnostic):
        s.input("bad.ebi", "-module(bad).\n" + body + "\n")
        s.input("windows.ebi", WINDOWS)
        error = s.run(s.ebi, "build", "bad.ebi", "windows.ebi", "-o", "out", status=1)
        require("bad.ebi:" in error and diagnostic in error, error)
        if diagnostic == "E_BORROW_CONFLICT":
            require("view still in use" in error and "borrowed at" in error and
                    "buffer acquired" in error, error)
        require(not artifacts(s.work), "borrow violation emitted a target")


def negative(s):
    for name, operation in (
        ("free", "ebi_mem:free(B)"),
        ("freeze", "ebi_mem:freeze(B)"),
        ("move", "relay(B)"),
        ("write", "ebi_mem:write(B,0,<<0,1>>)"),
        ("string_overlap", 'ebi_mem:write(B,0,<<"AB">>)'),
        ("bits_overlap", "ebi_mem:write(B,0,<<1:16/little>>)"),
        ("copy", "ebi_mem:copy(A,0,B,2,1)"),
        ("mut", "overwrite(B)"),
        ("dynamic", "ebi_mem:write(B,I,<<1>>)"),
        ("nested_write", "try ebi_mem:write(B,2,<<1>>) of _ -> ok catch _:_ -> ok end"),
    ):
        reject(s, name, f"""
-spec f(unique(buffer()),buffer(),usize()) -> u8().
f(B,A,I) -> Alias=B, {{ok,S}}=windows:view(Alias), T=S, {operation}, ebi_slice:get(T,0).
-spec relay(unique(buffer())) -> buffer().
relay(B) -> B.
-spec overwrite(borrow_mut(buffer())) -> ok.
overwrite(B) -> ok=ebi_mem:write(B,1,<<1>>),ok.
""")
    reject(s, "local", """
-spec f(unique(buffer())) -> {ok,slice(u8())} | {error,bounds}.
f(B) -> windows:view(B).
""", "E_SLICE_ESCAPE")
    reject(s, "choose", """
-spec f(boolean(),buffer(),unique(buffer())) -> u8().
f(Which,A,B) ->
    {ok,S}=windows:choose(Which,A,B),
    ebi_mem:free(B),ebi_slice:get(S,0).
""")
    reject(s, "operand", """
-spec f(unique(buffer())) -> u8().
f(B) -> {ok,S}=windows:view(B), consume(S,ebi_mem:free(B)).
-spec consume(slice(2,u8()),ok) -> u8().
consume(S,_) -> ebi_slice:get(S,0).
""")
    reject(s, "exclusive", """
-spec f(unique(buffer())) -> u8().
f(B) -> {ok,S}=windows:view(B), inspect(S,B).
-spec inspect(slice(2,u8()),borrow_mut(buffer())) -> u8().
inspect(S,B) -> ebi_mem:write(B,1,<<10>>),ebi_slice:get(S,0).
""")
    reject(s, "empty", """
-spec f(unique(buffer())) -> usize().
f(B) -> {ok,S}=ebi_slice:checked_sub(B,0,0),ebi_mem:free(B),ebi_slice:length(S).
""")
    reject(s, "parent", """
-spec f(unique(buffer())) -> u8().
f(B) ->
    {ok,S}=windows:view(B), T=ebi_slice:sub(S,1,1),
    ebi_mem:write(B,1,<<0>>),ebi_slice:get(T,0),ebi_slice:get(S,0).
""")
    reject(s, "branch_drop", """
-spec f() -> u8().
f() ->
    R=case ebi_mem:alloc(3) of
        {ok,B} -> windows:view(B);
        {error,_} -> error(enomem)
    end,
    {ok,S}=R,ebi_slice:get(S,0).
""")
    reject(s, "failed_subrange", """
-spec f(unique(buffer())) -> u8().
f(B) ->
    {ok,S}=windows:view(B),
    case ebi_slice:checked_sub(S,2,1) of
        {ok,_} -> ok;
        {error,bounds} -> ebi_mem:free(B)
    end,
    ebi_slice:get(S,0).
""")
    reject(s, "unrelated_failure", """
-spec f(boolean(),unique(buffer())) -> u8().
f(Test,B) ->
    R=windows:view(B),
    Other=case Test of true -> R; false -> {error,bounds} end,
    case Other of {ok,_} -> ok; {error,bounds} -> ebi_mem:free(B) end,
    {ok,S}=R,ebi_slice:get(S,0).
""")
    reject(s, "after", """
-spec f(unique(buffer())) -> u8().
f(B) ->
    R=try windows:view(B) after ebi_mem:free(B) end,
    {ok,S}=R,ebi_slice:get(S,0).
""")
    reject(s, "exception", """
-spec f(unique(buffer())) -> u8().
f(B) ->
    {ok,S}=windows:view(B),
    try ebi_mem:write(B,1,<<0>>),error(unavailable)
    catch error:unavailable -> ebi_slice:get(S,0) end.
""")
    reject(s, "arena", """
-ebi([arena]).
-spec f() -> u8().
f() ->
    R=arena 4 of A ->
        {ok,B}=ebi_mem:alloc(A,3),
        windows:view(B)
    end,
    {ok,S}=R,ebi_slice:get(S,0).
""")
    reject(s, "ordinary_entry", """
-spec f(buffer()) -> {ok,u8()} | {error,bounds}.
f(B) -> {ok,S}=windows:view(B),windows:read(S).
""", "E_SLICE_ESCAPE")
    reject(s, "unchecked_extent", """
-spec f(buffer()) -> slice(u8()).
f(B) -> ebi_slice:sub(B,0,1).
""", "E_ARRAY_TYPE")
    reject(s, "anonymous", """
-spec create() -> buffer().
create() -> {ok,B}=ebi_mem:alloc(3),B.
-spec f() -> u8().
f() -> {ok,S}=windows:view(create()),ebi_slice:get(S,1).
""", "E_SLICE_ESCAPE")
    reject(s, "project", """
-spec f(unique(buffer())) -> u8().
f(B) ->
    {ok,S}=windows:view(B),
    Packed={value,S},
    ebi_mem:free(B),
    {value,T}=Packed,
    ebi_slice:get(T,1).
""")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi", type=executable)
    args = parser.parse_args()
    args.suite = "slice_loans"
    s = Suite(args)
    s.ebi = args.ebi
    s.env["EBI_ROCQ"] = str(s.output / "absent")
    exercise(s)
    negative(s)
    return s.save()


if __name__ == "__main__":
    raise SystemExit(main())
