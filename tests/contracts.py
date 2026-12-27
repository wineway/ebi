"""Static permission, identity, public-entry and same-batch linking regressions."""
import json
import re
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory
from textwrap import dedent

from frontend_cases import run_scalar

EBI = str(Path(sys.argv[1]).resolve())


def invoke(*args, reject=None):
    p = subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=45)
    message = p.stdout + p.stderr
    if p.returncode != int(reject is not None):
        raise AssertionError(f"{args} exited {p.returncode}\n{message}")
    if reject and (not re.search(rf"\w+\.(ebi|hrl):\d+:\d+: error: {reject}", message)
                   or re.search("internal error|terminate called|Sanitizer|runtime error:", message)):
        raise AssertionError(f"wanted {reject} for {args}\n{message}")
    return p.stdout.strip()


def write(name, body):
    (root / f"{name}.ebi").write_text(f"-module({name}).\n" + dedent(body).strip() + "\n")


def check(body, code=None):
    write("sample", body)
    return invoke(EBI, "check", "sample.ebi", "--dump-core", reject=code)


with TemporaryDirectory(prefix="ebi-entries-") as directory:
    root = Path(directory)
    dump = check("""
        -export_ebi([pass/1, pick/2, first/2, view/1, change/1]).
        -spec pass(unique(buffer())) -> buffer().
        pass(B) -> B.
        -spec pick(ebi:unique(ebi_mem:buffer()), buffer()) -> ebi_mem:buffer().
        pick(B, _) -> B.
        -spec first(unique(buffer()), unique(buffer())) -> buffer().
        first(_, B) -> B.
        -spec view(buffer()) -> {ok,binary()} | {error,atom()}.
        view(X) -> ebi_mem:read(X, 0, 0).
        -spec change(borrow_mut(buffer())) -> ok | {error,atom()}.
        change(X) -> ebi_mem:write(X, 0, <<>>).
    """)
    for expected in ("contract v2 (ebi:unique(ebi_mem:buffer())) -> ebi:unique(ebi_mem:buffer())",
                     "parameter 2 default borrow", "parameter 1 explicit borrow_mut",
                     "result inferred unique from argument 1", "result inferred unique from argument 2",
                     "Drop resource=1", "BorrowMut resource=1", "loan=1"):
        if expected not in dump:
            raise AssertionError(f"missing {expected}\n{dump}")

    check("f(B) -> ebi_mem:read(B, 0, 0).")
    for mode in ("buffer()", "borrow(buffer())", "borrow_mut(buffer())"):
        check(f"-spec take({mode}) -> buffer().\ntake(B) -> B.", "E_PERMISSION")
        check(f"-spec take({mode}) -> ok.\ntake(B) -> ebi_mem:free(B).", "E_PERMISSION")
    for code, subject in [
        ("E_PERMISSION", "f(X) -> ebi_mem:free(X)."),
        ("E_PERMISSION", "f(X) -> ebi_mem:write(X,0,<<>>)."),
        ("E_PERMISSION", "f(X) -> ebi_mem:freeze(X)."),
        ("E_RESOURCE_MATCH", "-spec f(unique(buffer())) -> ok. f(B) -> ok = {ok,B}, ok."),
        ("E_RESOURCE_MATCH", "-spec f(unique(buffer()),atom()) -> ok.\n"
                              "f(B,T) -> {ok,C} = {T,B}, ebi_mem:free(C)."),
        ("E_RESOURCE_MATCH", "-spec f(unique(buffer()),byte()) -> ok.\n"
                              "f(B,N) -> {{1,C},_} = {{N,B},N}, ebi_mem:free(C)."),
        ("E_RESOURCE_MATCH", "-spec f(unique(buffer()),boolean()) -> ok. f(_,true) -> ok."),
        ("E_RESOURCE_MATCH", "-spec f(unique(buffer()),boolean()) -> ok.\n"
                              "f(B,T) -> case {T,B} of {true,_} -> ok end."),
        ("E_RESOURCE_MATCH", "-spec f(unique(buffer()),boolean()) -> ok.\n"
                              "f(B,T) -> try {T,B} of {true,_} -> ok after ok end."),
        ("E_REGION_ESCAPE", "-ebi([arena]).\n-spec f() -> ok.\n"
                            "f() -> {ok,B} = arena 8 of A -> ebi_mem:alloc(A,4) end,"
                            " ebi_mem:read(B,0,1), ok."),
        ("E_EXPORT_RESOURCE", "-export([take/1]).\n-spec take(unique(buffer())) -> buffer().\ntake(X) -> X."),
        ("E_EXPORT_RESOURCE", "-export([leak/0]).\n-spec leak() -> {ok,buffer()} | {error,atom()}.\n"
                              "leak() -> ebi_mem:alloc(1)."),
        ("E_PERMISSION", "-spec write(buffer()) -> ok | {error,atom()}.\n"
                         "write(X) -> ebi_mem:write(X, 0, <<>>)."),
        ("E_PERMISSION", "-type r() :: buffer().\n-spec take(r()) -> ok.\ntake(X) -> ebi_mem:free(X)."),
        ("E_PERMISSION", "-spec f(buffer()) -> ok.\nf(B) -> G = fun(X) -> ebi_mem:free(X) end, G(B)."),
        ("E_USE_AFTER_MOVE", "-spec f(unique(buffer())) -> ok.\nf(B) -> Alias = B, ebi_mem:free(B), ebi_mem:free(Alias)."),
        ("E_USE_AFTER_MOVE", "-spec f(unique(buffer())) -> binary().\n"
                             "f(B) -> ebi_mem:free(B), ebi_mem:freeze(B)."),
        ("E_USE_AFTER_MOVE", "-spec f(unique(buffer())) -> buffer().\n"
                             "f(B) -> pass(B), B.\n-spec pass(unique(buffer())) -> buffer().\npass(X) -> X."),
        ("E_USE_AFTER_MOVE", "-spec f(unique(buffer()),boolean()) -> ok.\n"
                             "f(B,T) -> case T of true -> ebi_mem:free(B); false -> ok end, ebi_mem:free(B)."),
        ("E_BORROW_CONFLICT", "-spec f(borrow_mut(buffer())) -> ok | {error,atom()}.\n"
                              "f(B) -> ebi_mem:copy(B,0,B,8,4)."),
        ("E_BORROW_CONFLICT", "-spec f(unique(buffer())) -> ok.\nf(B) -> g(B, ebi_mem:free(B)).\n"
                              "-spec g(unique(buffer()),ok) -> ok.\ng(_,ok) -> ok."),
        ("E_DUPLICATE_OWNER", "-spec f(unique(buffer())) -> {buffer(),buffer()}.\nf(B) -> {B,B}."),
        ("E_RESOURCE_ESCAPE", "-spec f(unique(buffer())) -> term().\nf(B) -> B."),
        ("E_RESOURCE_ESCAPE", "-spec f(unique(buffer())) -> no_return().\nf(B) -> throw({error, B})."),
        ("E_RESOURCE_ESCAPE", "-spec f(unique(buffer())) -> map().\nf(B) -> #{data => B}."),
        ("E_RESOURCE_SEND", "-spec f(unique(buffer())) -> ok.\nf(B) -> self() ! {message, B}, ok."),
        ("E_RESOURCE_CAPTURE", "-spec f(unique(buffer())) -> term().\nf(B) -> fun() -> ebi_mem:freeze(B) end."),
        ("E_REGION_ESCAPE", "-ebi([arena]).\n-spec f() -> {ok,buffer()} | {error,atom()}.\n"
                            "f() -> arena 8 of A -> ebi_mem:alloc(A,4) end."),
        ("E_PERMISSION", "-ebi([arena]).\n-spec f() -> ok | {error,atom()}.\n"
                         "f() -> arena 8 of A -> {ok,B} = ebi_mem:alloc(A,4), ebi_mem:free(B) end."),
        ("E_CHECKED_ENTRY", "-export_ebi([secret/0]).\n-spec secret() -> ok.\nsecret() -> ok.\n"
                            "-export([f/0]).\n-spec f() -> term().\nf() -> fun secret/0."),
        ("E_CHECKED_ENTRY", "f() -> erlang:apply(sample,secret,[])."),
        ("E_CHECKED_ENTRY", "f() -> apply(sample,secret,[])."),
    ]:
        try:
            check(subject, code)
        except AssertionError as error:
            raise AssertionError(f"{subject}\n{error}") from error

    (root / "fake.hrl").write_text("-spec fake:leak() -> ebi_mem:buffer().\n")
    check('-include("fake.hrl").\nf() -> ok.', "E_UNTRUSTED_INTERFACE")
    write("after_release", """
        -export([normal/0, failed/0, outer/0]).
        -ebi([arena]).
        -spec normal() -> ok.
        normal() -> try ok after ebi_mem:alloc(1) end.
        -spec failed() -> no_return().
        failed() -> try error(deliberate) after ebi_mem:alloc(1) end.
        -spec outer() -> binary() | {error,atom()}.
        outer() ->
            arena 2 of A ->
                {ok,B} = ebi_mem:alloc(A,1),
                ok = ebi_mem:write(B,0,<<75>>),
                {ok,K} = arena 1 of _ -> {ok,B} end,
                {ok,X} = ebi_mem:read(K,0,1),
                X
            end.
    """)
    dump = invoke(EBI, "check", "after_release.ebi", "--dump-core", "--dump-runtime")
    typed, erased = dump.split("runtime-core entry=")
    assert typed.count("implicit drop (full-expression)") == 2, typed
    assert erased.count("call ebi_mem:__close_arena") == 2, erased
    assert "atom deliberate" in erased and "int 75" in erased, erased

    # A checked call and the private recursive group stay internal to the object.
    write("provider", """
        -export_ebi([hidden/1]).
        -export([public/1]).
        -spec hidden(non_neg_integer()) -> integer().
        hidden(X) -> descend(X).
        -spec descend(non_neg_integer()) -> integer().
        descend(0) -> 42;
        descend(X) when X > 0 -> descend(X-1).
        -spec public(byte()) -> integer().
        public(X) -> hidden(X).
    """)
    write("client", """
        -export([main/0]).
        -spec main() -> integer().
        main() -> provider:hidden(5) + '$ebi$1'(1).
        -spec '$ebi$1'(byte()) -> integer().
        '$ebi$1'(X) -> X.
    """)
    dump = invoke(EBI, "check", "client.ebi", "--dump-runtime")
    assert "call $ebi$1 -> client:$ebi$1/1" in dump, dump
    invoke(EBI, "build", "client.ebi", "-o", "out", reject="E_LLVM_UNSUPPORTED")
    assert not (root / "out/client.o").exists()

    # Use an ABI identifier for the native host, retaining the same calls.
    client = root / "client.ebi"
    client.write_text(client.read_text().replace("'$ebi$1'", "private_slot"))
    invoke(EBI, "build", "client.ebi", "-o", "out")
    for module, public in (("client", "client:main/0"), ("provider", "provider:public/1")):
        abi = json.loads((root / f"out/{module}.abi.json").read_text())
        assert [e["function"] for e in abi["entries"] if e["visibility"] == "external"] == [public]
        assert any(e["function"] == "provider:hidden/1" and e["visibility"] == "internal"
                   for e in abi["entries"])
    run_scalar(root, ["out/client.o", "out/provider.o"], """
        #include <cstdint>
        extern "C" int32_t ebi_6_client_main_0(__int128*);
        extern "C" int32_t ebi_8_provider_public_1(__int128*, uint8_t);
        int main() {
            __int128 out = 0;
            if (ebi_6_client_main_0(&out) || out != 43) return 1;
            for (unsigned n = 0; n < 256; ++n)
                if (ebi_8_provider_public_1(&out, n) || out != 42) return 2;
            return 0;
        }
    """)

    write("entries", """
        -export([sum/2, tuple/1, fields/1, all/1, shape/1]).
        -spec sum(byte(), byte()) -> 0..510.
        sum(X,Y) -> X+Y.
        -spec tuple({ok, {byte(), byte()}}) -> ok.
        tuple(_) -> ok.
        -spec fields(#{id := integer(), name := binary(), age => byte()}) -> ok.
        fields(_) -> ok.
        -spec all([byte()]) -> ok.
        all(_) -> ok.
        -spec shape({atom(), [byte()]} | empty) -> ok.
        shape(_) -> ok.
    """)
    entries = invoke(EBI, "check", "entries.ebi", "--dump-runtime")
    for signature in ("sum/2 (0..255, 0..255) -> 0..510", "tuple/1 ({ok, {0..255, 0..255}})",
                      "fields/1 (#{{id, integer()}, {name, binary()}, {age, 0..255}})",
                      "all/1 ([0..255])", "shape/1 ({atom(), [0..255]} | empty)"):
        assert "function entries:" + signature in entries, entries
    invoke(EBI, "build", "entries.ebi", "-o", "out", reject="E_LLVM_UNSUPPORTED")
    assert not (root / "out/entries.o").exists()

    (root / "foreign.hrl").write_text("-spec foreign:answer() -> {byte(),[byte()]}.\n")
    write("results", """
        -include("foreign.hrl").
        -export([get_answer/0, relay/1]).
        -spec get_answer() -> {byte(),[byte()]}.
        get_answer() -> foreign:answer().
        -spec relay(fun(() -> byte())) -> byte().
        relay(F) -> F().
    """)
    results = invoke(EBI, "check", "results.ebi", "--dump-core", "--dump-runtime")
    assert "external=value" in results and "hint={0..255, [0..255]}" in results, results
    assert results.count("call foreign:answer -> foreign:answer/0 :: term()") == 1, results
    invoke(EBI, "build", "results.ebi", "-o", "out", reject="E_LLVM_UNSUPPORTED")
    assert not (root / "out/results.o").exists()

print("A06/A07 checked entries and resource contracts passed")
