"""Compare direct operations, explicit rebuilding, a fresh record and a field version."""

from itertools import product
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check


HEADER = """-module(move).
-export([run/1, dynamic/2, small/1, before/1, inside/1, renew/1, buffer/0]).
-record(r, {t :: ebi_heap:cell(u32()), other :: u32()}).
-record(rev, {other :: u32(), t :: ebi_heap:cell(u32())}).
-record(byte, {t :: ebi_heap:cell(u8()), other :: u32()}).
-record(buf, {t :: buffer(), other :: u32()}).

-spec update(unique(ebi_heap:cell(u32()))) -> ebi_heap:cell(u32()).
update(C) ->
    X = ebi_heap:load(C), ok = ebi_heap:store(C, X div 2 + 1), C.

-spec update_byte(unique(ebi_heap:cell(u8()))) -> ebi_heap:cell(u8()).
update_byte(C) ->
    X = ebi_heap:load(C), ok = ebi_heap:store(C, X div 2 + 1), C.

-spec later(unique(ebi_heap:cell(u32())), integer()) -> ebi_heap:cell(u32()).
later(C, _) -> update(C).

-spec divide(unique(ebi_heap:cell(u32()))) -> ebi_heap:cell(u32()).
divide(C) -> 1 div ebi_heap:load(C), C.

-spec replace(unique(ebi_heap:cell(u32()))) -> ebi_heap:cell(u32()).
replace(C) ->
    N = ebi_heap:load(C), {ok, D} = heap:new(N), ok = ebi_heap:free(C), D.

-spec put_byte(unique(buffer())) -> buffer().
put_byte(B) -> ok = ebi_mem:write(B, 0, <<42>>), B.
"""


def function(form, name, record, call):
    # Keep the module, ABI, payload operations, checks and failure sites fixed.
    dynamic = name == "dynamic"
    buffer = record == "buf"
    other = "D" if dynamic else "7"
    result = "u8()" if buffer or record == "byte" else "u32()"
    types = "" if buffer else "u32(), u32()" if dynamic else result
    args = "" if buffer else "N, D" if dynamic else "N"
    new = "ebi_mem:alloc(1)" if buffer else "heap:new(N)"
    fields = f"other = {other}, t = C" if record == "rev" else f"t = C, other = {other}"
    body = [f"{{ok, C}} = {new}"]
    if form == "direct":
        # Give all four modules the same atom IDs, including 'bounds'.
        body += [f"_Tag = {record}", f"Other = {other}"]
        old, current, keep = "C", "T1", "Other"
    else:
        body.append(f"R = #{record}{{{fields}}}")
        old = f"R#{record}.t"
        root = "R" if form == "version" else "S"
        current, keep = f"{root}#{record}.t", f"{root}#{record}.other"
    if not buffer:
        body.append(f"Before = ebi_heap:load({old})")
    if form == "explicit":
        body += [f"#{record}{{t = T0, other = Other}} = R", "T1 = " + call.format("T0"),
                 f"S = #{record}{{t = T1, other = Other}}"]
    elif form in ("fresh", "version"):
        binding = "S =" if form == "fresh" else "R :="
        body.append(f"{binding} R#{record}{{t = {call.format(old)}}}")
    else:
        body.append("T1 = " + call.format(old))
    if not buffer:
        body.append("N = Before")
    body.append(f"7 = {keep}")
    if buffer:
        body += [f"{{ok, View}} = ebi_slice:checked_sub({current}, 0, 1)", "ebi_slice:get(View, 0)"]
    else:
        body.append(f"ebi_heap:take({current})")
    return (f"\n-spec {name}({types}) -> {result}.\n{name}({args}) ->\n    " +
            ",\n    ".join(body) + ".\n")


def program(form, reverse):
    normal, swapped = ("r", "rev") if not reverse else ("rev", "r")
    return HEADER + "".join(function(form, *args) for args in (
        ("run", normal, "update({})"),
        ("dynamic", swapped, "update({})"),
        ("small", "byte", "update_byte({})"),
        ("before", "r", "later({}, 1 div N)"),
        ("inside", "r", "divide({})"),
        ("renew", "r", "replace({})"),
        ("buffer", "buf", "put_byte({})"),
    ))


def instructions(path):
    # Source value IDs in cell metadata change with the number of bindings.
    ir = path.read_text()
    ids = set(re.findall(r"!ebi\.cell !(\d+)", ir))
    return [line for line in ir.splitlines()
            if not (line.startswith("!") and line[1:].split(" ", 1)[0] in ids)]


def check_holders(rows, form, reverse):
    # Returning a physical handle creates a fresh destruction obligation in
    # the caller. Aliasing a field before that point keeps its original one.
    symbol = "ebi_4_move_run_1"
    run = [r for r in rows if r["symbol"] == symbol]
    arg, = [r for r in run if r["kind"] == "argument"]
    take, = [r for r in run if r["kind"] == "consume"]
    result, = [r for r in rows if r["symbol"] == arg["target"] and r["kind"] == "result"]
    check(len({r["holder"] for r in (arg, take, result)}) == 3, run)
    check(arg["producer"] != take["producer"] and take["target"].endswith("_cell_take"), run)
    check(all(len(r["transfer"]) == 4 and not any(r["transfer"].values()) for r in rows), rows)
    if form != "direct":
        field = "." + str(2 + reverse)
        bindings = [r for r in run if r["kind"] == "binding" and r["path"] == field]
        check(bindings[0]["holder"] == arg["holder"] and bindings[0]["target"] == "R", bindings)
        check(bindings[-1]["holder"] == take["holder"], bindings)


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[5:])
    obj = root / "probe.o"
    host.compile(Path(__file__).with_suffix(".cpp"), obj)
    src = root / "move.ebi"
    for level, reverse, no_inline in product(range(4), (False, True), (False, True)):
        flags = [f"-O{level}", "--emit-llvm"] + (["--no-inline"] if no_inline else [])
        for form in ("direct", "explicit", "fresh", "version"):
            src.write_text(program(form, reverse))
            dest = root / form
            host.run(host.ebi, "build", src, *flags, "-o", dest)
            abi = json.loads((dest / "move.abi.json").read_text())
            check_holders(abi["handoffs"], form, reverse)
            status = abi["status"]
            exe = root / "host"
            host.link(exe, obj, dest / "move.o")
            host.run(exe, str(status["match"]), str(status["badarith"]))
            for file in ("move.before.ll", "move.ll", "move.o"):
                read = Path.read_bytes if file == "move.o" else instructions
                check(read(dest / file) == read(root / "direct" / file), (flags, reverse, form, file))


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-record-native-") as tmp:
        run(Path(tmp))
