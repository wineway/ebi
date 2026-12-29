"""Exercise the live table with dynamic keys and expose both sides of a private call."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import check
from variant_local import command


SRC = Path(__file__).resolve().parent / "record_reuse"
MODES = (("-O0",), ("-O1",), ("-O2",), ("-O3",), ("-O3", "--no-inline"))

ENTRIES = """
-spec init(#table{}) -> #table{}.
init(T) -> #table{ac=T#table.ac, ak=T#table.ak, av=T#table.av,
                  bc=T#table.bc, bk=T#table.bk, bv=T#table.bv}.

-spec step(#table{}, u8(), u8()) -> #table{}.
step(T, K, V) ->
    X = init(T),
    Y = put(X, K, V),
    Y.

-spec borrowed(#table{}, u8(), u8()) -> #table{}.
borrowed(T, K, V) -> put(T, K, V).

-spec retain(#table{}, u8(), u8()) -> {#table{}, #table{}}.
retain(T, K, V) ->
    X = init(T),
    Keep = X,
    Y = put(X, K, V),
    {Keep, Y}.

-spec chain(#table{}, u8(), u8(), u8(), u8()) -> #table{}.
chain(T, K, V, L, W) ->
    X = init(T),
    Y = put(X, K, V),
    Z = put(Y, L, W),
    Z.

-spec snapshot(#table{}, u8(), u8(), u8(), u8()) -> {#table{}, #table{}}.
snapshot(T, K, V, L, W) ->
    X = init(T),
    Y = put(X, K, V),
    Keep = Y,
    Z = put(Y, L, W),
    {Keep, Z}.

-spec recover(#table{}, u8(), u8(), u8(), u8()) -> #table{}.
recover(T, K, V, L, W) ->
    X = init(T),
    Y = put(X, K, V),
    try put(Y, L, W)
    catch error:full -> Y
    end.

-spec ordered(#table{}, u8(), u8(), u8()) -> #table{}.
ordered(T, K, V, D) ->
    X = init(T),
    Y = put(X, K, V),
    1 div D,
    Y.
"""


def table_source(root):
    """Use exactly the implementation exercised by the fixed-key live program."""
    source = (SRC / "live.ebi").read_text()
    helpers, marker, _ = source.partition("-spec empty()")
    check(marker and "-spec put(" in helpers, source)
    path = root / "probes.ebi"
    path.write_text("""-module(probes).
-export([step/3, borrowed/3, retain/3, chain/5, snapshot/5, recover/5, ordered/4]).
""" + helpers[helpers.index("-record(group,"):] + ENTRIES)
    return path


def interface(path):
    abi = json.loads(path.read_text())
    check(not abi["resource_context"] and not abi["runtime_imports"], path)
    check([abi["status"][key] for key in ("ok", "badarith", "badarg")] == [0, 1, 2], path)
    entries = [e for e in abi["entries"] if e["visibility"] == "external"]
    if path.name == "probes.abi.json":
        check(abi["error_atoms"]["full"] == -1, path)
        check(len(entries) == 7, entries)
        for entry in entries:
            table = entry["parameters"][0]
            check((table["bytes"], table["offsets"]) == (48, list(range(0, 48, 8))), entry)
            payload = entry["payload"]
            if entry["function"] in ("probes:retain/3", "probes:snapshot/5"):
                check((payload["bytes"], payload["offsets"]) == (96, [0, 48]), entry)
            else:
                check(payload["bytes"] == 48 and payload["offsets"] == table["offsets"], entry)
    else:
        check(len(entries) == 5, entries)
        for entry in entries:
            tray = entry["payload"]
            check((tray["bytes"], tray["offsets"]) == (12, [0, 2, 4, 8]), entry)
    return entries, abi["status"], abi["error_atoms"], abi["calling_convention"]


def run(ebi, cxx, root):
    sources = (table_source(root), SRC / "weave.ebi")
    host = root / "host.o"
    command(cxx, "-std=c++20", "-O2", "-c", SRC / "verify_table.cpp", "-o", host)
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
    with TemporaryDirectory(prefix="ebi-table-") as directory:
        run(*sys.argv[1:], Path(directory))
