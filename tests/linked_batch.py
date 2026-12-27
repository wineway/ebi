"""TH4 and SU6: link, recheck and replace a whole native module batch."""
import ctypes as c
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

from linked_updates import (Binary, CASES, CTX, CellStats, FLAGS, Pair, Stats, U32, bind,
                            digest, elf_sections, functions_in, process, runtime_calls, snapshot)


DRIVER = """-module(driver).
-export([change/2, encode/0]).
-spec change(u32(),u32()) -> {u32(),u32()}.
change(First,Next) ->
    {ok,C} = ebi_heap:alloc(First),
    Old = ebi_heap:load(C),
    C := cell_updates:swap32(C,Next),
    {Old,ebi_heap:take(C)}.

-spec encode() -> binary().
encode() -> move_set:main().
"""
MODULES = ["cell_updates", "driver", "move_set"]


def invoke(*args, error=None, unchanged=None):
    if unchanged:
        before = snapshot(unchanged)
    p = subprocess.run(args, cwd=work, capture_output=True, text=True, timeout=90)
    if p.returncode != int(error is not None) or (error and error not in p.stderr):
        raise AssertionError((args, error, p.returncode, p.stderr[-1300:], p.stdout[-600:]))
    if unchanged:
        assert snapshot(unchanged) == before, args
    return p.stdout


def build(dest, *sources, level=2, flags=()):
    return (EBI, "build", *sources, "--link-runtime", RT, f"-O{level}", *flags, "-o", dest)


def check_report(dest, entry, modules, level):
    image, report = dest / f"{entry}.so", dest / f"{entry}.link.json"
    assert list(dest.glob("*.so")) == [image]
    assert list(dest.glob("*.link.json")) == [report]
    link = json.loads(report.read_text())
    assert link["schema"] == 2 and link["module"] == entry
    assert link["optimization"] == level and link["binding"] == "local"
    assert link["runtime_sha256"] == digest(RT) and link["image_sha256"] == digest(image)
    assert link["future_loads"] == "unbound" and link["cost"] is None
    assert [m["module"] for m in link["members"]] == modules
    inputs, public, required, total = set(), set(), set(), 0
    for i, m in enumerate(link["members"]):
        name = m["module"]
        obj = dest / f"{name}.o"
        code = obj.read_bytes()
        abi = json.loads((dest / f"{name}.abi.json").read_text())
        inputs.add(abi["link_inputs_sha256"])
        assert abi["linked_batch"] == {"entry": entry, "modules": modules,
                                       "link_sha256": digest(report)}
        assert m["object_sha256"] == digest(obj)
        assert m["section"] == (f".ebi.unit.{i}" if functions_in(code) else None)
        calls = list(runtime_calls(code))
        assert m["runtime_call_sites"] == len(calls)
        assert m["runtime_imports"] == sorted({fn for fn, _ in calls}) == sorted(abi["runtime_imports"])
        assert m["entries"] == sorted(e["symbol"] for e in abi["entries"]
                                      if e["visibility"] == "external")
        required.update(m["runtime_imports"])
        public.update(m["entries"])
        total += len(calls)
    assert len(inputs) == 1 and len(inputs.pop()) == 64
    assert link["runtime_call_sites"] == total > 0
    assert link["entries"] == sorted(public)
    assert link["runtime_imports"] == sorted(required)
    return link


def exercise(image):
    lib = c.CDLL(str(image), mode=os.RTLD_NOW | os.RTLD_LOCAL)
    assert not hasattr(lib, "ebi_12_cell_updates_swap32_2")
    change = bind(lib, "ebi_6_driver_change_2", c.POINTER(Pair), CTX, U32, U32)
    callers = [bind(lib, name, c.POINTER(Binary), CTX)
               for name in ("ebi_6_driver_encode_0", "ebi_8_move_set_main_0")]
    release = bind(lib, "ebi_rt_v1_release_binary", c.POINTER(Binary), result=None)
    for quota, cap in ((4, 4), (3, 4), (0, 4), (4, 0)):
        with process(lib, quota, cap) as ctx:
            # Use the same context across both public modules and both resource types.
            cells, stats = CellStats(), Stats()
            ok = min(quota, cap) >= 4
            for args in ((41, 42), (0, 0xffffffff)):
                out = Pair(8, 9)
                assert change(c.byref(out), ctx, *args) == (0 if ok else 3)
                assert (out.before, out.after) == (args if ok else (8, 9))
            assert bind(lib, "ebi_rt_v1_cell_stats", c.POINTER(CellStats), CTX)(c.byref(cells), ctx) == 0
            assert (cells.allocations, cells.loads, cells.stores, cells.takes) == (2 * ok,) * 4
            assert not (cells.frees or cells.drops or cells.exit_reclaims)
            buffers = min(quota, cap) >= 1
            for call in callers:
                out = Binary()
                assert call(c.byref(out), ctx) == (0 if buffers else 3)
                if buffers:
                    assert out.size == 1 and out.data[0] == 42
                    release(c.byref(out))
                assert not out.data and not out.size
            assert bind(lib, "ebi_rt_v1_stats", c.POINTER(Stats), CTX)(c.byref(stats), ctx) == 0
            assert (stats.freezes, stats.snapshots) == (2 * buffers,) * 2
            assert stats.allocations == 2 * (ok + buffers)


def matrix():
    for level in range(4):
        dest = work / f"linked-{level}"
        command = build(dest, "driver.ebi", level=level, flags=("--emit-interface", *FLAGS))
        invoke(*command)
        out = invoke(*command, "--verify-only", unchanged=dest)
        assert "verified linked batch driver" in out
        report = check_report(dest, "driver", MODULES, level)
        assert report["entries"] == ["ebi_6_driver_change_2", "ebi_6_driver_encode_0",
                                     "ebi_8_move_set_main_0"]
        exercise(dest / "driver.so")
        print(f"-O{level} checked shared runtime, public entries, updates and cleanup", flush=True)


def reject_edits():
    # Alter fresh copies only. The verifier must never execute submitted images.
    dest = shutil.copytree(work / "linked-2", work / "edited")
    probe = (PROBE, "driver.ebi", dest, "-O2", "--verify-link-code", RT)
    invoke(*probe, unchanged=dest)
    verify = (*build(dest, "driver.ebi", flags=("--emit-interface", *FLAGS)), "--verify-only")
    path = dest / "driver.so"
    image = path.read_bytes()
    sections = elf_sections(image)
    shoff, = struct.unpack_from("<Q", image, 40)
    stride, _, names = struct.unpack_from("<HHH", image, 58)
    strings = sections[names][4]
    functions = functions_in(image)
    store, drop = functions["ebi_rt_v1_cell_store"][0], functions["ebi_rt_v1_drop"][0]
    assert store != drop
    for i, module in enumerate(MODULES):
        # The same private swap32/2 survives in multiple objects. Follow each
        # object's own relocation, not the first symbol with a matching name.
        key = f".ebi.unit.{i}\0".encode()
        index, = (j for j, s in enumerate(sections) if image.startswith(key, strings + s[0]))
        flags, base, start, size = sections[index][2:6]
        calls = runtime_calls((dest / f"{module}.o").read_bytes())
        field = next(offset for name, offset in calls if name == "ebi_rt_v1_cell_store")
        after = base + field + 4
        assert 0 < field <= size - 4
        assert after + struct.unpack_from("<i", image, start + field)[0] == store
        edited = bytearray(image)
        struct.pack_into("<i", edited, start + field, drop - after)
        path.write_bytes(edited)
        invoke(*probe, error="E_LINK_ARTIFACT: wrong destination", unchanged=dest)
        edited = bytearray(image)
        struct.pack_into("<Q", edited, shoff + index * stride + 8, flags | 1)
        path.write_bytes(edited)
        invoke(*probe, error="E_LINK_ARTIFACT: invalid executable section", unchanged=dest)
    invoke(*verify, error="E_LINK_ARTIFACT", unchanged=dest)
    # Merging two section names must not make one copy stand in for another.
    edited = bytearray(image)
    first = image.index(b".ebi.unit.0\0", strings)
    edited[first + len(".ebi.unit.")] = ord("1")
    path.write_bytes(edited)
    invoke(*probe, error="E_LINK_ARTIFACT: ambiguous generated code section", unchanged=dest)
    path.write_bytes(image)
    for file in ("cell_updates.o", "cell_updates.abi.json", "move_set.layout.json", "driver.link.json"):
        path = dest / file
        original = path.read_bytes()
        path.write_bytes(original + b"\n")
        invoke(*verify, error="E_LINK_ARTIFACT", unchanged=dest)
        path.write_bytes(original)
    source = work / "cell_updates.ebi"
    original = source.read_bytes()
    source.write_bytes(original + b"\n%% No generated code change\n")
    invoke(*verify, error="E_LINK_ARTIFACT", unchanged=dest)
    source.write_bytes(original)
    invoke(*verify, unchanged=dest)


def publication():
    dest = shutil.copytree(work / "linked-2", work / "publish")
    marker = dest / "keep"
    marker.write_text("unrelated")
    # Request every companion so the ordinary stale-file checks alone could
    # not catch replacement of this secondary module.
    partial = EBI, "build", "move_set.ebi", *FLAGS, "-o", dest
    invoke(*partial, error="E_OUTPUT_COLLISION", unchanged=dest)
    abi = dest / "move_set.abi.json"
    saved = abi.read_bytes()
    abi.unlink()
    invoke(*partial, "--link-runtime", RT, error="E_OUTPUT_COLLISION", unchanged=dest)
    link = dest / "driver.link.json"
    report = link.read_bytes()
    link.unlink()
    invoke(*partial, error="E_OUTPUT_COLLISION", unchanged=dest)
    link.write_bytes(report)
    # A surviving ABI with neither a group nor its own link inventory cannot
    # be treated as an ordinary object even when all sources are present.
    broken = json.loads(saved)
    del broken["linked_batch"]
    abi.write_text(json.dumps(broken))
    invoke(*build(dest, "driver.ebi"), error="E_OUTPUT_COLLISION", unchanged=dest)
    abi.write_bytes(saved)
    # Failure in a later source must preserve every prior object and the image.
    (work / "stacked.ebi").write_text(
        "-module(stacked).\n-export([main/0]).\n"
        "-spec main() -> {ok,binary()} | {error,bounds}.\n"
        "main() -> B = stack:hint(ebi_mem:buffer(1)), ebi_mem:read(B,0,1).\n")
    invoke(*build(dest, "driver.ebi", "stacked.ebi"), error="E_LINK_UNSUPPORTED", unchanged=dest)
    command = build(dest, "move_set.ebi", "driver.ebi", level=3)
    invoke(*command)
    check_report(dest, "move_set", MODULES, 3)
    invoke(*command, "--verify-only", unchanged=dest)
    invoke(EBI, "build", "driver.ebi", "-o", dest)
    assert not list(dest.glob("*.so")) and not list(dest.glob("*.link.json"))
    for name in MODULES:
        abi = json.loads((dest / f"{name}.abi.json").read_text())
        assert "linked_batch" not in abi and "link_inputs_sha256" not in abi
    assert marker.read_text() == "unrelated"


def checked_interface():
    # Only the checked package supplies cell_owner. All its local definitions
    # can disappear after inlining, leaving an object with no executable code.
    provider = work / "provider"
    invoke(EBI, "check", CASES / "cell_owner.ebi", "--emit-interface", "-o", provider)
    shutil.copyfile(CASES / "client.ebi", work / "client.ebi")
    dest = work / "consumer"
    cmd = build(dest, "client.ebi", provider / "cell_owner.ebii", level=3)
    invoke(*cmd)
    invoke(*cmd, "--verify-only", unchanged=dest)
    report = check_report(dest, "client", ["cell_owner", "client"], 3)
    assert not report["members"][0]["entries"]
    lib = c.CDLL(str(dest / "client.so"), mode=os.RTLD_NOW | os.RTLD_LOCAL)
    main = bind(lib, "ebi_6_client_main_0", c.POINTER(Pair), CTX)
    with process(lib, 4, 4) as ctx:
        pair = Pair()
        assert main(c.byref(pair), ctx) == 0 and (pair.before, pair.after) == (41, 42)


def independent_sources():
    pure = work / "other.ebi"
    pure.write_text("-module(other).\n-export([main/0]).\n-spec main() -> u32().\nmain() -> 42.\n")
    dest = work / "independent"
    invoke(*build(dest, "move_set.ebi", pure))
    report = check_report(dest, "move_set", ["move_set", "other"], 2)
    assert "ebi_5_other_main_0" in report["entries"]
    # The entry need not itself be the module exporting the update consumer.
    invoke(*build(dest, pure, "move_set.ebi"))
    check_report(dest, "other", ["move_set", "other"], 2)
    lib = c.CDLL(str(dest / "other.so"), mode=os.RTLD_NOW | os.RTLD_LOCAL)
    main = bind(lib, "ebi_5_other_main_0", c.POINTER(U32), CTX)
    with process(lib, 0, 0) as ctx:
        out = U32()
        assert main(c.byref(out), ctx) == 0 and out.value == 42
    # A declared update with every call elided cannot qualify a whole batch.
    helper = (CASES / "record_replace.ebi").read_text().split("-spec demo(")[0]
    elided = work / "elided.ebi"
    elided.write_text(helper.replace("-module(record_replace).", "-module(elided).")
                      .replace("-export([demo/1]).", "")
                      .replace("ok = ebi_heap:store", "ebi_heap:store"))
    invoke(*build(dest, elided, pure), error="E_LINK_UNSUPPORTED", unchanged=dest)


if __name__ == "__main__":
    EBI, RT, PROBE = (Path(p).resolve() for p in sys.argv[1:])
    with TemporaryDirectory(prefix="ebi-link-batch-") as tmp:
        work = Path(tmp)
        for module in ("cell_updates", "move_set"):
            shutil.copyfile(CASES / f"{module}.ebi", work / f"{module}.ebi")
        (work / "driver.ebi").write_text(DRIVER)
        matrix()
        reject_edits()
        publication()
        checked_interface()
        independent_sources()
        print("Linked batch reports, bindings, replay, whole-batch retirement and interfaces verified")
