"""TH4-5, SU4-6. Bind actual source proofs, production runtime and sealed ELF."""
import ctypes as c
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from linked_updates import (Binary, CASES, CellStats, CTX, Pair, Stats, U32, U64,
                            bind, functions_in, process, run_buffer, runtime_calls)


# The default exercises one optimization level per single-module shape.
CASES_BY_KIND = {
    "bytes": ("move_set", "set", ["in_place", "no_copy"], 0),
    "offset": ("write_at", "set", ["in_place", "no_copy"], 2),
    "u8": ("cell_updates", "swap8", ["no_copy"], 1),
    "u32": ("cell_updates", "swap32", ["in_place"], 2),
    "record": ("record_replace", "change", ["in_place", "no_copy"], 3),
    "batch": ("cell_updates", "swap32", ["in_place", "no_copy"], 2),
}

DRIVER = """-module(driver).
-export([change/2]).
-spec change(u32(), u32()) -> {u32(), u32()}.
change(First, Next) ->
    {ok,C} = heap:new(First),
    Before = ebi_heap:load(C),
    C := cell_updates:swap32(C,Next),
    {Before,ebi_heap:take(C)}.
"""


def invoke(*args, error=None, **env):
    cmd = [ebi, "build", *args]
    result = subprocess.run(cmd, cwd=work, text=True, capture_output=True, timeout=420,
                            env={**os.environ, **env})
    if result.returncode != int(bool(error)) or (error and error not in result.stderr):
        raise AssertionError((cmd, result.returncode, error, result.stdout[-450:], result.stderr[-900:]))
    return result.stdout, result.stderr


def digest(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def snapshot(out):
    return {p.relative_to(out): (digest(p), p.stat().st_mtime_ns, p.stat().st_ino)
            for p in out.rglob("*") if p.is_file()}


def bytes_host(lib):
    run_buffer(lib)
    entry = bind(lib, "ebi_8_move_set_apply_1", c.POINTER(Binary), CTX, c.c_char_p, U64)
    release = bind(lib, "ebi_rt_v1_release_binary", c.POINTER(Binary), result=None)
    for size in range(4):
        out = Binary()
        with process(lib, 1, 1) as ctx:
            assert entry(c.byref(out), ctx, b"abc", size) == (0 if size <= 1 else 3)
            s = Stats()
            assert bind(lib, "ebi_rt_v1_stats", c.POINTER(Stats), CTX)(c.byref(s), ctx) == 0
            assert s.allocations == s.releases == 1
            assert (s.implicit_drops, s.freezes, s.snapshots) == (
                (0, 1, 1) if size <= 1 else (1, 0, 0))
            assert s.copied_bytes == (size + 1 if size <= 1 else 0)
        if size <= 1:
            assert out.size == 1 and out.data[0] == (97 if size else 0)
            release(c.byref(out))
        else:
            assert not out.size and not out.data

    # The same checked write can also take a partially initialized owner.
    # A successful zero-byte write leaves the gap intact. An initialized
    # zero byte is readable and an unrelated byte at the end is preserved.
    probe = bind(lib, "ebi_8_move_set_probe_3", c.POINTER(Binary), CTX,
                 c.c_char_p, U64, U32, U32)
    for size in range(6):
        data = b"\x00abcd"[:size]
        known = [None, None, None, 9]
        known[:size] = data
        for start, length in [(0, 0), (0, 1), (2, 1), (3, 1), (0, 4)]:
            expected = known[start:start+length]
            code = 3 if size > 4 else 2 if None in expected else 0
            out = Binary()
            with process(lib, 4, 4) as ctx:
                assert probe(c.byref(out), ctx, data, size, start, length) == code
                s = Stats()
                assert bind(lib, "ebi_rt_v1_stats", c.POINTER(Stats), CTX)(c.byref(s), ctx) == 0
                assert s.zeroed_bytes == 0 and s.implicit_drops == 1 and s.snapshots == int(code == 0)
                assert s.copied_bytes == 1 + (size if size <= 4 else 0) + (0 if code else length)
            if code:
                assert not out.data and not out.size
            else:
                assert out.size == length and list(out.data[:length]) == expected
                release(c.byref(out))


def offset_host(lib):
    probe = bind(lib, "ebi_8_write_at_probe_3", c.POINTER(Binary), CTX, U64, c.c_char_p, U64, U64)
    stats = bind(lib, "ebi_rt_v1_stats", c.POINTER(Stats), CTX)
    release = bind(lib, "ebi_rt_v1_release_binary", c.POINTER(Binary), result=None)
    # The caller initializes only the two endpoints. A read after a successful
    # update must still distinguish unwritten holes from a written zero.
    for offset in (0, 1, 2, 4, 5, 6, 2**32, 2**64 - 1):
        for data in (b"", b"\0", b"abc", b"12345", b"123456"):
            valid = offset <= 5 and len(data) <= 5 - offset
            expected = [1, None, None, None, 5]
            if valid:
                expected[offset:offset + len(data)] = data
            for pos, value in enumerate(expected):
                code = 3 if not valid else 2 if value is None else 0
                out = Binary()
                with process(lib, 5, 5) as ctx:
                    result = probe(c.byref(out), ctx, offset, data or None, len(data), pos)
                    assert result == code, (offset, data, pos, code, result)
                    s = Stats()
                    assert stats(c.byref(s), ctx) == 0
                    assert s.allocations == s.releases == s.implicit_drops == 1
                    assert not s.zeroed_bytes and s.snapshots == int(code == 0)
                    assert s.copied_bytes == 2 + (len(data) if valid else 0) + int(code == 0)
                if code:
                    assert not out.data and not out.size
                else:
                    assert out.size == 1 and out.data[0] == value
                    release(c.byref(out))


class Sample(c.Structure):
    _fields_ = [("tag", c.c_uint8), ("count", U32)]


def cell_host(lib, kind):
    if kind == "record":
        ty = Sample
        symbol = "ebi_14_record_replace_demo_1"
        entry = bind(lib, symbol, c.POINTER(ty), CTX, c.POINTER(ty))
    else:
        ty = {"u8": c.c_uint8, "u32": U32}[kind]
        entry = bind(lib, "ebi_12_cell_updates_demo_1", c.POINTER(ty), CTX, ty)
    n = c.sizeof(ty)
    for enough in [False, True]:
        with process(lib, n if enough else n - 1, n) as ctx:
            values = [0, 1, 255] if kind != "u32" else [0, 1, 255, 2**32 - 1]
            for v in values:
                result = ty()
                arg = c.byref(ty(v, 77)) if ty == Sample else ty(v)
                assert entry(c.byref(result), ctx, arg) == (0 if enough else 3)
                if enough:
                    if ty == Sample:
                        assert (result.tag, result.count) == (4, 99)
                    else:
                        assert result.value == v
            stats = CellStats()
            assert bind(lib, "ebi_rt_v1_cell_stats", c.POINTER(CellStats), CTX)(
                c.byref(stats), ctx) == 0
            count = len(values) if enough else 0
            assert stats.allocations == stats.stores == stats.takes == count
            assert stats.loads == stats.drops == stats.exit_reclaims == 0


def batch_host(lib):
    assert not hasattr(lib, "ebi_12_cell_updates_swap32_2")
    change = bind(lib, "ebi_6_driver_change_2", c.POINTER(Pair), CTX, U32, U32)
    read = bind(lib, "ebi_rt_v1_cell_stats", c.POINTER(CellStats), CTX)
    for quota, cap in ((4, 4), (3, 4), (4, 3)):
        for values in ((41, 42), (0xffffffff, 0), (0, 0xffffffff)):
            with process(lib, quota, cap) as ctx:
                pair = Pair(8, 9)
                success = min(quota, cap) >= 4
                assert change(c.byref(pair), ctx, *values) == (0 if success else 3)
                assert (pair.before, pair.after) == (values if success else (8, 9))
                stats = CellStats()
                assert read(c.byref(stats), ctx) == 0
                counts = stats.allocations, stats.loads, stats.stores, stats.takes
                assert counts == (int(success),) * 4
                assert not (stats.frees or stats.drops or stats.exit_reclaims)


def check_batch(out, link, report):
    # The proof identifies the checked provider. Both the provider's body and
    # the private copy invoked by the public consumer must survive the link.
    modules = ["cell_updates", "driver"]
    assert report["schema"] == 2 and report["module"] == "driver"
    assert report["entries"] == ["ebi_6_driver_change_2"]
    assert [item["module"] for item in report["members"]] == modules
    assert list(out.glob("*.link.json")) == [link]
    assert list(out.glob("*.so")) == [out / "driver.so"]
    assert re.search(r"\bcall\b.*@ebi_12_cell_updates_swap32_2\(", (out / "driver.ll").read_text())
    verified, = report["updates"]
    for i, item in enumerate(report["members"]):
        name = item["module"]
        obj = out / f"{name}.o"
        abi = json.loads((out / f"{name}.abi.json").read_bytes())
        assert abi["linked_batch"] == {"entry": "driver", "modules": modules,
                                       "link_sha256": digest(link)}
        assert abi["link_inputs_sha256"] == report["link_inputs_sha256"]
        update, = [u for u in abi["updates"] if u["function"] == verified["function"]]
        assert update["write"]["value_id"] == verified["proof"]["value_id"]
        assert all(update["requirements"][p] == "pending" for p in ("in_place", "no_copy"))
        assert item["object_sha256"] == digest(obj) and item["section"] == f".ebi.unit.{i}"
        code = obj.read_bytes()
        start, _, size = functions_in(code)["ebi_12_cell_updates_swap32_2"]
        calls = list(runtime_calls(code))
        assert item["runtime_call_sites"] == len(calls)
        assert any(fn == "ebi_rt_v1_cell_store" and start <= place < start + size
                   for fn, place in calls)


def prepare(kind, names):
    module, fn, _, _ = CASES_BY_KIND[kind]
    arity = 3 if kind == "offset" else 2
    folder = CASES.parent / "rocq" if kind == "offset" else CASES
    text = (folder / f"{module}.ebi").read_text()
    if kind == "bytes":
        text = text.replace("ebi_mem:alloc(", "heap:zalloc(").replace(
            "[main/0]", "[main/0, apply/1, probe/3]")
        text += """
-spec apply(binary()) -> binary().
apply(Data) ->
    {ok,B} = heap:zalloc(1),
    C = set(B,Data),
    ebi_mem:freeze(C).

-spec probe(binary(),u32(),u32()) -> binary().
probe(Data,Offset,Length) ->
    {ok,B}=heap:alloc(4),
    ok=ebi_mem:write(B,3,<<9>>),
    C=set(B,Data),
    {ok,Bytes}=ebi_mem:read(C,Offset,Length),
    Bytes.
"""
    elif kind in ("u8", "u32"):
        text = text.replace("-export_ebi(", "-export([demo/1]).\n-export_ebi(")
        args = "V,C" if kind == "u8" else "C,V"
        text += f"""
-spec demo({kind}()) -> {kind}().
demo(V) ->
    {{ok,C}}=heap:new(V),
    Next={fn}({args}),
    ebi_heap:take(Next).
"""
    text = text.replace("\n", f"\n-check({{{fn}/{arity}, [{', '.join(names)}]}}).\n", 1)
    source = work / f"{module}.ebi"
    source.write_text(text)
    sources = [source]
    if kind == "batch":
        driver = work / "driver.ebi"
        driver.write_text(DRIVER)
        sources.insert(0, driver)
    model = {"bytes": "write-v1", "offset": "write-at-v1"}.get(kind, "cell-replace-v1")
    manifest = work / "proof.memory"

    def select(name):
        line = next(i for i, s in enumerate(text.splitlines(), 1) if s.startswith(name + "("))
        op = next(i for i, s in enumerate(text.splitlines(), 1)
                  if i > line and s.startswith("    ok = ebi_"))
        manifest.write_text(f"{model} {module}:{name}/{arity} {op}:10\n")

    select(fn)
    return sources, model, select


def verify(kind, reviewed, level):
    module, fn, names, default = CASES_BY_KIND[kind]
    if kind == "offset" and level < 2:
        names = [names[level]]
    sources, model, select = prepare(kind, names)
    out = work / "out"
    out.mkdir()
    dest = out / sources[0].stem
    base = [*sources, "-o", out, f"-O{level}", "--link-runtime", archive, "--emit-llvm"]
    # Input proof coverage is mandatory even in a reviewed build.
    invoke(*base, error="E_TARGET_CAPABILITY", EBI_ROCQ="/no-proof-requested")
    assert not list(out.iterdir())
    proof = out / "audit" / "Storage.v"
    args = [*base, "--verify-memory", "proof.memory", "--emit-rocq", proof]
    if not reviewed:
        _, reason = invoke(*args, error="E_TARGET_CAPABILITY")
        assert "production runtime" in reason, reason
        assert not list(out.iterdir())
        return

    invoke(*args)
    image = dest.with_suffix(".so")
    link = dest.with_suffix(".link.json")
    abi = json.loads((out / f"{module}.abi.json").read_bytes())
    report = json.loads(link.read_bytes())
    if kind == "batch":
        check_batch(out, link, report)
    expected = f"{module}:{fn}/{3 if kind == 'offset' else 2}"
    row, = report["updates"]
    assert report["runtime_binding"] == "reviewed-v1" and report["future_loads"] == "unbound"
    assert report["runtime_sha256"] == digest(archive) and report["image_sha256"] == digest(image)
    assert report["link_inputs_sha256"] == abi["link_inputs_sha256"]
    assert re.fullmatch("[0-9a-f]{64}", report["reviewed_source_sha256"])
    assert "Release" in report["reviewed_profile"] and report["optimization"] == level
    assert row["function"] == expected and row["pending"] == []
    obj, = [item for item in abi["updates"] if item["function"] == expected]
    for prop in ("no_copy", "in_place"):
        assert row["requirements"][prop] == ("verified" if prop in names else "not requested")
        assert obj["requirements"][prop] == ("pending" if prop in names else "not requested")
    assert (row["old_payload_bytes_copied"] == 0) == ("no_copy" in names)
    assert bool(row["generation"]) == bool(row["storage_identity"]) == ("in_place" in names)
    assert row["native_allocations"] is None and row["gc_heap_words"] is None
    assert row["proof"]["model"] == model and row["proof"]["model_sha256"] == digest(proof)
    assert row["proof"]["value_id"] == row["write"]["value_id"] == obj["write"]["value_id"]
    assert row["failure"] == {"committed_bytes": 0, "drops_before_acceptance": 0,
                              "drops_after_acceptance": 1}
    assert row["new_data_bytes_written"] == {"record": 5, "u8": 1, "u32": 4, "batch": 4,
                                            "bytes": "byte_size(binary_input)",
                                            "offset": "byte_size(binary_input)"}[kind]
    # This load only exercises the ordinary public ABI. The report never
    # vouches for arbitrary future loads, and edited files are never opened.
    lib = c.CDLL(str(image), mode=os.RTLD_NOW | os.RTLD_LOCAL)
    if kind in ("bytes", "offset"):
        assert row["initialization"] == "written range only, preserving all other slots"
        assert "independent live buffer, including partial initialization" in row["preconditions"]
        assert ("unassigned resource table or unsuspended process on its owning system fiber"
                in row["preconditions"])
        if kind == "offset":
            assert row["write"] == obj["write"] and "offset" not in row["write"]
            assert row["write"]["offset_input"] == 2 and row["write"]["binary_input"] == 3
            assert row["proof"]["theorem"] == "ebi_memory_write_at"
            offset_host(lib)
        else:
            bytes_host(lib)
    elif kind == "batch":
        batch_host(lib)
    else:
        cell_host(lib, kind)
    # Each extended case above proves and executes an independent image.
    # Keep the additional negative proof and replay checks at the default levels.
    if level != default:
        return
    before = snapshot(out)
    if kind == "u8":
        select("swap32")
        _, detail = invoke(*args, error="E_TARGET_CAPABILITY")
        assert "this exact write" in detail, detail
        assert before == snapshot(out)
    if kind in ("bytes", "offset", "record", "batch"):
        output, _ = invoke(*args, "--verify-only")
        assert f"verified linked batch {dest.name}" in output
        assert before == snapshot(out)
    if kind in ("bytes", "offset", "record"):
        artifact = image if kind == "record" else link
        # Never modify a live mapping. Rename an independent file into place.
        replacement = work / "tampered"
        replacement.write_bytes(artifact.read_bytes() + b"\n")
        os.replace(replacement, artifact)
        changed = snapshot(out)
        invoke(*args, "--verify-only", error="E_LINK_ARTIFACT")
        assert changed == snapshot(out)


ebi, archive, review_header = [Path(p).resolve() for p in sys.argv[1:4]]
kind = sys.argv[4]
reviewed = "bool reviewedUpdates = true;" in review_header.read_text()
if not reviewed and kind not in ("bytes", "offset"):
    sys.exit(77)
matrix = reviewed and kind != "batch" and os.getenv("EBI_TEST_UPDATE_MATRIX") == "1"
levels = range(4) if matrix else [CASES_BY_KIND[kind][3]]
for level in levels:
    # A new directory also gives dlopen a distinct pathname for each image.
    with TemporaryDirectory(prefix=f"ebi-verified-{kind}-O{level}-") as directory:
        work = Path(directory)
        verify(kind, reviewed, level)
        print("PASS", kind, f"-O{level}",
              "sealed update claim" if reviewed else "unreviewed runtime rejected", flush=True)
