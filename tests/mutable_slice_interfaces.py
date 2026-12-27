"""C03 and PH10. Recheck mutable byte-slice permissions, effects and source ranges."""

import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import call_targets, require, runtime_function

LIBRARY = "library/byte_views.ebii"
CLIENT = "editor.ebi"
PUBLISH = ("--emit-interface", "-o", "release", "--dump-core", "--dump-runtime")

PROVIDER = """-module(byte_views).
-export_ebi([write/3, last/2, peek/1, head/1, pair/2]).

-spec write(borrow_mut(slice(u8())), u32(), u8()) -> ok | {error,bounds}.
write(S, I, V) -> store(S, I, V).

-spec store(borrow_mut(slice(u8())), u32(), u8()) -> ok | {error,bounds}.
store(S, I, V) -> ebi_slice:put(S, I, V).

-spec last(borrow_mut(slice(2,u8())), u8()) -> ok | {error,bounds}.
last(S, V) -> ebi_slice:put(S, 1, V).

-spec peek(slice(u8())) -> {ok,u8()} | {error,bounds}.
peek(S) -> ebi_slice:at(S, 0).

-spec head(slice(2,u8())) -> slice(1,u8()).
head(S) -> ebi_slice:sub(S, 0, 1).

-spec pair(borrow_mut(slice(2,u8())), borrow_mut(slice(2,u8()))) -> ok | {error,bounds}.
pair(L, R) -> ok = last(L, 1), last(R, 2).
"""
EDITOR = """-module(editor).
-ebi([arena]).
-export_ebi([relay/3, dynamic/4, sparse/1, pooled/1]).

-spec relay(borrow_mut(slice(u8())), u32(), u8()) -> ok | {error,bounds}.
relay(S, I, V) -> byte_views:write(S, I, V).

-spec dynamic(u32(), u32(), u32(), u8()) -> ok | {error,bounds}.
dynamic(Offset, Count, Index, V) ->
    {ok,B} = heap:zalloc(8),
    R = case ebi_slice:checked_sub_mut(B, Offset, Count) of
        {ok,S} -> relay(S, Index, V);
        {error,bounds} -> {error,bounds}
    end,
    ebi_mem:free(B),
    R.

-spec sparse(u8()) -> ok | {error,bounds}.
sparse(V) ->
    {ok,B} = heap:alloc(4),
    ok = ebi_mem:write(B, 1, <<7,8>>),
    {ok,S} = ebi_slice:checked_sub_mut(B, 1, 2),
    Head = byte_views:head(S),
    {ok,First} = byte_views:peek(Head),
    ok = relay(S, 0, First),
    R = byte_views:last(S, V),
    ebi_mem:free(B),
    R.

-spec pooled(u8()) -> ok | {error,atom()}.
pooled(V) ->
    arena 4 of A ->
        {ok,B} = arena:zalloc(A, 4),
        {ok,S} = ebi_slice:checked_sub_mut(B, 2, 2),
        {ok,T} = ebi_slice:checked_sub_mut(B, 0, 2),
        ok = byte_views:pair(T, S),
        byte_views:last(S, V)
    end.
"""
CONSUMER = """-module(consumer).
-export_ebi([forward/3]).
-spec forward(borrow_mut(slice(u8())), u32(), u8()) -> ok | {error,bounds}.
forward(S, I, V) -> editor:relay(S, I, V).
"""


def snapshot(folder):
    # Check the directory too. Replacing a file with identical bytes must fail.
    entries = {}
    for path in (folder, *folder.rglob("*")):
        info = path.stat()
        data = path.read_bytes() if path.is_file() else None
        entries[path.relative_to(folder)] = (info.st_ino, info.st_mtime_ns, data)
    return entries


def sections(data):
    version, length, name, size, body = data.split(b"\n", 4)
    end = int(size)
    require(body[end:].startswith(b"\nDEFINITIONS\n"), size)
    return b"\n".join((version, length, name)), body[:end].decode(), body[end:]


def replace_summary(data, old, new):
    # Keep all sources and framing intact, including the byte count of ∅.
    prefix, text, sources = sections(data)
    require(text.count(old) == 1, old)
    changed = text.replace(old, new).encode()
    return prefix + f"\n{len(changed)}\n".encode() + changed + sources


def function(summary, name, first, permission, effect):
    marker = f'checked "{name}" contract v2 ('
    require(summary.count(marker) == 1, name)
    section = summary.split(marker, 1)[1].split('\nchecked "', 1)[0].split("\nmodule ", 1)[0]
    rows = section.splitlines()
    require(section.startswith(first) and
            f"  parameter 1 permission={permission} local=0 once=0" in rows and
            f'  inferred "{name}" now={effect} child=∅' in rows, section)


def write_contract(summary, function_name, *, writable=True, active=True):
    first = "ebi:slice(ebi:u8())"
    if writable:
        first = f"ebi:borrow_mut({first})"
    function(summary, function_name, first + ", ebi:u32(), ebi:u8())",
             "borrow_mut" if writable else "borrow", "{resource}" if active else "∅")


def replayed(core, *, prefix=LIBRARY):
    for function_name, expected in {
        "byte_views:store/3": ["ebi_slice:put"],
        "byte_views:write/3": ["byte_views:store/3"],
        "byte_views:last/2": ["ebi_slice:put"],
        "byte_views:peek/1": ["ebi_slice:at"],
        "byte_views:head/1": ["ebi_slice:sub"],
        "byte_views:pair/2": ["byte_views:last/2", "byte_views:last/2"],
        "editor:relay/3": ["byte_views:write/3"],
        "editor:dynamic/4": ["ebi_mem:alloc", "ebi_slice:checked_sub_mut", "editor:relay/3",
                             "ebi_mem:free"],
        "editor:sparse/1": ["ebi_mem:alloc_uninit", "ebi_mem:write", "ebi_slice:checked_sub_mut",
                            "byte_views:head/1", "byte_views:peek/1", "editor:relay/3",
                            "byte_views:last/2", "ebi_mem:free"],
        "editor:pooled/1": ["ebi_mem:__arena", "ebi_mem:alloc", "ebi_slice:checked_sub_mut",
                            "ebi_slice:checked_sub_mut", "byte_views:pair/2", "byte_views:last/2",
                            "ebi_mem:__close_arena"],
    }.items():
        actual = call_targets(core, function_name)
        require(actual == expected, (function_name, actual))
    store = runtime_function(core, "byte_views:store/3")
    require(f"{prefix}/byte_views.ebi:" in store, store)
    return store


def main(root, ebi):
    env = {**os.environ, "EBI_ROCQ": str(root / "no-prover"), "EBI_ROCQCHK": str(root / "no-checker")}

    def check(folder, *args, error=None):
        result = subprocess.run([ebi, "check", *args], cwd=folder, text=True, capture_output=True,
                                timeout=60, env=env)
        diagnostic = result.stderr
        require(result.returncode == int(bool(error)) and (not error or error in diagnostic)
                and not re.search("Sanitizer|runtime error:|internal error|terminate called", diagnostic),
                (args, error, result.returncode, result.stdout[-500:], diagnostic[-1100:]))
        return diagnostic if error else result.stdout

    with TemporaryDirectory(dir=root) as directory:
        src = Path(directory)
        file = src / "byte_views.ebi"

        def produce(name, text):
            file.write_text(text)
            check(src, file.name, "--emit-interface", "-o", name)
            data = (src / name / "byte_views.ebii").read_bytes()
            require(data.startswith(b"EBI-INTERFACE 2\n") and text.encode() in sections(data)[2], name)
            return data

        original = produce("initial", PROVIDER)
        _, signature, _ = sections(original)
        write_contract(signature, "byte_views:write/3")
        function(signature, "byte_views:last/2", "ebi:borrow_mut(ebi:slice(2, ebi:u8())), ebi:u8())",
                 "borrow_mut", "{resource}")
        function(signature, "byte_views:peek/1", "ebi:slice(ebi:u8()))", "borrow", "∅")
        require("byte_views:store/3" not in signature, signature)
        qualified = PROVIDER.replace("borrow_mut(slice(u8()))", "ebi:borrow_mut(ebi:slice(ebi:u8()))")
        file.write_text("%% Relocated source\n" + qualified)
        check(src, file.name, "--require-interface", "initial/byte_views.ebii")

        # Isolate effect drift from permission drift with a no-op implementation.
        noop = PROVIDER.replace("ebi_slice:put(S, I, V)", "ok")
        weak = noop.replace("borrow_mut(slice(u8()))", "slice(u8())")
        quiet = produce("quiet", noop)
        readonly = produce("readonly", weak)
        write_contract(sections(quiet)[1], "byte_views:write/3", active=False)
        write_contract(sections(readonly)[1], "byte_views:write/3", writable=False, active=False)
        for changed, required, detail in (
            (noop, "initial", "now={resource}"),
            (weak, "quiet", "ebi:borrow_mut"),
            (PROVIDER.replace("slice(2,u8())", "slice(3,u8())"), "initial", "ebi:slice(2,"),
        ):
            file.write_text(changed)
            error = check(src, file.name, "--require-interface", f"{required}/byte_views.ebii",
                          error="E_INTERFACE_CONTRACT")
            require("expected " in error and "actual " in error and detail in error, error)

        revised = produce("revised", PROVIDER.replace("ebi_slice:put(S, I, V)", "ebi_slice:put(S, 0, V)"))
        require(sections(revised)[1] == signature, "changing the index changed the public contract")

    # The producer has been removed. The client must recover its private body
    # and public permissions from the package before publishing its own batch.
    library = root / LIBRARY
    library.parent.mkdir()
    library.write_bytes(original)
    (root / CLIENT).write_text(EDITOR)
    (root / "required.ebii").write_bytes(original)
    core = check(root, CLIENT, "-I", "library", "--require-interface", "required.ebii", *PUBLISH)
    require(core.startswith(f"interface byte_views rechecked {LIBRARY} modules=1\n"), core[:250])
    require("arg[1] var I ::" in replayed(core), "lost the index argument")
    release = root / "release"
    packet = (release / "editor.ebii").read_bytes()
    _, forwarded, sources = sections(packet)
    require(packet.startswith(b"EBI-INTERFACE 3\n") and PROVIDER.encode() in sources
            and EDITOR.encode() in sources and 'initialization-v1 "editor:sparse/1"' in forwarded,
            forwarded)
    for name in ("byte_views:write/3", "editor:relay/3"):
        write_contract(forwarded, name)
    saved = snapshot(release)
    print("PASS C03 private write, fixed and dynamic exclusive borrows, heap and arena imports")

    def reject(incoming, reason, *extra, source=EDITOR):
        library.write_bytes(incoming)
        (root / CLIENT).write_text(source)
        error = check(root, CLIENT, LIBRARY, *extra, *PUBLISH, error=reason)
        require(snapshot(release) == saved, f"release changed after {reason}")
        return error

    # Reframe each modified summary. A malformed length would fail before
    # the checker had a chance to compare the actual permission or effect.
    permission = "parameter 1 permission=borrow_mut"
    write = signature.split('checked "byte_views:write/3"', 1)[1]
    altered = replace_summary(original, write, write.replace(permission, "parameter 1 permission=borrow", 1))
    error = reject(altered, "E_INTERFACE_CONTRACT")
    require(permission in error, error)
    effect = 'inferred "byte_views:write/3" now={resource}'
    stripped = replace_summary(original, effect, effect.replace("{resource}", "∅"))
    require(effect in reject(stripped, "E_INTERFACE_CONTRACT"), effect)
    stale = original.split(b"\nDEFINITIONS\n", 1)[0] + sections(quiet)[2]
    require(effect in reject(stale, "E_INTERFACE_CONTRACT"), effect)
    for changed in (quiet, readonly):
        reason = reject(changed, "E_INTERFACE_CONTRACT", "--require-interface", "required.ebii")
        require("required.ebii" in reason, reason)

    error = reject(original, "E_PURE", source=EDITOR + "-check({relay/3, [pure]}).\n")
    require(f"{LIBRARY}/byte_views.ebi:" in error and "ebi_slice:put" in error, error)
    downgraded = EDITOR.replace("borrow_mut(slice(u8()))", "slice(u8())")
    reject(quiet, "E_SLICE_PERMISSION", source=downgraded)
    for source in (downgraded,
                   EDITOR.replace("checked_sub_mut(B, 1, 2)", "checked_sub(B, 1, 2)"),
                   EDITOR.replace("relay(S, 0, First)", "relay(Head, 0, First)")):
        error = reject(original, "E_SLICE_PERMISSION", source=source)
        require(CLIENT + ":" in error, error)
    # The imported reader retains a loan until its last use. The two
    # exclusive parameters accept adjacent ranges but never aliases.
    delayed = EDITOR.replace("R = byte_views:last(S, V),",
                             "R = byte_views:last(S, V), {ok,_} = byte_views:peek(Head),")
    reject(original, "E_BORROW_CONFLICT", source=delayed)
    repeated = EDITOR.replace("ok = byte_views:pair(T, S)", "Alias = S, ok = byte_views:pair(Alias, S)")
    require("byte_views:pair/2" in reject(original, "E_BORROW_CONFLICT", source=repeated), repeated)
    gap = EDITOR.replace("<<7,8>>", "<<7>>")
    error = reject(original, "E_UNINITIALIZED", source=gap)
    require("checked_sub_mut" in error and "[2, 3)" in error and "buffer allocated here" in error, error)
    print("PASS C03 and PH10 stale contracts, read-only upgrades and incomplete views preserve the batch")

    fresh = root / "downstream"
    fresh.mkdir()
    downstream = fresh / "editor.ebii"
    downstream.write_bytes(packet)
    (fresh / "consumer.ebi").write_text(CONSUMER)
    args = ("consumer.ebi", "editor.ebii", *PUBLISH)
    replay = check(fresh, *args)
    require(replay.startswith("interface editor rechecked editor.ebii modules=2\n"), replay[:250])
    replayed(replay, prefix="editor.ebii")
    require(call_targets(replay, "consumer:forward/3") == ["editor:relay/3"], replay)
    nested = fresh / "release"
    write_contract(sections((nested / "consumer.ebii").read_bytes())[1], "consumer:forward/3")
    previous = snapshot(nested)
    # This edit preserves the byte framing and the allocation record. Replay
    # must still rediscover the uninitialized byte inside the imported module.
    require(packet.count(b"<<7,8>>") == 1, "missing sparse write")
    downstream.write_bytes(packet.replace(b"<<7,8>>", b"<<7  >>"))
    error = check(fresh, *args, error="E_UNINITIALIZED")
    require("editor.ebii/editor.ebi:" in error and "[2, 3)" in error, error)
    require(snapshot(nested) == previous and snapshot(release) == saved, "damaged nested release")

    # A compatible edit may replace the batch. Inspect the rebuilt private
    # function to distinguish fresh code from the earlier implementation.
    (root / CLIENT).write_text(EDITOR)
    library.write_bytes(revised)
    core = check(root, CLIENT, LIBRARY, "--require-interface", "required.ebii", *PUBLISH)
    require("arg[1] int 0 ::" in replayed(core), "reused the old index")
    updated = (release / "editor.ebii").read_bytes()
    require(updated != packet and sections(updated)[1] == forwarded, "stale package or new contract")
    print("PASS PH10 downstream recheck and compatible private implementation replacement")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-mutable-slice-interfaces-") as directory:
        main(Path(directory), Path(sys.argv[1]).resolve())
