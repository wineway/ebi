"""Storage interface replay, source-level relations and target capability checks."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable

EBI, = map(executable, sys.argv[1:])
RUNTIME = os.getenv("EBI_TEST_RUNTIME", "1") == "1"
PACKAGE = "build" if RUNTIME else "check"
CAPABILITY_ERROR = "E_TARGET_CAPABILITY:" if RUNTIME else "E_LLVM_UNSUPPORTED: native resources"
CASES = Path(__file__).resolve().parent / "heap_updates"


def run(*cmd, error=None):
    p = subprocess.run(cmd, text=True, capture_output=True, cwd=root, timeout=60,
                       env=dict(os.environ, EBI_ROCQ=str(root / "missing")))
    if p.returncode != int(bool(error)) or error and error not in p.stderr:
        raise AssertionError((cmd, p.returncode, p.stdout[-350:], p.stderr[:1200]))
    return p.stderr if error else p.stdout


def files(dest):
    return {p.relative_to(dest): p.read_bytes() for p in dest.rglob("*") if p.is_file()}


def contract(module, *names, function="set/2"):
    original = (CASES / f"{module}.ebi").read_text()
    return original.replace("\n", "\n-check({" + function + ", [" + ", ".join(names) + "]}).\n", 1)


def source(name, content):
    path = root / (name + ".ebi")
    path.write_text(content)
    return path


def package(name):
    dest = root / (name + "-library")
    run(EBI, PACKAGE, CASES / (name + ".ebi"), "-o", dest, "--emit-interface")
    file = dest / (name + ".ebii")
    assert file.read_bytes().startswith(b"EBI-INTERFACE 3\n")
    return file


def interfaces():
    archive = package("cell_owner")
    data = archive.read_bytes()
    assert b'cell "type counter/0" identity=u32 shape="4" bytes=4 align=4' in data
    assert b'cell "type box/1" parameter="T" abi=cells-v2' in data
    assert b"heap-updates-v1" in data and b" abi=cells-v2" in data
    dest = root / "release"
    client = source("client", (CASES / "client.ebi").read_text())
    cmd = [EBI, PACKAGE, client, archive, "--emit-interface", "-o", dest]
    run(*cmd)
    saved = files(dest)
    run(*cmd, "--no-normalization-cache")
    assert saved == files(dest)
    assert "interface cell_owner rechecked" in run(EBI, "check", client, archive, "--dump-core")
    if RUNTIME:
        abi = json.loads(saved[Path("client.abi.json")])
        assert [e["function"] for e in abi["entries"] if e["visibility"] == "external"] == ["client:main/0"]
        assert {"ebi_rt_v1_cell_alloc", "ebi_rt_v1_cell_take"} <= set(abi["runtime_imports"])
    else:
        assert set(saved) == {Path("client.ebii")}
        run(EBI, "build", client, archive, "-o", dest, error=CAPABILITY_ERROR)
        assert files(dest) == saved
    for old, new, code in [(b"INTERFACE 3", b"INTERFACE 2", "E_INTERFACE:"),
                           (b"identity=u32", b"identity=u16", "E_INTERFACE_CONTRACT:"),
                           (b"bytes=4", b"bytes=8", "E_INTERFACE_CONTRACT:"),
                           (b"abi=cells-v2", b"abi=cells-v9", "E_INTERFACE_CONTRACT:")]:
        bad = root / "changed.ebii"
        assert old in data
        bad.write_bytes(data.replace(old, new, 1))
        run(EBI, "build", client, bad, "-o", dest, "--emit-interface", error=code)
        assert files(dest) == saved
    changed = client.read_text().replace("box(u32())", "box(integer())")
    invalid = root / "invalid.ebi"
    invalid.write_text(changed.replace("-module(client).", "-module(invalid)."))
    run(EBI, "build", invalid, archive, "-o", dest, error="E_HEAP_STORAGE")
    assert files(dest) == saved
    # The client embeds the producer even though its own archive is elsewhere.
    # Changing only the private body cannot bypass the retained definition.
    original = (CASES / "cell_owner.ebi").read_text()
    producer = source("cell_owner", original.replace("alloc(41)", "alloc(40)"))
    reason = "E_OUTPUT_COLLISION:" if RUNTIME else "E_INTERFACE_BINDING:"
    message = run(EBI, "check", producer, "--emit-interface", "-o", dest, error=reason)
    assert "cell_owner" in message and files(dest) == saved

    sample = package("typed_sample")
    original = (CASES / "typed_sample.ebi").read_text()
    assert 'shape="(14)" bytes=8 align=4 offsets=[0,4]' in sample.read_text()
    # Same nominal signature and same total bytes. Change field identity,
    # then the first field's width without changing the other offsets.
    for changed in (original.replace("tag ::", "kind ::"),
                    original.replace("tag :: u8()", "tag :: u32()")):
        path = source("typed_sample", changed)
        message = run(EBI, "check", path, "--require-interface", sample, error="E_INTERFACE_CONTRACT:")
        assert 'cell "typed_sample:change/2 operation 1 alloc"' in message, message
    previous = package("move_set")
    desc = previous.read_text().split("DEFINITIONS\n", 1)[0]
    assert 'update "move_set:set/2" input=1 result=root source=input' in desc
    assert "write-offset=0 bytes-from=2" in desc
    assert "cell-bits=" not in desc
    assert "value=" not in desc and "target=" not in desc
    for name in ("renewset", "readback"):
        path = source("move_set", (CASES / f"{name}.ebi").read_text().replace(name, "move_set"))
        run(EBI, "check", path, "--require-interface", previous, error="E_INTERFACE_CONTRACT:")
        snapshot = files(previous.parent)
        republish = [] if RUNTIME else ["--emit-interface", "--require-interface", previous]
        run(EBI, PACKAGE, path, "-o", previous.parent, *republish, error="E_INTERFACE_CONTRACT:")
        assert snapshot == files(previous.parent)
    cells = package("cell_updates")
    data = cells.read_bytes()
    assert b"cell-bits=8 value-from=1" in data and b"cell-bits=32 value-from=2" in data
    assert b"bytes-from=" not in data and b"write-offset=" not in data
    for old, new in [(b"cell-bits=32", b"cell-bits=16"), (b"value-from=1", b"value-from=2")]:
        changed = root / "changed.ebii"
        changed.write_bytes(data.replace(old, new, 1))
        run(EBI, "check", CASES / "cell_updates.ebi", "--require-interface", changed,
            error="E_INTERFACE_CONTRACT:")
    print("v3 interface replay, layouts, stale evidence and transactional rollback passed")


def generic_cells():
    provider = source("heap_box", """-module(heap_box).
-export_ebi([round/1]).
-specialize(round/1, [{A,u8()}, {A,i128()}]).
-spec round(A) -> A.
round(X) -> {ok,C}=ebi_heap:alloc(X), ebi_heap:take(C).
""")
    library = root / "heap-library"
    run(EBI, PACKAGE, provider, "-o", library, "--emit-interface")
    provider.unlink()
    archive = library / "heap_box.ebii"
    summary = archive.read_text()
    assert 'cell "heap_box:round/1 constraint 1" parameter="A" abi=cells-v2' in summary
    assert 'identity=u8 shape="1" bytes=1' in summary
    assert 'identity=i128 shape="q" bytes=16' in summary
    assert "identity=u64" not in summary

    client = source("box_client", """-module(box_client).
-export([get/1,via/1,selected/1]).
-spec get(u64()) -> u64().
get(X) -> heap_box:round(X).
-spec applyto(B,fun((B)->B)) -> B.
applyto(X,F) -> F(X).
-spec via(i16()) -> i16().
via(X) -> applyto(X,fun heap_box:round/1).
-spec through(U) -> U.
through(X) -> applyto(X,fun heap_box:round/1).
-spec selected(f32()) -> f32().
selected(X) -> through(X).
""")
    out = root / "box_release"
    args = [EBI, PACKAGE, client, archive, "-o", out, "--emit-interface"]
    run(*args)
    saved = files(out)
    run(*args, "--no-normalization-cache")
    assert files(out) == saved and archive.read_text() == summary
    combined = saved[Path("box_client.ebii")].decode()
    assert ('cell "box_client:get/1 call 1 heap_box:round/1 constraint 1" '
            'identity=u64 shape="8" bytes=8 align=8 offsets=[] abi=cells-v2') in combined
    assert ('cell "box_client:via/1 reference 1 heap_box:round/1 constraint 1" '
            'identity=i16 shape="h" bytes=2 align=2 offsets=[] abi=cells-v2') in combined
    assert 'cell "box_client:through/1 constraint 1" parameter="U" abi=cells-v2' in combined
    assert ('cell "box_client:selected/1 call 1 box_client:through/1 constraint 1" '
            'identity=f32 shape="f" bytes=4 align=4 offsets=[] abi=cells-v2') in combined
    if RUNTIME:
        abi = json.loads(saved[Path("box_client.abi.json")])
        assert {(s["operation"], s["identity"]) for s in abi["cells"]} == {
            (op, name) for name in ("u8", "i128", "u64", "i16", "f32") for op in ("alloc", "take")}
    for ty, original, other in (("u64()", 'identity=u64 shape="8"', 'identity=i64 shape="l"'),
                                ("i16()", 'identity=i16 shape="h"', 'identity=u16 shape="2"'),
                                ("f32()", 'identity=f32 shape="f"', 'identity=u32 shape="4"')):
        invalid = source("bad_use", client.read_text().replace("box_client", "bad_use")
                         .replace(ty, "binary()"))
        run(EBI, PACKAGE, invalid, archive, "-o", out, "--emit-interface", error="E_HEAP_STORAGE")
        assert files(out) == saved
        # A different machine type of the same size must invalidate each use,
        # even though no cell handle appears in either signature.
        changed = root / "stale.ebii"
        changed.write_text(combined.replace(original, other, 1))
        run(EBI, "check", client, archive, "--require-interface", changed,
            error="E_INTERFACE_CONTRACT")
        assert files(out) == saved


def entries(dump, name):
    core = dump.split("\n  function ", 1)[0]
    body = core.split(f"runtime {name} ", 1)[1].split("\nruntime ", 1)[0]
    lowered = dump.split(f"\n  function {name} ", 1)[1].split("\n  function ", 1)[0]
    return body, lowered


def cell_package(module, stores):
    declarations = "".join(f"-check({{{fn}/2, [in_place, no_copy]}}).\n" for fn, *_ in stores)
    original = (CASES / f"{module}.ebi").read_text()
    path = source(module, original.replace("\n", "\n" + declarations, 1))
    dest = root / f"{module}-contracts"
    dump = run(EBI, "check", path, "--dump-core", "--dump-runtime", "--emit-interface", "-o", dest)
    archive = dest / f"{module}.ebii"
    data = archive.read_bytes()
    assert data.startswith(b"EBI-INTERFACE 3\n")
    header = data.split(b"DEFINITIONS\n", 1)[0].decode().splitlines()
    for fn, owner, ident, widths in stores:
        name = f"{module}:{fn}/2"
        value = 3 - owner
        shape = f"cell={ident} value=arg{value}"
        if widths is not None:
            shape += " widths=" + widths
        for text in entries(dump, name):
            assert f"update input={owner} path=root result=input storage=unbound" in text, text
            assert "old-payload=no snapshot observed scope=checked-entry committed-write=yes" in text, text
            assert re.search(r"checked store v\d+ " + re.escape(shape) +
                             r" success=return v\d+ failure=drop v\d+ target=pending", text), text
        descriptor = f"cell-bits={ident[1:]}" if widths is None else f'record={ident} widths="{widths}"'
        expected = (f'    update "{name}" input={owner} result=root source=input '
                    f'old="no snapshot observed" unknown-calls=0 writes-on-return=1 {descriptor} '
                    f'value-from={value} requires=in_place requires=no_copy')
        assert header.count(expected) == 1, header
    run(EBI, "check", path, "--no-normalization-cache", "--require-interface", archive)
    saved = files(dest)
    run(EBI, "build", path, "-o", dest, "--emit-interface", error=CAPABILITY_ERROR)
    assert saved == files(dest)
    return path, archive


def cell_contracts():
    def identity(record, *fields):
        return "record." + ".".join(part.encode().hex() for part in ("record_updates", record, *fields))

    fields = ("tag", "mode", "left", "right", "mark")
    packet, mirror = (identity(name, *fields) for name in ("packet", "mirror"))
    # Both orderings, with owner and value aliases in swap8 and replace.
    cell_package("cell_updates", [("swap8", 2, "u8", None), ("swap32", 1, "u32", None)])
    path, archive = cell_package("record_updates", [
        ("replace", 1, packet, "11441"), ("reverse", 2, mirror, "11441"),
        ("packed", 2, identity("quad", "a", "b", "c", "d"), "4444"),
        ("empty", 1, identity("empty"), ""),
    ])
    original = path.read_text()
    for old, new, code in [
        ("), #packet{}) ->", "), #mirror{}) ->", "E_HEAP_STORAGE:"),
        ("Next = V,", "_=ebi_heap:load(Owner), Next = V,", "E_UPDATE_COPY:"),
        ("Result = Owner,", "{ok,Result}=heap:new(Next),", "E_UPDATE_ORIGIN:"),
    ]:
        assert original.count(old) == 1
        path.write_text(original.replace(old, new))
        run(EBI, "check", path, error=code)
    # A legal fresh mirror result still lacks a matching unique input.
    mismatch = original.replace("), #packet{}) -> ebi_heap:cell(#packet{}).",
                                "), #mirror{}) -> ebi_heap:cell(#mirror{}).")
    mismatch = mismatch.replace("ok = ebi_heap:store(Owner, Next),", "ok=ebi_heap:free(Owner),")
    path.write_text(mismatch.replace("Result = Owner,", "{ok,Result}=heap:new(Next),"))
    run(EBI, "check", path, error="E_UPDATE_SIGNATURE:")
    path.write_text(original)

    # Change only the update row, preserving payload descriptions, embedded
    # source and valid package byte counts, including when removing a requirement.
    client = source("consumer", "-module(consumer).\n-spec main() -> ok.\nmain() -> ok.\n")
    assert "interface record_updates rechecked" in run(EBI, "check", client, archive, "--dump-core")
    dest = archive.parent
    saved = files(dest)
    magic, size, entry, length, body = archive.read_bytes().split(b"\n", 4)
    summary, definitions = body[:int(length)], body[int(length):]
    row, = [s for s in summary.decode().splitlines()
            if s.startswith('    update "record_updates:replace/2"')]
    for old, new in [(packet, mirror), ('widths="11441"', 'widths="14141"'),
                     ("input=1", "input=2"), ("value-from=2", "value-from=1"),
                     ("writes-on-return=1", "writes-on-return=0"),
                     (" requires=in_place", ""), (" requires=no_copy", "")]:
        assert row.count(old) == 1
        modified = summary.replace(row.encode(), row.replace(old, new).encode())
        bad = root / "changed.ebii"
        bad.write_bytes(b"\n".join([magic, size, entry, str(len(modified)).encode(), modified + definitions]))
        message = run(EBI, "check", client, bad, "--emit-interface", "-o", dest, error="E_INTERFACE_CONTRACT:")
        assert row in message and files(dest) == saved, message
        run(EBI, "check", path, "--require-interface", bad, error="E_INTERFACE_CONTRACT:")
    print("scalar and record store obligations, pending target evidence and v3 update mutations passed")


def cell_paths(opts):
    def case(prop, body):
        return source("cell_paths", "-module(cell_paths).\n"
                      f"-check({{replace/2, [{prop}]}}).\n"
                      "-spec replace(unique(ebi_heap:cell(u32())), u32()) -> ebi_heap:cell(u32()).\n"
                      f"replace(C,V) -> {body}.\n")

    snapshot = "Alias=C, _=ebi_heap:load(Alias), ok=ebi_heap:store(C,V), C"
    fresh = "ok=ebi_heap:store(C,V), {ok,Next}=heap:new(V), Next"
    recursive = ("ok=write(C,V), C.\n"
                 "-spec write(borrow_mut(ebi_heap:cell(u32())), u32()) -> ok.\n"
                 "write(C,V) -> case V of 0 -> ebi_heap:store(C,V); _ -> write(C,0) end")
    helper = ("_=read(C), ok=ebi_heap:store(C,V), C.\n"
              "-spec read(ebi_heap:cell(u32())) -> u32(). read(X) -> ebi_heap:load(X)")
    for prop, body, code, detail in [
        ("no_copy", snapshot, "E_UPDATE_COPY", "via ebi_heap:load"),
        ("no_copy", helper, "E_UPDATE_COPY", "via cell_paths:read/1"),
        ("no_copy", "_=ebi_heap:take(C), {ok,Next}=heap:new(V), Next", "E_UPDATE_COPY", "via ebi_heap:take"),
        ("in_place", fresh, "E_UPDATE_ORIGIN", "result source fresh, expected argument 1"),
        ("in_place", "{ok,A}=heap:new(V), ok=ebi_heap:store(A,V), C",
         "E_UPDATE_EVIDENCE", "committed write to argument 1"),
        ("in_place", recursive, "E_UPDATE_EVIDENCE", "committed write to argument 1"),
        ("no_copy", recursive, "E_UPDATE_EVIDENCE", "unknown old payload use"),
        ("in_place, no_copy", "A=C, ok=ebi_heap:store(C,ebi_heap:load(A)), C",
         "E_BORROW_CONFLICT", "overlapping access"),
        ("in_place, no_copy", "A=C, _=ebi_heap:take(A), ok=ebi_heap:store(C,V), C",
         "E_USE_AFTER_MOVE", "resource was consumed"),
    ]:
        error = run(EBI, "check", case(prop, body), *opts, error=code)
        assert detail in error and "cell_paths:replace/2" in error, error

    # Snapshot traffic and return identity are independent. A pure transfer
    # still has a no_copy obligation, even though it has no write to audit.
    for prop, body, origin, traffic, write in [
        ("in_place", snapshot, "input", "snapshot", "yes"),
        ("no_copy", fresh, "fresh", "no snapshot observed", "yes"),
        ("no_copy", "C", "input", "no snapshot observed", "unknown"),
    ]:
        path = case(prop, body)
        dump = run(EBI, "check", path, *opts, "--dump-core", "--dump-runtime")
        for text in entries(dump, "cell_paths:replace/2"):
            assert f"update input=1 path=root result={origin} storage=unbound old-payload={traffic}" in text
            assert f"committed-write={write}" in text and "checked store" not in text, text
        expected = "E_TARGET_CAPABILITY:" if "heap:new(" in body else CAPABILITY_ERROR
        run(EBI, "build", path, *opts, "-o", "blocked", error=expected)


def scalar_stores(opts):
    dump = run(EBI, "check", CASES / "cell_updates.ebi", *opts, "--dump-core", "--dump-runtime")
    for bits, value, owner in [(8, 1, 2), (32, 2, 1)]:
        name = f"cell_updates:swap{bits}/2"
        for text in entries(dump, name):
            assert f"update input={owner} path=root result=input" in text, text
            assert ("committed-write=yes" in text and "operation ebi_heap:store " in text
                    and "byte_size(arg" not in text), text
            assert re.search(rf"checked store v\d+ cell=u{bits} value=arg{value} "
                             r"success=return v\d+ failure=drop v\d+ target=pending", text), text
    # Each of these is a legal source update. None is the direct single
    # store of an independently supplied scalar with exactly the same type.
    for ty, body in [("u8()", "ok=ebi_heap:store(C,V)"),
                     ("u32()", "ebi_heap:store(C,V)"),
                     ("u32()", "ok=ebi_heap:store(C,42)"),
                     ("u32()", "_=ebi_heap:load(C), ok=ebi_heap:store(C,V)"),
                     ("u32()", "ok=ebi_heap:store(C,V), ok=ebi_heap:store(C,V)")]:
        path = source("wide", "-module(wide).\n"
                       f"-spec f(unique(ebi_heap:cell(u32())), {ty}) -> ebi_heap:cell(u32()).\n"
                       f"f(C,V) -> {body}, C.\n")
        text = run(EBI, "check", path, *opts, "--dump-core")
        assert "committed-write=yes" in text and "checked store" not in text, text


def status_paths(opts):
    accepts = ("alias_status", "branch_status", "via_status", "last_status", "match_status",
               "snapshot_status")
    rejects = ("ignored_status", "stale_status", "caught_status", "masked_status", "other_status")
    for name in (*accepts, *rejects):
        path = source("wrappers", contract("wrappers", "in_place", function=f"{name}/2"))
        if name in rejects:
            error = run(EBI, "check", path, *opts, error="E_UPDATE_EVIDENCE")
            assert "committed write to argument 1 on every normal return" in error
        else:
            text = run(EBI, "check", path, *opts, "--dump-core", "--dump-runtime")
            for entry in entries(text, f"wrappers:{name}/2"):
                assert "committed-write=yes" in entry and "checked write" not in entry, entry
            run(EBI, "build", path, *opts, "-o", "blocked", error=CAPABILITY_ERROR)
    # The new status analysis must not let a skipped write in one arm,
    # an unobserved argument or a helper that masks failure establish ok.
    for body in ["S=ok, case D of <<>> -> S=ebi_mem:write(B,0,D); _ -> ok end, ok=S, B",
                 "ok=hide(ebi_mem:write(B,0,D)), B",
                 "ok=mask(B,D), B",
                 "ok=partial(B,D), B"]:
        bad = source("mask", "-module(mask).\n-check({f/2,[in_place]}).\n"
                     "-spec f(unique(buffer()),binary()) -> buffer().\n"
                     f"f(B,D) -> {body}.\n"
                     "-spec hide(ok | {error,atom()}) -> ok. hide(_) -> ok.\n"
                     "-spec mask(borrow_mut(buffer()),binary()) -> ok.\n"
                     "mask(B,D) -> ebi_mem:write(B,0,D), ok.\n"
                     "-spec partial(borrow_mut(buffer()),binary()) -> ok | {error,atom()}.\n"
                     "partial(B,D) -> case D of <<>> -> ok; _ -> ebi_mem:write(B,0,D) end.\n")
        run(EBI, "check", bad, *opts, error="E_UPDATE_EVIDENCE")


def relations():
    cases = [
        ("renewset", "set/2", "in_place", "E_UPDATE_ORIGIN", "result source fresh"),
        ("readback", "set/2", "no_copy", "E_UPDATE_COPY", "via ebi_mem:read"),
        ("wrappers", "save/2", "no_copy", "E_UPDATE_COPY", "via wrappers:read/1"),
        ("wrappers", "snapshot_status/2", "no_copy", "E_UPDATE_COPY", "via wrappers:read_status/2"),
        ("wrappers", "mixed/3", "in_place", "E_UPDATE_ORIGIN", "result source mixed"),
        ("wrappers", "replace/2", "in_place", "E_UPDATE_ORIGIN", "result source fresh"),
        ("move_set", "main/0", "in_place", "E_UPDATE_SIGNATURE", "unique(buffer())"),
    ]
    for opts in ([], ["--no-normalization-cache"]):
        scalar_stores(opts)
        cell_paths(opts)
        status_paths(opts)
        for fn in ("readonly", "skipped", "ignored", "unrelated"):
            path = source("wrappers", contract("wrappers", "in_place", function=f"{fn}/2"))
            err = run(EBI, "check", path, *opts, error="E_UPDATE_EVIDENCE")
            assert "committed write to argument 1 on every normal return" in err
        for module, fn, prop, code, detail in cases:
            path = source(module, contract(module, prop, function=fn))
            error = run(EBI, "check", path, *opts, error=code)
            assert detail in error and re.search(fr"{module}\.ebi:2:\d+: error", error), error
        for module, fn, prop in [("renewset", "set/2", "no_copy"), ("readback", "set/2", "in_place"),
                                 ("typed_move", "replace/2", "in_place"),
                                 ("cell_owner", "replace/2", "in_place"),
                                 ("record_replace", "change/2", "no_copy"),
                                 ("wrappers", "pass/2", "in_place"), ("move_set", "set/2", "no_copy"),
                                 ("wrappers", "via_borrow/2", "in_place"),
                                 ("wrappers", "checked/2", "in_place")]:
            path = source(module, contract(module, prop, function=fn))
            run(EBI, "check", path, *opts)
            run(EBI, "build", path, *opts, "-o", "blocked", error=CAPABILITY_ERROR)
        dump = run(EBI, "check", CASES / "wrappers.ebi", *opts, "--dump-core", "--dump-runtime")
        for fn, result, copy in [("mixed/3", "mixed", False), ("fresh/2", "fresh", False),
                                 ("save/2", "input", True), ("pass/2", "input", False),
                                 ("replace/2", "fresh", False), ("checked/2", "input", False),
                                 ("via_borrow/2", "input", False), ("skipped/2", "input", False)]:
            body, lowered = entries(dump, f"wrappers:{fn}")
            assert re.findall(r"^  update .+$", body, re.M) == re.findall(r"^  update .+$", lowered, re.M)
            assert f"update input=1 path=root result={result}" in body
            assert ("old-payload=snapshot" in body) == copy
            expected = "yes" if fn in ("save/2", "pass/2", "via_borrow/2", "checked/2") else "unknown"
            assert "committed-write=" + expected in body, body
            assert "forward argument" not in body
        assert dump.count("operation wrappers:set/2") >= 6
    for sig, body, error in [
        ("unique(buffer()), unique(buffer())", "f(A,_B) -> A", "E_UPDATE_SIGNATURE"),
        ("buffer()", "f(_B) -> {ok,B}=ebi_mem:alloc(1),B", "E_UPDATE_SIGNATURE"),
        ("unique(buffer())", "f(B) -> B", "E_UPDATE_EVIDENCE"),
        ("unique(buffer())", "f(_B) -> error(fail)", "E_UPDATE_ORIGIN"),
    ]:
        n = sig.count(",") + 1
        path = source("bad", f"-module(bad).\n-check({{f/{n}, [in_place]}}).\n-spec f({sig}) -> buffer().\n{body}.\n")
        run(EBI, "check", path, error=error)
    assert not (root / "blocked").exists()
    print("scalar stores, write statuses, aliases, mixed returns and independent obligations passed")


with TemporaryDirectory(prefix="ebi-interfaces-") as tmp:
    root = Path(tmp)
    interfaces()
    generic_cells()
    cell_contracts()
    relations()
