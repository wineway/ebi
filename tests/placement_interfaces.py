"""PH11. Exercise handoff to a rechecked library lacking initialization metadata."""
import json
import os
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check


OLD = """-module(old).
-export_ebi([close/1, close_pair/2, inspect/1]).
-spec close(unique(buffer())) -> ok.
close(B) -> ebi_mem:free(B).
-spec close_pair(unique(buffer()),unique(buffer())) -> ok.
close_pair(X,Y) -> ok=ebi_mem:free(X), ebi_mem:free(Y).
-spec inspect(buffer()) -> ok.
inspect(B) -> {ok,_} = ebi_mem:read(B,0,1), ok.
"""

OLD_PAIR = """-module(oldpair).
-export_ebi([inspect/1]).
-spec inspect({buffer(),buffer()}) -> ok.
inspect({_,_}) -> ok.
"""

APP = """-module(main).
-ebi([arena]).
-export([demo/1, peek/1, pair/1, empty/0, ordered/1, scope/1, region/1]).
-spec demo(binary()) -> ok.
demo(D) -> {ok,B}=heap:alloc(4), ok=ebi_mem:write(B,0,D), old:close(B).
-spec peek(binary()) -> ok.
peek(D) -> {ok,B}=heap:alloc(4), ok=ebi_mem:write(B,0,D), ok=old:inspect(B), ok.
-spec pair(binary()) -> ok.
pair(D) ->
    {ok,X}=heap:zalloc(1), {ok,Y}=heap:alloc(4),
    ok=ebi_mem:write(Y,0,D),
    old:close_pair(X,Y).
-spec empty() -> ok.
empty() -> {ok,B}=heap:alloc(0), old:close(B).
-spec ordered(binary()) -> ok.
ordered(D) ->
    {ok,B}=heap:alloc(4), {ok,X}=heap:zalloc(1),
    ok=ebi_mem:write(B,0,D),
    old:close_pair(B, begin ok=ebi_mem:write(X,byte_size(D) rem 2,<<9>>), X end).
-spec scope(binary()) -> ok.
scope(D) ->
    {ok,B}=heap:alloc(4), ok=ebi_mem:write(B,0,D),
    try old:inspect(B) after ebi_mem:free(B) end.
-spec region(binary()) -> ok | {error,atom()}.
region(D) ->
    arena 4 of A ->
        {ok,B}=arena:alloc(A,4), ok=ebi_mem:write(B,0,D),
        ok=old:inspect(B), ok
    end.
"""

TESTS = Path(__file__).resolve().parent


def legacy_input(package, name, source):
    # Restore the package framing newline following the final embedded source.
    data = (TESTS / "placement" / f"{name}-v2.ebii.txt").read_bytes() + b"\n"
    check(data.startswith(b"EBI-INTERFACE 2\n") and source.encode() in data, name)
    (package / f"{name}.ebii").write_bytes(data)


def check_handoffs(path):
    # Each buffer argument needs its own check, including the empty one.
    functions = re.findall(r"^define [^\n]+@ebi_4_main_(\w+_\d+)\([^\n]*\n(.*?)^}",
                           path.read_text(), re.M | re.S)
    counts = {name: body.count("call i32 @ebi_rt_v1_require_initialized(")
              for name, body in functions}
    check(counts == {"demo_1": 1, "peek_1": 1, "pair_1": 2, "empty_0": 1,
                     "ordered_1": 2, "scope_1": 1, "region_1": 1}, (path, counts))


def tuple_inputs(host, root, package):
    # Both projections belong to one argument. The legacy rule checks
    # each backing buffer, even when the tuple is passed through an alias.
    legacy_input(package, "oldpair", OLD_PAIR)
    module, modern = root / "oldpair.ebi", root / "modern-pair"
    module.write_text(OLD_PAIR)
    host.run(host.ebi, "check", module, "--emit-interface", "-o", modern)
    module.unlink()
    data = (modern / "oldpair.ebii").read_bytes()
    check(data.startswith(b"EBI-INTERFACE 3\n") and data.count(b"    buffer-input-v1 ") == 1
          and b'buffer-input-v1 "oldpair:inspect/1" argument=1\n' in data, data)
    source = root / "app" / "tuple_client.ebi"
    for call in ("oldpair:inspect({A,B})", "Pair={B,A}, oldpair:inspect(Pair)"):
        client = """-module(tuple_client).
-export([run/0]).
-spec run() -> ok.
run() ->
    {ok,A}=heap:zalloc(4), {ok,B}=heap:alloc(4),
    ok=ebi_mem:write(B,0,<<1>>),
    """ + call + ".\n"
        source.write_text(client)
        error = host.run(host.ebi, "check", source, "-I", package, error="E_UNINITIALIZED")
        check("legacy interface oldpair:inspect/1" in error and "[1, 4)" in error, error)
        host.run(host.ebi, "check", source, "-I", modern)
        source.write_text(client.replace("<<1>>", "<<1,2,3,4>>"))
        host.run(host.ebi, "check", source, "-I", package)


ebi, runtime, sanitize, *flags = sys.argv[1:]
with TemporaryDirectory(prefix="ebi-legacy-") as tmp:
    root = Path(tmp)
    app = root / "app"
    app.mkdir()
    host = Host([ebi, os.environ["EBI_CXX"], runtime, sanitize, root, *flags])
    source, module = app / "main.ebi", root / "old.ebi"
    package = root / "library"
    package.mkdir()
    legacy_input(package, "old", OLD)
    source.write_text(APP.replace("write(B,0,D)", "write(B,0,<<1>>)", 1))
    cmd = (source, "-I", package)
    message = host.run(ebi, "check", *cmd, error="E_UNINITIALIZED")
    check("[1, 4)" in message and "legacy interface old:close/1" in message, message)
    source.write_text(APP)
    host_obj = root / "host.o"
    host.compile(TESTS / "placement" / "old_interface.cpp", host_obj)
    for level in range(4):
        out = root / f"out{level}"
        host.run(ebi, "build", *cmd, f"-O{level}", "--emit-llvm", "--emit-interface", "-o", out)
        for kind in [".ll", ".before.ll"]:
            check_handoffs(out / ("main" + kind))
        abi = json.loads((out / "main.abi.json").read_text())
        binary = out / "host"
        host.link(binary, host_obj, out / "main.o", out / "old.o")
        host.run(binary, str(abi["atoms"]["ok"]))
        before = {f: f.read_bytes() for f in out.iterdir() if f.is_file()}
        source.write_text(APP.replace("write(Y,0,D)", "write(Y,0,<<1,2,3>>)"))
        host.run(ebi, "build", *cmd, "-o", out, error="E_UNINITIALIZED")
        check(before == {f: f.read_bytes() for f in out.iterdir() if f.is_file()}, "publication")
        source.write_text(APP)
    # Repackaging must preserve every old handoff check.
    outer = root / "outer.ebi"
    outer.write_text("""-module(outer).
-export([f/1]).
-spec f(binary()) -> ok.
f(B) -> main:demo(B).
""")
    host.run(ebi, "build", outer, out / "main.ebii", "--emit-llvm", "-o", root / "outer")
    check_handoffs(root / "outer" / "main.before.ll")
    # Rebuilding the same source today gives each checked buffer input its
    # own argument number, even for helpers that allocate no buffers.
    module.write_text(OLD)
    modern = root / "modern"
    host.run(ebi, "check", module, "--emit-interface", "-o", modern)
    module.unlink()
    data = (modern / "old.ebii").read_bytes()
    check(data.startswith(b"EBI-INTERFACE 3\n")
          and data.count(b"    buffer-input-v1 ") == 4
          and b'buffer-input-v1 "old:close_pair/2" argument=2' in data, data)
    source.write_text(APP.replace("write(B,0,D)", "write(B,0,<<1>>)"))
    host.run(ebi, "build", source, "-I", modern, "--emit-llvm", "-o", root / "new")
    check("require_initialized" not in (root / "new" / "main.ll").read_text(), "new contract")
    (modern / "old.ebii").write_bytes(data.replace(b"argument=2", b"argument=9", 1))
    host.run(ebi, "check", source, "-I", modern, error="E_INTERFACE")
    tuple_inputs(host, root, package)
    print("PH11 tuple contracts, argument order, cleanup and legacy handoff at O0-O3 passed")
