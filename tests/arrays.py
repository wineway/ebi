#!/usr/bin/env python3
"""C03, C08 and D13. Numeric storage, bounds, byte layouts and borrowed result sources."""

import argparse
import json
import re

from frontend_cases import Suite, artifacts, call_targets, executable, require, run_scalar, runtime_function


STORAGE = """-module(storage).
-export([main/0]).
-spec tick(u32()) -> u32().
tick(X) -> self() ! X, X.
-spec seen() -> integer() | empty.
seen() -> receive V when is_integer(V) -> V after 0 -> empty end.
-spec zeros() -> array(0,u32()).
zeros() -> ebi_array:fill(0,tick(9)).
-spec more() -> array(4,u32()).
more() -> ebi_array:fill(4,tick(7)).
-spec ordered() -> array(4,u32()).
ordered() -> ebi_array:from_tuple({tick(2),tick(4),tick(6),tick(8)}).
-spec empty() -> array(0,u8()).
empty() -> ebi_array:from_tuple({}).
-spec tail(slice(3,u32())) -> slice(2,u32()).
tail(S) -> ebi_slice:sub(S,1,2).
-spec nested(array(4,u32())) -> slice(2,u32()).
nested(A) -> B = A, tail(ebi_slice:sub(B,1,3)).
-spec choose(boolean(),slice(2,u32()),slice(2,u32())) -> slice(u32()).
choose(true, A, _) -> A;
choose(false, _, B) -> B.
-spec checked(slice(u32()),integer(),integer()) -> {ok,integer()} | {error,bounds}.
checked(S,I,L) ->
    case ebi_slice:checked_sub(S,I,L) of
        {ok,V} -> {ok,ebi_slice:length(V)};
        {error,bounds} -> {error,bounds}
    end.
-spec main() -> term().
main() ->
    E=zeros(), F=more(), T=ordered(), S=nested(T),
    Y=choose(false,nested(F),S),
    Z=ebi_slice:sub(S,2,0), Whole=ebi_slice:sub(T,0,4),
    I=ebi_array:from_tuple({ebi_array:get(F,0),1}),
    {ebi_array:length(empty()),ebi_array:at(E,0),ebi_array:get(F,3),
     ebi_slice:get(S,0),ebi_slice:at(Y,1),ebi_slice:at(S,2),ebi_slice:at(Y,-1),
     ebi_slice:length(Z),ebi_slice:at(Z,0),ebi_array:at(I,1),
     checked(Whole,1,3),checked(Whole,4,0),checked(Whole,4,1),
     checked(Whole,-1,1),checked(Whole,0,-1),checked(Whole,1,18446744073709551616),
     {seen(),seen(),seen(),seen(),seen(),seen(),seen()}}.
"""

STAGES = """-module(stages).
-export([main/0]).
-check({[selected/1,bounded/1,ordered/1], [pure]}).
-spec square(u8()) -> 0..65025.
square(X) -> X * X.
-spec above_nine(u16()) -> boolean().
above_nine(X) -> X > 9.
-spec selected(array(4,u8())) -> u32().
selected(Data) ->
    Squared = ebi_array:map(fun square/1, Data),
    Large = ebi_array:filter(fun above_nine/1, Squared),
    ebi_vector:sum(Large).
-spec bounded(array(4096,u8())) -> 0..266342400.
bounded(Data) -> ebi_vector:sum(ebi_array:filter(fun above_nine/1,ebi_array:map(fun square/1,Data))).
-spec ordered(array(4,u8())) -> term().
ordered(Data) ->
    Raised = ebi_array:map(fun(X) -> X+1 end, Data),
    Kept = ebi_array:filter(fun(X) -> X > 3 end, Raised),
    {ebi_vector:length(Kept), ebi_vector:sum(Kept), ebi_vector:at(Kept,0),
     ebi_vector:at(Kept,1), ebi_vector:at(Kept,2)}.
-spec data() -> array(4,u8()).
data() -> ebi_array:from_tuple({0,2,3,4}).
-spec numbers() -> array(3,f32()).
numbers() -> ebi_array:from_tuple({16777216.0,1.0,-16777216.0}).
-spec empty() -> array(0,u8()).
empty() -> ebi_array:from_tuple({}).
-spec fail_map(u8()) -> u8().
fail_map(X) ->
    self() ! {map,X},
    case X =:= 2 of true -> error(map_second); false -> X end.
-spec log_map(u8()) -> u8().
log_map(X) -> self() ! {mapped,X}, X.
-spec fail_filter(u8()) -> boolean().
fail_filter(X) -> self() ! {filter,X}, error(filter_first).
-spec seen() -> term().
seen() -> receive V -> V after 0 -> empty end.
-spec main() -> term().
main() ->
    D = data(),
    Empty = ebi_array:filter(fun fail_filter/1, ebi_array:map(fun fail_map/1,empty())),
    Failure = try ebi_vector:sum(ebi_array:filter(fun fail_filter/1, ebi_array:map(fun fail_map/1,D)))
              of _ -> missing catch error:map_second -> map_second; error:filter_first -> filter_first end,
    FirstTrace = {Failure,seen(),seen(),seen()},
    Second = try ebi_array:filter(fun fail_filter/1, ebi_array:map(fun log_map/1,D))
             of _ -> missing catch error:filter_first -> filter_first end,
    {selected(D),ordered(D),ebi_vector:sum(Empty),
     ebi_vector:sum(ebi_array:filter(fun(_) -> true end, numbers())),
     FirstTrace,{Second,seen(),seen(),seen(),seen(),seen(),seen()}}.
"""

BOUNDARY = """-module(boundary).
-export([pair/0,signed/1,wide/1,read/1,first/1,roundtrip/1,dot/2,check/2]).
-export_ebi([parse/2]).
-spec pair() -> array(2, u32()).
pair() -> ebi_array:from_tuple({1,2}).
-spec signed(array(2,i16())) -> {integer(),integer()}.
signed(A) -> {ebi_array:get(A,0),ebi_array:get(A,1)}.
-spec wide(array(1,u128())) -> u128().
wide(A) -> ebi_array:get(A,0).
-spec read(slice(byte())) -> {ok,byte()} | {error,bounds}.
read(S) -> ebi_slice:at(S,0).
-spec first(slice(0..1)) -> {ok,byte()} | {error,bounds}.
first(S) -> read(S).
-spec roundtrip(array(1,f64())) -> f64().
roundtrip(A) -> ebi_array:get(A,0).
-spec dot(slice(N,f32()),slice(N,f32())) -> f32().
dot(A,B) ->
    {ok,X}=ebi_slice:at(A,0),
    {ok,Y}=ebi_slice:at(B,0),
    X*Y.
-spec parse(slice(u8()),usize()) -> {ok,slice(u8())} | {error,header|limit|truncated}.
parse(S,Cap) ->
    case ebi_slice:length(S)<2 of
        true -> {error,header};
        false ->
            {ok,H}=ebi_slice:at(S,0), {ok,L}=ebi_slice:at(S,1), {ok,N}=ebi_num:checked(usize,H*256+L),
            case N>Cap of
                true -> {error,limit};
                false ->
                    case ebi_slice:checked_sub(S,2,N) of
                        {ok,Part} -> {ok,Part};
                        {error,bounds} -> {error,truncated}
                    end
            end
    end.
-spec check(slice(u8()),usize()) -> {ok,usize()} | {error,atom()}.
check(S,Cap) ->
    case parse(S,Cap) of
        {ok,V} -> {ok,ebi_slice:length(V)};
        {error,E} -> {error,E}
    end.
"""

def native_boundary(s):
    # Native entry points use concrete scalar widths. Keep the original bodies
    # for the signed pair, wide word, floating-point product and frame parser.
    source = """-module(wire).
-export([signed/1,wide/1,read/1,roundtrip/1,dot/2,check/2]).
-export_ebi([parse/2]).
"""
    for definition in BOUNDARY.split("-spec ")[1:]:
        if not definition.startswith(("pair(", "first(")):
            source += "-spec " + definition
    source = (source.replace("{integer(),integer()}", "{i16(),i16()}")
              .replace("byte()", "u8()").replace("atom()", "header|limit|truncated"))
    s.input("wire.ebi", source)
    s.run(s.ebi, "build", "wire.ebi", "-o", "out")
    report = json.loads((s.work / "out/wire.abi.json").read_text())
    codes = {**report["status"], **report["atoms"]}
    constants = "".join(f"constexpr int {name} = {codes[name]};\n" for name in
                        ("bounds", "header", "limit", "truncated", "length", "nonfinite"))
    run_scalar(s.work, ["out/wire.o"], constants + """
        #include <cmath>
        #include <cstdint>
        using u128 = unsigned __int128;
        extern "C" {
            int ebi_4_wire_signed_1(int16_t*, const int16_t*, uint64_t);
            int ebi_4_wire_wide_1(u128*, const u128*, uint64_t);
            int ebi_4_wire_read_1(uint8_t*, const uint8_t*, uint64_t);
            int ebi_4_wire_roundtrip_1(double*, const double*, uint64_t);
            int ebi_4_wire_dot_2(float*, const float*, uint64_t, const float*, uint64_t);
            int ebi_4_wire_check_2(uint64_t*, const uint8_t*, uint64_t, uint64_t);
        }
        int main() {
            int16_t pair[]{INT16_MIN,INT16_MAX}, result[2]{};
            if (ebi_4_wire_signed_1(result, pair, 2) ||
                result[0] != INT16_MIN || result[1] != INT16_MAX) return 1;
            if (ebi_4_wire_signed_1(result, pair, 1) != length) return 2;
            u128 big = ~u128(0), word = 0;
            if (ebi_4_wire_wide_1(&word, &big, 1) || word != big) return 3;
            uint8_t byte = 99;
            if (ebi_4_wire_read_1(&byte, nullptr, 0) != bounds || byte != 99) return 4;
            double d = 0.125, restored = 0;
            if (ebi_4_wire_roundtrip_1(&restored, &d, 1) || restored != d) return 5;
            d = -INFINITY;
            if (ebi_4_wire_roundtrip_1(&restored, &d, 1) != nonfinite || restored != 0.125) return 6;
            float x = 2, y[]{3,NAN}, product = 0;
            if (ebi_4_wire_dot_2(&product, &x, 1, y, 1) || product != 6) return 7;
            if (ebi_4_wire_dot_2(&product, &x, 1, y, 2) != length) return 8;
            if (ebi_4_wire_dot_2(&product, &x, 1, y+1, 1) != nonfinite) return 9;
            uint8_t data[]{0,4,1,2};
            uint64_t n = 99;
            if (ebi_4_wire_check_2(&n, data, 1, 1) != header ||
                ebi_4_wire_check_2(&n, data, 3, 3) != limit ||
                ebi_4_wire_check_2(&n, data, 3, 4) != truncated || n != 99) return 10;
            data[1] = 0;
            if (ebi_4_wire_check_2(&n, data, 2, 0) || n != 0) return 11;
            data[1] = 2;
            if (ebi_4_wire_check_2(&n, data, 4, 2) || n != 2) return 12;
        }
    """)


def exercise(s):
    with s.case("checked_view", {"read": 3, "escape": "E_SLICE_ESCAPE"}):
        s.input("windows.ebi", """-module(windows).
-export_ebi([tail/1]).
-spec tail(array(4,u8())) -> slice(2,u8()).
tail(A) -> S=ebi_slice:sub(A,1,3), ebi_slice:sub(S,1,2).
""")
        s.input("reader.ebi", """-module(reader).
-export([main/0]).
-spec data() -> array(4,u8()).
data() -> ebi_array:from_tuple({0,2,3,4}).
-spec main() -> u8().
main() -> V=windows:tail(data()), ebi_slice:get(V,0).
""")
        dump = s.run(s.ebi, "check", "reader.ebi", "windows.ebi", "--dump-core", "--dump-runtime")
        require("result inferred borrow from argument 1 [2,4)" in dump, dump)
        require(call_targets(dump, "reader:main/0") == ["windows:tail/1", "reader:data/0",
                                                        "ebi_slice:get"], dump)
        s.input("escaping.ebi", """-module(escaping).
-export_ebi([leak/0]).
-spec data() -> array(4,u8()).
data() -> ebi_array:from_tuple({0,2,3,4}).
-spec leak() -> slice(u8()).
leak() -> windows:tail(data()).
""")
        error = s.run(s.ebi, "build", "escaping.ebi", "windows.ebi", "-o", "out", status=1)
        for marker in ("E_SLICE_ESCAPE", "escaping.ebi:6:11", "escaping.ebi:4:11"):
            require(marker in error, error)
        require(not artifacts(s.work), "borrowed result escaped through a checked export")

    with s.case("native_view", "nested view reads the third byte"):
        s.input("views.ebi", """-module(views).
-export_ebi([tail/1]).
-export([read/1]).
-spec tail(slice(4,u8())) -> slice(2,u8()).
tail(A) -> S=ebi_slice:sub(A,1,3), ebi_slice:sub(S,1,2).
-spec read(slice(4,u8())) -> u8().
read(A) -> V=tail(A), ebi_slice:get(V,0).
""")
        s.run(s.ebi, "build", "views.ebi", "-o", "out")
        run_scalar(s.work, ["out/views.o"], """
            #include <cstdint>
            extern "C" int ebi_5_views_read_1(uint8_t*, const uint8_t*, uint64_t);
            int main() {
                uint8_t data[]{0,2,3,4}, result = 0;
                return ebi_5_views_read_1(&result, data, 4) || result != 3;
            }
        """)

    with s.case("storage", "borrowed offsets, bounds and initializer order"):
        s.input("storage.ebi", STORAGE)
        core = s.run(s.ebi, "check", "storage.ebi", "--dump-core", "--dump-runtime")
        for marker in ("argument 1 [2,4)", "from argument 2 [0,2) from argument 3 [0,2)",
                       "parameter 1 default borrow"):
            require(marker in core, core)
        for name, expected in (("zeros", ["0", "9"]), ("more", ["4", "7"]),
                               ("ordered", ["2", "4", "6", "8"])):
            body = runtime_function(core, f"storage:{name}/0")
            require(re.findall(r"\] int (\d+) ::", body) == expected, body)
            require(body.count("-> storage:tick/1") == (4 if name == "ordered" else 1), body)
        main = runtime_function(core, "storage:main/0")
        require(main.count("-> storage:checked/3") == 6 and "int 18446744073709551616" in main, main)
    with s.case("stages", "pure bounded sum and ordered effectful stages"):
        s.input("stages.ebi", STAGES)
        core = s.run(s.ebi, "check", "stages.ebi", "--dump-core", "--dump-runtime")
        require("verified pure" in core and
                re.search(r"ebi_vector:sum .* :: 0\.\.266342400", core), core)
        require(call_targets(core, "stages:selected/1") ==
                ["ebi_array:map", "ebi_array:filter", "ebi_vector:sum"], core)
        main = runtime_function(core, "stages:main/0")
        require(re.findall(r"\] ref (\w+) -> stages:", main) ==
                ["fail_filter", "fail_map", "fail_filter", "fail_map", "fail_filter", "log_map"], main)
        require(main.count("-> stages:seen/0") == 9, main)
    with s.case("varying", "runtime lengths retain their checked bounds after mapping"):
        s.input("varying.ebi", """-module(varying).
-export([reduce/2, length/2]).
-spec reduce(array(N,u8()),ebi:val(N,0..4096)) -> 0..266342400.
reduce(A,_) ->
    M = ebi_array:map(fun(X) -> X*X end,A),
    ebi_vector:sum(ebi_array:filter(fun(X) -> X > 9 end,M)).
-spec length(ebi:val(L,1..7),array(L,u8())) -> 0..14.
length(_,A) ->
    M = ebi_array:map(fun(X) -> X+1 end,A),
    V = ebi_array:filter(fun(X) -> X > 9 end,M),
    ebi_array:length(M) + ebi_vector:length(V).
""")
        core = s.run(s.ebi, "check", "varying.ebi", "--dump-runtime")
        reduction = runtime_function(core, "varying:reduce/2")
        for marker in ("array(N, 0..65025)", "filtered(N, 0..65025)", "sum :: 0..266342400"):
            require(marker in reduction, reduction)
        sizes = runtime_function(core, "varying:length/2")
        require(sizes.count("length :: 0..7") == 2, sizes)
    with s.case("boundary", "borrowed result and scalar entry validation"):
        s.input("boundary.ebi", BOUNDARY)
        core = s.run(s.ebi, "check", "boundary.ebi", "--dump-core")
        require("result inferred borrow from argument 1 [2,?)" in core, core)
        native_boundary(s)


def reject(s, name, diagnostic, source):
    with s.case(name, {"line": 2, "diagnostic": diagnostic}):
        s.input("bad.ebi", f"-module(bad).\n{source}\n")
        error = s.run(s.ebi, "build", "bad.ebi", "-o", "out", status=1)
        require(re.search(r"bad\.ebi:2:\d+: error: " + diagnostic, error), error)
        require(not artifacts(s.work), "rejected source left a target behind")


def negative(s):
    for name, diagnostic, source in (
        ("fill_size", "E_ARRAY_LENGTH", "-spec f() -> array(1,u8()). f() -> ebi_array:fill(2,0)."),
        ("dynamic_size", "E_ARRAY_LENGTH", "-spec f(usize()) -> array(3,u8()). f(N) -> ebi_array:fill(N,0)."),
        ("overflow", "E_ARRAY_OVERFLOW", "-spec f() -> array(9223372036854775808,u16()). "
         "f() -> ebi_array:fill(9223372036854775808,0)."),
        ("range", "type mismatch", "-spec f() -> array(2,u8()). f() -> ebi_array:from_tuple({1,256})."),
        ("shape", "E_ARRAY_SHAPE", "-spec f() -> array(1,u8()). f() -> ebi_array:from_tuple([1])."),
        ("ambiguous", "E_ARRAY_FORMAT", "-spec f() -> term(). f() -> ebi_array:from_tuple({1,2})."),
        ("mixed", "E_ARRAY_FORMAT", "-spec f(u8(),u16()) -> term(). f(X,Y) -> ebi_array:from_tuple({X,Y})."),
        ("copy", "E_ARRAY_COPY", "-spec f(buffer()) -> term(). f(B) -> ebi_array:fill(2,B)."),
        ("map_dirty", "E_PURE_CALLBACK", "-check({f/1,[pure]}). -spec f(array(1,u8())) -> array(1,u8()). "
         "f(A) -> ebi_array:map(fun dirty/1,A).\n-spec dirty(u8()) -> u8(). dirty(X) -> self() ! touched,X."),
        ("filter_dirty", "E_PURE_CALLBACK", "-check({f/1,[pure]}). -spec f(array(1,u8())) -> integer(). "
         "f(A) -> ebi_vector:sum(ebi_array:filter(fun(X) -> self() ! X,true end,A))."),
        ("map_total", "E_ARRAY_CONTEXT", "-total([f/1]). -spec f(array(1,u8())) -> array(1,u8()). "
         "f(A) -> ebi_array:map(fun(X) -> X end,A)."),
        ("map_arity", "E_ARRAY_CALLBACK", "-spec f(array(1,u8())) -> array(1,u8()). "
         "f(A) -> ebi_array:map(fun wrong/2,A).\n-spec wrong(u8(),u8()) -> u8(). wrong(X,_) -> X."),
        ("filter_numeric", "type mismatch", "-spec f(array(1,u8())) -> integer(). "
         "f(A) -> ebi_vector:sum(ebi_array:filter(fun(X) -> X end,A))."),
        ("map_domain", "E_ARRAY_CALLBACK", "-spec f(array(1,u16())) -> array(1,u8()). "
         "f(A) -> ebi_array:map(fun id/1,A).\n-spec id(u8()) -> u8(). id(X) -> X."),
        ("map_output", "type mismatch", "-spec f(array(1,u8())) -> array(1,u8()). "
         "f(A) -> ebi_array:map(fun(X) -> X+1 end,A)."),
        ("filter_fixed", "type mismatch", "-spec f(array(1,u8())) -> array(1,u8()). "
         "f(A) -> ebi_array:filter(fun(_) -> true end,A)."),
        ("vector_sum", "type mismatch", "-spec f(array(2,u8())) -> u8(). "
         "f(A) -> ebi_vector:sum(ebi_array:filter(fun(_) -> true end,A))."),
        ("narrow_sum", "type mismatch", "-spec f(array(N,u8()),ebi:val(N,0..4)) -> 0..260099. "
         "f(A,_) -> ebi_vector:sum(ebi_array:filter(fun(_) -> true end,ebi_array:map(fun(X)->X*X end,A)))."),
        ("different_index", "E_ARRAY_OVERFLOW", "-spec f(array(N,u8()),ebi:val(M,0..4)) -> term(). "
         "f(A,N) -> ebi_array:map(fun(X)->X*X end,A)."),
        ("same_spelling", "E_ARRAY_OVERFLOW", "-spec f(array(N,u8()),0..4) -> term(). "
         "f(A,N) -> ebi_array:map(fun(X)->X*X end,A)."),
        ("branch_index", "E_ARRAY_OVERFLOW",
         "-spec f(array(N,u8()),boolean(),array(M,u8()),ebi:val(N,0..4)) -> term(). "
         "f(A,true,_,_) -> ebi_array:map(fun(X)->X*X end,A); "
         "f(_,false,B,_) -> ebi_array:map(fun(X)->X*X end,B)."),
        ("negative_bound", "E_INDEX_KIND", "-spec f(array(N,u8()),ebi:val(N,-1..4)) -> term(). "
         "f(A,_) -> ebi_array:map(fun(X)->X*X end,A)."),
        ("mapped_stride", "E_ARRAY_OVERFLOW",
         "-spec f(array(N,u8()),ebi:val(N,0..9223372036854775808)) -> term(). "
         "f(A,_) -> ebi_array:map(fun(X)->X*X end,A)."),
        ("private_index", "E_ARRAY_LENGTH", "-spec f(array(M,u8()),ebi:val(N,0..4)) -> integer(). "
         "f(A,N) -> private(N,A).\n-spec private(ebi:val(T,0..4),array(T,u8())) -> integer(). "
         "private(_,A) -> ebi_vector:sum(ebi_array:filter(fun(_) -> true end,A))."),
        ("map_unknown", "E_ARRAY_CALLBACK", "-spec f(fun((u8()) -> u8()),array(2,u8())) -> array(2,u8()). "
         "f(F,A) -> ebi_array:map(F,A)."),
        ("zero", "E_ARRAY_BOUNDS", "-spec f(array(0,u8())) -> u8(). f(A) -> ebi_array:get(A,0)."),
        ("index", "E_ARRAY_BOUNDS", "-spec f(array(2,u8()),usize()) -> u8(). f(A,I) -> ebi_array:get(A,I)."),
        ("end", "E_SLICE_BOUNDS", "-spec f(array(2,u8())) -> slice(u8()). f(A) -> ebi_slice:sub(A,2,1)."),
        ("negative", "E_ARRAY_BOUNDS", "-spec f(array(2,u8())) -> slice(u8()). f(A) -> ebi_slice:sub(A,-1,0)."),
        ("stride", "type mismatch", "-spec f(slice(u8())) -> slice(u16()). f(S) -> S."),
        ("length", "E_ARRAY_LENGTH", "-spec f(slice(1,u8()),slice(2,u8())) -> ok. f(A,B) -> same(A,B).\n"
         "-spec same(slice(N,u8()),slice(N,u8())) -> ok. same(_,_) -> ok."),
        ("mutable_array", "E_SLICE_PERMISSION", "-spec f(borrow_mut(array(2,u8()))) -> integer(). "
         "f(A) -> ebi_array:length(A)."),
        ("mutable_element", "E_SLICE_PERMISSION", "-spec f(borrow_mut(slice(u16()))) -> integer(). "
         "f(S) -> ebi_slice:length(S)."),
        ("export", "E_EXPORT_RESOURCE", "-export([f/1]). -spec f(slice(u8())) -> slice(u8()). f(S) -> S."),
        ("return_local", "E_SLICE_ESCAPE", "-spec f(u8()) -> slice(u8()). "
         "f(X) -> A=ebi_array:fill(1,X), B=A, ebi_slice:sub(B,0,1)."),
        ("return_alias", "E_SLICE_ESCAPE", "-spec f(u8()) -> slice(u8()). "
         "f(X) -> A=ebi_array:fill(1,X), pass(ebi_slice:sub(A,0,1)).\n"
         "-spec pass(slice(u8())) -> slice(u8()). pass(S) -> S."),
        ("mixed_lifetime", "E_SLICE_ESCAPE", "-spec f(slice(u8()),u8()) -> slice(u8()). "
         "f(S,V) -> A=ebi_array:fill(1,V), B=wrap(A,S), choose(false,S,B).\n"
         "-spec wrap(A,slice(u8())) -> A. wrap(X,_) -> X.\n"
         "-spec choose(boolean(),slice(u8()),array(1,u8())) -> slice(u8()). "
         "choose(true,S,_) -> S; choose(false,_,A) -> ebi_slice:sub(A,0,1)."),
        ("send", "E_SLICE_ESCAPE", "-spec f(slice(u8())) -> ok. f(S) -> self() ! {msg,S}, ok."),
        ("lambda", "E_SLICE_ESCAPE", "-spec f(slice(u8())) -> fun(() -> integer()). "
         "f(S) -> fun() -> ebi_slice:length(S) end."),
        ("list", "E_SLICE_ESCAPE", "-spec f([slice(u8())]) -> term(). f(Xs) -> Xs."),
        ("throw", "E_SLICE_ESCAPE", "-spec f(slice(u8())) -> ok. f(S) -> throw({error,S})."),
        ("badmatch", "E_SLICE_ESCAPE", "-spec f(slice(u8())) -> ok. "
         "f(S) -> {error,bounds}=ebi_slice:checked_sub(S,0,0), ok."),
        ("erase", "E_SLICE_ESCAPE", "-spec f(slice(u8())) -> term(). f(S) -> {ok,S}."),
        ("generic", "E_SLICE_ESCAPE", "-spec f(slice(u8())) -> term(). f(S) -> id(S).\n"
         "-spec id(A) -> A. id(X) -> X."),
    ):
        reject(s, name, diagnostic, source)

    with s.case("untrusted", "E_UNTRUSTED_INTERFACE"):
        s.input("bad.ebi", '-module(bad).\n-include("external.hrl").\nf() -> external:fake().\n')
        s.input("external.hrl", "-spec external:fake() -> array(1,u8()).\n")
        error = s.run(s.ebi, "build", "bad.ebi", "-o", "out", status=1)
        require("external.hrl:1:" in error and "E_UNTRUSTED_INTERFACE" in error, error)
        require(not artifacts(s.work), "untrusted array signature left a target behind")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi", type=executable)
    args = parser.parse_args()
    args.suite = "arrays"
    s = Suite(args)
    s.ebi = args.ebi
    s.env["EBI_ROCQ"] = str(s.output / "absent")
    exercise(s)
    negative(s)
    return s.save()


if __name__ == "__main__":
    raise SystemExit(main())
