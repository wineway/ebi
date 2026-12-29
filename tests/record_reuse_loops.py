"""Check value semantics and failure ordering across self-tail record updates."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import check
from variant_local import command


SRC = Path(__file__).resolve().parent / "record_reuse"
MODES = (("-O0",), ("-O1",), ("-O2",), ("-O3",), ("-O3", "--no-inline"))

LOOPS = """
-spec batch(u8(), #table{}, u64(), u64()) -> #table{}.
batch(0, T, _, _) -> T;
batch(N, T, K, V) ->
    U = put(T, K band 255, V band 255),
    batch(N-1, U, K div 256, V div 256).

%% Return the penultimate table as well as the final one. At zero
%% iterations both records are the initial input.
-spec previous(u8(), #table{}, u64(), u64()) -> {#table{}, #table{}}.
previous(N, T, K, V) -> remember(N, T, T, K, V).

-spec remember(u8(), #table{}, #table{}, u64(), u64()) -> {#table{}, #table{}}.
remember(0, T, Before, _, _) -> {Before, T};
remember(N, T, _, K, V) ->
    U = put(T, K band 255, V band 255),
    remember(N-1, U, T, K div 256, V div 256).

-spec alternate(u8(), #table{}, #table{}, u64(), u64()) -> #table{}.
alternate(0, T, _, _, _) -> T;
alternate(N, T, Other, K, V) ->
    U = put(T, K band 255, V band 255),
    alternate(N-1, Other, U, K div 256, V div 256).

%% A full table can still accept a later overwrite of an existing key.
-spec caught(u8(), #table{}, u64(), u64()) -> #table{}.
caught(0, T, _, _) -> T;
caught(N, T, K, V) ->
    U = try put(T, K band 255, V band 255)
        catch error:full -> T end,
    caught(N-1, U, K div 256, V div 256).
"""


def batch_source(root):
    """Use the same put implementation as the fixed-key and single-step fixtures."""
    source = (SRC / "live.ebi").read_text()
    helpers = source[source.index("-record(group,"):source.index("-spec empty()")]
    path = root / "batches.ebi"
    path.write_text("""-module(batches).
-export([batch/4, previous/4, alternate/5, caught/4]).
""" + helpers + LOOPS)
    return path


def reject_expired_argument(ebi, root):
    # The incoming pointer is valid on the first visit to a/2. A later
    # self-edge can replace it with a local result that cannot reach b/2.
    source = root / "transfer.ebi"
    source.write_text("""-module(transfer).
-export([a/2]).
-record(item, {n :: u32()}).
-layout(item, native).

-spec step(#item{}) -> #item{}.
step(T) -> T#item{n=T#item.n bxor 1}.

-spec a(u32(), #item{}) -> #item{}.
a(0, T) -> T;
a(1, T) -> b(0, T);
a(N, T) -> a(N-1, step(T)).

-spec b(u32(), #item{}) -> #item{}.
b(0, T) -> T;
b(N, T) -> a(N-1, T).
""")
    command(ebi, "check", source)
    out = root / "rejected"
    out.mkdir()
    old = out / "transfer.o"
    old.write_bytes(b"previous object")
    for opt in ("-O0", "-O3"):
        command(ebi, "build", source, opt, "--no-inline", "--emit-llvm", "-o", out,
                rejection="recursive tail transfer would outlive native argument storage")
        check(list(out.iterdir()) == [old] and old.read_bytes() == b"previous object", opt)


def interface(path):
    abi = json.loads(path.read_text())
    check(not abi["resource_context"] and not abi["runtime_imports"], path)
    check([abi["status"][s] for s in ("ok", "badarith", "badarg")] == [0, 1, 2], path)
    entries = [e for e in abi["entries"] if e["visibility"] == "external"]
    tables = path.name == "batches.abi.json"
    if tables:
        check(abi["error_atoms"]["full"] == -1, path)
    for entry in entries:
        count = entry["parameters"][0]
        check(count["type"] == ("ebi:u8()" if tables else "ebi:u32()"), entry)
        size, offsets = (48, list(range(0, 48, 8))) if tables else (12, [0, 4, 8])
        if entry["function"] == "meters:act/3":
            offsets = [0, 2, 4, 8]
        if entry["function"] == "batches:previous/4":
            size, offsets = 96, [0, 48]
        result = entry["payload"]
        check((result["bytes"], result["offsets"]) == (size, offsets), entry)
    return entries, abi["status"], abi["error_atoms"], abi["calling_convention"]


def run(ebi, cxx, root):
    reject_expired_argument(ebi, root)
    sources = (SRC / "turns.ebi", batch_source(root), SRC / "zero.ebi", SRC / "meters.ebi")
    host = root / "host.o"
    command(cxx, "-std=c++20", "-O2", "-c", SRC / "verify_loops.cpp", "-o", host)
    public = {}
    for mode, flags in enumerate(MODES):
        out = root / str(mode)
        objects = []
        for source in sources:
            command(ebi, "build", source, *flags, "--opt-report", "-o", out)
            abi = interface(out / f"{source.stem}.abi.json")
            check(public.setdefault(source.stem, abi) == abi, (source.stem, flags))
            objects.append(out / f"{source.stem}.o")
        executable = out / "verify"
        command(cxx, host, *objects, "-o", executable)
        result = command(executable).stdout.strip()
        check(result.startswith("PASS "), result)
        print(*flags, result)


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-record-loop-") as directory:
        run(*sys.argv[1:], Path(directory))
