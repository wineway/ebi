"""Check TH1–TH3, SU1–SU2 and their erased ownership and native ABI information."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from textwrap import dedent

from frontend_cases import executable

HERE = Path(__file__).resolve().parent
EBI, = map(executable, sys.argv[1:])
RUNTIME = os.getenv("EBI_TEST_RUNTIME", "1") == "1"
CASES = HERE / "heap_updates"


def invoke(*cmd, error=None):
    p = subprocess.run(cmd, cwd=root, text=True, capture_output=True, timeout=60,
                       env=dict(os.environ, EBI_ROCQ=str(root / "absent")))
    message = p.stdout + p.stderr
    if (p.returncode != int(error is not None) or
            re.search(r"internal error|terminate called|Sanitizer|runtime error:", message)):
        raise AssertionError(f"{cmd}: exit {p.returncode}\n{message}")
    if error and not re.search(error, message):
        raise AssertionError(f"expected {error}\n{message}")
    return p.stdout.strip()


def negative():
    shutil.copy(CASES / "cell_origins.ebi", root)
    origin = """-record(sample, {a :: u8(), b :: u32()}).
    -layout(sample,native).
    -type item() :: #sample{}.
    -record(box,{value :: item(), flag :: boolean()}).
    -spec pass(item()) -> item().
    pass(P) -> P.
    -spec use(item()) -> ok.
    use(P) -> {ok,C}=ebi_heap:alloc(P), ebi_heap:free(C).
    -spec f(boolean(), item()) -> ok.
    f(B,V) ->
    """
    joins = [
        f"X=case B of true -> {left}; false -> {right} end"
        for invalid in ("cell_origins:source()", "{sample,1,2}")
        for left, right in (("V", invalid), (invalid, "V"))
    ] + [
        "Box=#box{value={sample,1,2},flag=B}, X=Box#box.value",
        "Box=#box{flag=B,value={sample,1,2}}, X=Box#box.value",
        "X={box,{sample,1,2},B}#box.value",
        "Y=case B of true -> V; false -> {sample,1,2} end, X=case B of true -> Y; false -> V end",
        "Y=case B of true -> V; false -> {sample,1,2} end, "
        "X=case Y of #sample{a=1}=Z -> Z; _ -> V end",
        "Y=case B of true -> V; false -> cell_origins:source() end, "
        "X=case {ok,Y} of {ok,#sample{a=1}=Z} -> Z; _ -> V end",
        "Y=case B of true -> V; false -> {sample,1,2} end, "
        "X=case #{item=>Y} of #{item:=#sample{a=1}=Z} -> Z; _ -> V end",
        "Y=case B of true -> V; false -> cell_origins:source() end, "
        "X=case #{item=>Y} of #{item:=#sample{a=3}} -> V; #{item:=Z} -> Z end",
        "Y=if B -> V; true -> {sample,1,2} end, X=Y",
        "X=V, X:=case B of true -> V; false -> cell_origins:source() end",
        "case B of true -> X=V; false -> X={sample,1,2} end",
        "{ok,X}=case B of true -> {ok,V}; false -> {ok,cell_origins:source()} end",
        "X=try V catch _:_ -> {sample,1,2} end",
        "Y=case B of true -> V; false -> {sample,1,2} end, X=pass(Y)",
        "P=case B of true -> {ok,V}; false -> {ok,{sample,1,2}} end, X=element(2,P)",
        "P=case B of true -> {ok,V}; false -> {no} end, X=element(2,P)",
        "M=case B of true -> #{x=>V}; false -> #{x=>cell_origins:source()} end, #{x:=X}=M",
        "M=case B of true -> #{x=>V}; false -> #{} end, #{x:=X}=M",
        "M=case B of true -> #{x=>V}; false -> #{} end, X=map_get(x,M)",
        "K=case B of true -> x; false -> y end, M=#{K=>V}, X=map_get(x,M)",
    ]
    cell = "ebi_heap:cell(u8())"
    owned = f"unique({cell})"
    counter = f"-spec f({owned}) -> ok.\nf(C) -> "
    allocator = "-spec f(u8()) -> ok.\nf(N) -> {ok,C} = ebi_heap:alloc(N), "
    record = """-record(a,{v :: u32()}). -layout(a,native).
    -record(b,{v :: u32()}). -layout(b,native).
    """
    relay = f"-spec pass({owned}) -> {cell}.\npass(C) -> C.\n"
    (root / "outside.hrl").write_text("-spec outside:number() -> u8().\n")
    aliases = ("-type box(T) :: ebi_heap:cell(T).\n-type alias(X) :: box(X).\n"
               "-type forget(A) :: ok.\n-type ignored(T) :: forget(alias(T)).\n")
    tests = [
        ("E_HEAP_STORAGE", origin + join + ", " + operation)
        for join in joins
        for operation in ("{ok,C}=ebi_heap:alloc(X), ebi_heap:free(C).",
                          "{ok,C}=ebi_heap:alloc(V), ebi_heap:store(C,X).")
    ] + [
        ("E_HEAP_STORAGE", origin + "use(cell_origins:source())."),
        ("E_HEAP_STORAGE", origin + "use({sample,1,2})."),
        ("E_HEAP_STORAGE", origin + "K=case B of true -> x; false -> y end, "
                          "take(#{K=>{sample,1,2}}).\n-spec take(#{x=>item()}) -> ok.\ntake(_) -> ok."),
        ("E_HEAP_STORAGE", origin + "use(case B of true -> V; false -> {sample,1,2} end)."),
        ("E_HEAP_STORAGE", origin + "ok.\n-spec wrong() -> item().\nwrong() -> {sample,1,2}."),
        ("E_HEAP_STORAGE", origin + "ok.\n-spec wrong(boolean()) -> {true,item()} | {false,item()}.\n"
                                   "wrong(B) -> {B,{sample,1,2}}."),
        ("E_HEAP_STORAGE", origin + "invoke(fun use/1).\n"
                                 "-spec invoke(fun(({sample,u8(),u32()}) -> ok)) -> ok.\n"
                                 "invoke(F) -> F({sample,1,2})."),
        ("E_HEAP_STORAGE", origin + "invoke(fun raw/0).\n"
                                 "-spec raw() -> {sample,u8(),u32()}.\nraw() -> {sample,1,2}.\n"
                                 "-spec invoke(fun(() -> item())) -> ok.\ninvoke(F) -> use(F())."),
        ("E_HEAP_STORAGE", aliases + "-spec f(alias(integer())) -> ok.\nf(_) -> ok."),
        ("E_HEAP_STORAGE", aliases + "-spec f(alias(T)) -> ok.\nf(_) -> ok."),
        ("E_HEAP_STORAGE", aliases + "-spec f(ignored(binary())) -> ok.\nf(_) -> ok."),
        ("E_HEAP_STORAGE", aliases + "-spec f(ignored(box(u8()))) -> ok.\nf(_) -> ok."),
        ("E_HEAP_STORAGE", '-include("outside.hrl").\nf() -> ebi_heap:alloc(outside:number()), ok.'),
        ("E_UNTRUSTED_FACT", '-include("outside.hrl").\n' + counter +
                              "X=outside:number(), ebi_heap:store(C,X)."),
        ("E_HEAP_STORAGE", "f() -> ebi_heap:alloc(41)."),
        ("E_HEAP_STORAGE", "f() -> ebi_heap:alloc(<<1>>)."),
        ("E_HEAP_STORAGE", "f() -> ebi_heap:alloc(fun() -> 1 end)."),
        ("E_HEAP_STORAGE", "-spec f(integer()) -> ok.\nf(X) -> ebi_heap:alloc(X), ok."),
        ("E_HEAP_STORAGE", "-record(a,{v :: u8()}).\nf() -> ebi_heap:alloc(#a{v=1})."),
        ("E_HEAP_API", "f() -> ebi_heap:alloc()."),
        ("E_HEAP_API", "f() -> ebi_heap:cast(0)."),
        ("unknown function", "f() -> ebi_mem:cell_alloc(1, u8)."),
        ("E_HEAP_CELL", "-spec f(buffer()) -> ok.\nf(B) -> ebi_heap:free(B)."),
        ("type mismatch", counter + "ebi_mem:freeze(C), ok."),
        ("type mismatch", counter + "ebi_mem:write(C,0,<<1>>), ok."),
        ("type mismatch", counter + "ebi_mem:read(C,0,1), ok."),
        ("type mismatch", counter + "ebi_heap:store(C, 256)."),
        ("type mismatch", counter + "ebi_heap:store(C, -1)."),
        ("type mismatch", counter + "ebi_heap:store(C, 4294967296)."),
        ("type mismatch", f"-spec f({owned}, term()) -> ok.\nf(C,X) -> ebi_heap:store(C,X)."),
        ("type mismatch", f"-spec f() -> {{ok,{cell}}} | {{error,atom()}}.\nf() -> ebi_heap:alloc(256)."),
        ("type mismatch", f"-spec f({owned}) -> ebi_heap:cell(u32()).\nf(C) -> C."),
        ("type mismatch", record + "-spec f(unique(ebi_heap:cell(#a{}))) -> ebi_heap:cell(#b{}).\nf(C) -> C."),
        ("E_HEAP_STORAGE", record + "-spec f(borrow_mut(ebi_heap:cell(#a{})), #b{}) -> ok.\n"
                           "f(C,V) -> ebi_heap:store(C,V)."),
        ("E_PERMISSION", f"-spec f({cell}) -> ok.\nf(C) -> ebi_heap:store(C,0)."),
        ("E_PERMISSION", f"-spec f({cell}) -> ok.\nf(C) -> ebi_heap:take(C), ok."),
        ("E_PERMISSION", f"-spec f(borrow_mut({cell})) -> ok.\nf(C) -> ebi_heap:free(C)."),
        ("E_BORROW_CONFLICT", f"-spec both(borrow_mut({cell}),{cell}) -> ok.\n"
                              "both(C,V) -> ebi_heap:store(C, ebi_heap:load(V)).\n" +
                              counter + "both(C,C)."),
        ("E_RESOURCE_VERSION", allocator + "C := ebi_heap:store(C,0), ok."),
        ("E_RESOURCE_VERSION", allocator + "C := C, ok."),
        ("E_RESOURCE_VERSION", relay + allocator + "{ok,D} = ebi_heap:alloc(N), C := pass(D), ok."),
        ("E_USE_AFTER_MOVE", relay + allocator + "A = C, C := pass(C), ebi_heap:load(A), ok."),
        ("E_USE_AFTER_MOVE", allocator + "A = C, ebi_heap:take(C), ebi_heap:load(A), ok."),
        ("E_USE_AFTER_MOVE", allocator + "ebi_heap:free(C), ebi_heap:free(C)."),
        ("E_USE_AFTER_MOVE", allocator + "maybe ok ?= ebi_heap:free(C), ok end, ebi_heap:free(C)."),
        ("E_USE_AFTER_MOVE", allocator + "F = fun() -> ebi_heap:load(C) end, "
                             "ebi_heap:take(C), F(), ok."),
        ("E_RESOURCE_SEND", counter + "self() ! {msg,C}, ok."),
        ("E_RESOURCE_ESCAPE", f"-spec f({owned}) -> term().\nf(C) -> {{hidden,C}}."),
        ("E_EXPORT_RESOURCE", "-export([f/1]).\n" + counter + "ebi_heap:free(C)."),
        ("E_PURE", f"-check({{f/1,[pure]}}).\n-spec f({cell}) -> u8().\nf(C) -> ebi_heap:load(C)."),
        ("E_VERSION_BINDING", "f() -> X := 1, X."),
        ("E_VERSION_POSITION", "f() -> _ := 1, ok."),
        ("E_VERSION_POSITION", "f(X) -> X := 1."),
        ("E_VERSION_POSITION", "f(X) -> {X := 1, X}."),
        ("E_VERSION_POSITION", "f(X) -> f(X := 2)."),
        ("E_VERSION_POSITION", "f(X := 1) -> X."),
        ("E_VERSION_POSITION", "f(X) when X := 1 -> X."),
        ("E_VERSION_BINDING", "f(X) -> F = fun() -> X := 1, X end, F()."),
        ("E_VERSION_POSITION", "f(X) -> case X of _ -> X := 0, X end."),
        ("E_MAYBE_POSITION", "f() -> ok ?= ok, ok."),
        # A malformed tail must not trigger every interpretation of preceding calls.
        ("expected an expression", "f(N) -> " + "maybe(N), " * 96 + "1 +."),
        ("expected an expression", "f(N) -> " + "begin maybe(N) end, " * 64 + "1 +."),
        ("E_MAYBE_POSITION", "f(N) -> maybe(N), ok ?= ok."),
        ("E_MAYBE_ELSE", "f(N) -> maybe -(N+1) else _ -> none end."),
        ("E_VERSION_POSITION", "f(N) -> maybe (N), N := N+1 end."),
        ("unbound variable", "f(N) -> maybe (N), {ok,V} ?= {ok,N}, V end, V."),
        ("E_MAYBE_POSITION", "f() -> maybe f(ok ?= ok) end."),
        ("E_MAYBE_POSITION", "f(X) when ok ?= X -> X."),
        ("unbound variable", "f() -> maybe ok ?= false, Unknown end."),
        ("unknown function", "f() -> maybe ok ?= false, missing() end."),
        ("unbound variable", "f() -> maybe ok ?= error(no), Unbound end."),
        ("unbound variable", "f() -> maybe ok ?= false, fun(X) -> X+Y end end."),
        ("E_VERSION_BINDING", "f() -> maybe ok ?= false, X := 1, X end."),
        ("E_VERSION_BINDING", "f(X) -> maybe ok ?= false, fun() -> X := 1, X end end."),
        ("E_HEAP_API", "f() -> maybe ok ?= false, ebi_heap:unknown() end."),
        ("E_USE_AFTER_MOVE", "-spec f(unique(buffer()),atom()) -> ok.\n"
                             "f(B,X)-> maybe ok ?= X, ok=ebi_mem:free(B) end, ebi_mem:free(B)."),
        ("E_PERMISSION", "-spec f(buffer()) -> buffer().\n"
                         "f(B) -> maybe ok ?= B, error(no) end."),
        ("E_MAYBE_ELSE", "f(X) -> maybe ok ?= X else _ -> false end."),
        ("unbound variable", "f() -> maybe X = 1, X end, X."),
        ("unbound variable", "f() -> maybe {ok,X} ?= {ok,1}, X end, X."),
        ("incompatible repeated pattern variable", "f() -> X = 1, X = X+1."),
        ("type mismatch", "-spec f(u8()) -> u8().\nf(X) -> X := X + 1, X."),
        ("type mismatch", "-spec f(false | {ok,integer()}) -> integer().\n"
                          "f(V) -> maybe {ok,X} ?= V, X end."),
        ("type mismatch", f"-spec f({cell}) -> ok.\nf(C) -> maybe 41 ?= ebi_heap:load(C), ok end."),
        ("invalid pattern", "f() -> maybe unknown() ?= error(no), done end."),
        ("invalid pattern", "f() -> maybe ok ?= false, 1+2 ?= 3, done end."),
        ("map patterns require", "f() -> maybe ok ?= false, #{a => X} ?= #{}, X end."),
        ("unbound variable Mod", "f() -> maybe ok ?= false, Mod:next() end."),
        ("unbound variable Y", "f() -> maybe {X,X} ?= {1,2}, Y end."),
        ("incompatible repeated pattern variable", "f() -> {X,X} = {1,2}, ok."),
        ("type mismatch", "-spec f(integer(),integer()) -> ok.\n"
                          "f(A,B) -> maybe {X,X} ?= {A,B}, ok end."),
        ("type mismatch", "-spec f(integer()) -> ok.\n"
                          "f(A) -> X=1, maybe {X,X} ?= {1,A}, ok end."),
        ("type mismatch", "-spec f(T,U) -> ok.\nf(A,B) -> maybe {X,X} ?= {A,B}, ok end."),
        ("type mismatch", "-spec f(T) -> ok.\nf(A) -> maybe 1 ?= A, ok end."),
        ("type mismatch", "-spec f(T) -> T.\nf(A) -> maybe 1 ?= A, ok end."),
        ("type mismatch", "-spec f(T) -> 1.\nf(A) -> maybe A=1 ?= 1, ok end."),
        ("type mismatch", "-spec f(T) -> 1.\nf(A) -> maybe 1 ?= A end."),
        ("type mismatch", "-spec share(T,#{data := T}) -> T.\n"
                          "share(_,#{data := X}) -> X.\n-spec f() -> 1.\n"
                          "f() -> share(1,#{data=>wrong})."),
        ("incompatible repeated pattern variable", "-spec f(T,U) -> term().\n"
                                                   "f(A,B) -> {X,X} = {A,B}, ok."),
    ]
    known = ("-spec known(#{data := T,key := integer()}) -> T.\n"
             "known(#{data := X}) -> X.\n")
    for source in (
        "f() -> known(#{data=>ok}).",
        "f() -> known(#{key=>1,other=>ok}).",
        "-spec f(atom()) -> term().\nf(K) -> known(#{key=>1,K=>ok}).",
        "-spec f(#{key := integer(),data => atom()}) -> term().\nf(M) -> known(M).",
        "-spec f(boolean()) -> term().\n"
        "f(B) -> M=case B of true -> #{data=>ok,key=>1}; false -> #{key=>2} end, known(M).",
        "f() -> known(#{data=>ok,key=>wrong}).",
        "-spec f(atom()) -> term().\nf(K) -> known(#{key=>1,data=>ok,K=>wrong}).",
        "-spec f(boolean()) -> integer().\n"
        "f(B) -> known(case B of true -> #{data=>42,key=>1}; false -> #{data=>wrong,key=>2} end).",
    ):
        tests.append(("type mismatch", known + source))
    # A previously materialized instance cannot supply the constraint for
    # a later use, including an application through two local aliases.
    generic = ("-spec round(T) -> T.\n"
               "round(X) -> {ok,C}=ebi_heap:alloc(X), ebi_heap:take(C).\n")
    for call in ("round(Y)", "F=fun round/1, G=F, G(Y)"):
        tests.append(("E_HEAP_STORAGE", generic + "-spec f(u32(),binary()) -> binary().\n"
                      "f(X,Y) -> _=round(X), " + call + "."))
    tests.extend([
        ("E_HEAP_STORAGE", "-export([round/1]).\n" + generic +
                           "-spec f(u32()) -> u32().\nf(X) -> round(X)."),
        ("E_SPECIALIZE: .*E_HEAP_STORAGE", "-specialize(use/1, [{T,u32()}]).\n"
                                          "-spec use(array(N,T)) -> ok.\n"
                                          "use(X) -> {ok,C}=ebi_heap:alloc(X), ebi_heap:free(C).\n"
                                          "-spec f(array(2,u32())) -> ok.\nf(A) -> use(A)."),
        ("E_HEAP_STORAGE", "-type box(T) :: ebi_heap:cell({T,u32()}).\n"
                           "-type hidden(U) :: box(U).\n-spec f(hidden(binary())) -> ok.\nf(_) -> ok."),
        ("E_HEAP_STORAGE", record + "-spec f(borrow_mut(ebi_heap:cell(none|{some,#a{}}))) -> ok.\n"
                           "f(C) -> ebi_heap:store(C,{some,{a,1}})."),
        ("E_PERMISSION", "-spec f(ebi_heap:cell(array(2,u32())),array(2,u32())) -> ok.\n"
                         "f(C,V) -> ebi_heap:store(C,V)."),
    ])
    for element in ("array(2,i32())", "array(3,u32())"):
        tests.append(("type mismatch", "-spec f(borrow_mut(ebi_heap:cell(array(2,u32()))),"
                      + element + ") -> ok.\nf(C,V) -> ebi_heap:store(C,V)."))
    tests.append(("type mismatch", """
        -type next(N,T) :: array(ebi:succ(N),T).
        -spec open(array(N,T),next(N,T)) -> {ok,ebi_heap:cell(next(N,T))} | {error,atom()}.
        open(_,B) -> ebi_heap:alloc(B).
        -spec f(array(2,u32()),array(4,u32())) -> ok.
        f(A,B) -> {ok,C} = open(A,B), ebi_heap:free(C).
    """))
    for op in ("load(C), ok=ebi_heap:free(C)", "take(C)"):
        tests.append(("E_SLICE_ESCAPE", "-export_ebi([f/1]).\n"
                      "-spec f(array(2,u32())) -> slice(u32()).\n"
                      "f(X) -> {ok,C}=ebi_heap:alloc({X,X}), {A,_}=ebi_heap:" + op +
                      ", ebi_slice:sub(A,0,1)."))
    for a, b in (("i32()", "u32()"), ("usize()", "u64()"), ("u32()", "f32()"),
                 ("none | {some,u16()}", "{some,u16()} | none"),
                 ("{u8(),{u8(),i64()}}", "{u8(),{u8(),u64()}}")):
        tests.append(("type mismatch", f"-spec take(ebi_heap:cell({a})) -> ok.\ntake(_) -> ok.\n"
                      f"-spec f(ebi_heap:cell({b})) -> ok.\nf(C) -> take(C)."))
    for storage in ("integer()", "byte()", "{u16(), binary()}", "binary()", "borrow(u8())",
                    "fun(() -> ok)", "buffer()", cell, "T", "u8() | f32()",
                    "array(9223372036854775808,u8())", "array(ebi:mul(4611686018427387904,2),u8())",
                    "array(ebi:sub(2,3),u8())", "{u32(),{u32(),binary()}}",
                    "none | {some,binary()}", "{some,u8()} | {some,i8(),u8()}"):
        tests.append(("E_HEAP_STORAGE", f"-spec f(ebi_heap:cell({storage})) -> ok.\nf(_) -> ok."))
    for opts in ([], ["--no-normalization-cache"]):
        for code, source in tests:
            (root / "bad.ebi").write_text("-module(bad).\n" + dedent(source) + "\n")
            try:
                invoke(EBI, "build", "bad.ebi", *opts, "-o", "rejected", error=r"bad\.ebi:\d+:\d+: error: " + code)
            except AssertionError as fail:
                raise AssertionError(f"{source}\n{fail}") from None
            assert not (root / "rejected").exists()
    print(f"{len(tests)} located rejections with and without normalization cache")


def checked_templates():
    # Publish only a generic entry. Its private helpers are reached through
    # a function reference and a direct call. No concrete body exists yet.
    source = root / "roundtrip.ebi"
    provider = """-module(roundtrip).
-export_ebi([run/1]).
-spec run(A) -> A.
run(X) -> F = fun relay/1, G = F, G(X).
-spec relay(B) -> B.
relay(X) -> {ok,C} = store(X), ebi_heap:take(C).
-spec store(C) -> {ok, ebi_heap:cell(C)} | {error, atom()}.
store(X) -> heap:new(X).
"""
    package = root / "generic"
    for bad in (provider.replace("export_ebi", "export"),
                provider + "-spec unrelated(ebi_heap:cell(T)) -> T.\nunrelated(C) -> ebi_heap:take(C).\n"):
        source.write_text(bad)
        invoke(EBI, "check", source, "--emit-interface", "-o", package, error="E_HEAP_STORAGE")
        assert not (package / "roundtrip.ebii").exists()
    source.write_text(provider)
    runtime = invoke(EBI, "check", source, "--emit-interface", "-o", package, "--dump-runtime")
    assert "function roundtrip:" not in runtime, runtime
    source.unlink()
    library = package / "roundtrip.ebii"
    saved = library.read_bytes()
    for name, param in (("run", "A"), ("relay", "B"), ("store", "C")):
        assert f'cell "roundtrip:{name}/1 constraint 1" parameter="{param}"'.encode() in saved
    client = root / "recheck.ebi"
    for flags in ([], ["--no-normalization-cache", "--no-partial-specialization"]):
        for payload in ("u8()", "{u32(), u8()}", "none | {some,u32()}", "array(2,u32())",
                        "binary()", "integer()", "atom()", "ebi_heap:cell(u8())"):
            client.write_text(f"""-module(recheck).
-spec use(u32(), {payload}) -> {payload}.
use(N, Y) -> _ = roundtrip:run(N), F = fun roundtrip:run/1, F(Y).
""")
            invalid = payload in ("binary()", "integer()", "atom()", "ebi_heap:cell(u8())")
            ir = invoke(EBI, "check", client, "-I", package, "--dump-runtime", *flags,
                        error="E_HEAP_STORAGE" if invalid else None)
            if not invalid:
                assert ir.count("function roundtrip:") == 6, ir
                assert "cell(A)" not in ir and "cell(C)" not in ir, ir
    client.write_text("""-module(recheck).
-spec use(u32()) -> u32().
use(N) -> roundtrip:run(N).
""")
    library.write_bytes(saved.replace(b'relay/1 constraint 1" parameter="B"',
                                      b'relay/1 constraint 1" parameter="A"', 1))
    invoke(EBI, "check", client, "-I", package, error="E_INTERFACE_CONTRACT")
    library.write_bytes(saved)
    invoke(EBI, "check", client, "-I", package)


def positive():
    files = ["cell_origins.ebi", "typed_counter.ebi", "typed_sample.ebi", "typed_move.ebi",
             "bindings.ebi", "cells.ebi", "conditionals.ebi",
             "move_set.ebi", "renewset.ebi", "readback.ebi", "update_paths.ebi", "maybe_forms.ebi",
             "maybe_order.ebi"]
    (root / "reader.ebi").write_text("""-module(reader).
-spec f(u8()) -> {u8(), u8()}.
f(N) -> {ok,C} = ebi_heap:alloc(N), F = fun() -> ebi_heap:load(C) end,
        X = F(), Y = ebi_heap:take(C), {X, Y}.
""")
    files.append("reader.ebi")
    for src in CASES.glob("*.ebi"):
        shutil.copy(src, root)
    for opts in ([], ["--no-normalization-cache"]):
        core = invoke(EBI, "check", *files, *opts, "--dump-core")
        def body(name):
            return core.split(f"runtime {name} ", 1)[1].split("\nruntime ", 1)[0]
        for fn in ("typed_counter:swap/2", "typed_sample:change/2"):
            scan = body(fn)
            assert re.findall(r"^  (\w+) resource=", scan, re.M) == [
                "Acquire", "Borrow", "BorrowMut", "Move", "Drop"], scan
        assert "effect now=∅" in body("bindings:versions/1")
        assert "effect now=∅" in body("conditionals:hidden/0")
        assert "effect now={resource}" in body("cell_owner:read/1")
        assert "effect now={drop,resource}" in body("cells:ignored/0")
        def actions(fn):
            return re.findall(r"^  (\w+) resource=\d+ value=\d+ (?:loan=\d+ )?(\S+) at ",
                              body(fn), re.M)
        assert actions("bindings:encode/1") == actions("bindings:encode_case/1")
        assert actions("bindings:encode/1")[-1] == ("Drop", "scope-exit")
    # The native ABI and fault tests execute these same functions at all
    # optimization levels. Also check their actual output layout here.
    modules = ("typed_counter", "typed_sample", "typed_move", "move_set", "renewset", "readback")
    cmd = [EBI, "build", *(name + ".ebi" for name in modules), "-o", "out"]
    if not RUNTIME:
        invoke(*cmd, error="E_LLVM_UNSUPPORTED: native resources")
        assert not (root / "out").exists()
        return
    invoke(*cmd)
    assert {p.name for p in (root / "out").iterdir()} == {
        name + ext for name in modules for ext in (".o", ".abi.json")}
    for name in modules:
        obj = root / "out" / (name + ".o")
        abi = json.loads((root / "out" / (name + ".abi.json")).read_bytes())
        assert obj.read_bytes().startswith(b"\x7fELF") and obj.stat().st_size == abi["object_bytes"]
        assert abi["resource_context"] and abi["module"] == name and abi["stage"] == "relocatable ELF"
        if name.startswith("typed_"):
            assert abi["abi"].endswith("+cells-v2")
            for op in ("alloc", "load", "store", "take"):
                assert "ebi_rt_v1_cell_" + op in abi["runtime_imports"]
    print("Typed cells and updates retain their checked resource ABI")


with TemporaryDirectory(prefix="ebi-heap-") as tmp:
    root = Path(tmp)
    negative()
    checked_templates()
    positive()
