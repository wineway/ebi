"""H17, U16 and U17: verify and exercise the published production shared image."""
import ctypes as c
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


CASES = Path(__file__).resolve().parent / "heap_updates"
FLAGS = ("--emit-asm", "--emit-llvm", "--layout-report", "--allocation-report", "--opt-report")
MODULES = {
    "typed_counter": ({"ebi_13_typed_counter_main_0", "ebi_13_typed_counter_swap_2"},
                      {"cell_alloc", "cell_load", "cell_store", "cell_take", "drop"}),
    "move_set": ({"ebi_8_move_set_main_0"}, {"alloc", "write", "freeze", "drop"}),
}
U32, U64, CTX = c.c_uint32, c.c_uint64, c.c_void_p


class Binary(c.Structure):
    _fields_ = [("data", c.POINTER(c.c_uint8)), ("size", U64)]


class Pair(c.Structure):
    _fields_ = [("before", U32), ("after", U32)]


class Stats(c.Structure):
    _fields_ = [(name, U64) for name in (
        "quota charged_bytes live_handles active_bytes active_blocks allocations releases "
        "zeroed_bytes copied_bytes chunks snapshots explicit_frees implicit_drops freezes "
        "arena_closes exit_reclaims").split()]


class CellStats(c.Structure):
    _fields_ = [(name, U64) for name in
                "allocations loads stores takes frees drops exit_reclaims".split()]


def bind(lib, name, *args, result=c.c_int32):
    fn = getattr(lib, name)
    fn.argtypes, fn.restype = args, result
    return fn


@contextmanager
def process(lib, quota, cap):
    handle = CTX()
    create = bind(lib, "ebi_rt_v1_context_create", c.POINTER(CTX), U32, U64, U64)
    destroy = bind(lib, "ebi_rt_v1_context_destroy", CTX, result=None)
    # Wrong ABI must not allocate or publish a context.
    assert create(c.byref(handle), 2, quota, cap) == 8 and not handle
    assert create(c.byref(handle), 1, quota, cap) == 0 and handle
    try:
        yield handle
        stats = Stats()
        read = bind(lib, "ebi_rt_v1_stats", c.POINTER(Stats), CTX)
        assert read(c.byref(stats), handle) == 0
        assert stats.quota == quota and stats.allocations == stats.releases
        assert not (stats.live_handles or stats.charged_bytes or stats.active_blocks
                    or stats.active_bytes or stats.exit_reclaims)
    finally:
        destroy(handle)


def run_cells(lib, atoms):
    main = bind(lib, "ebi_13_typed_counter_main_0", c.POINTER(Pair), CTX)
    swap = bind(lib, "ebi_13_typed_counter_swap_2", c.POINTER(Pair), CTX, U32, U32)
    read = bind(lib, "ebi_rt_v1_cell_stats", c.POINTER(CellStats), CTX)
    for quota, cap, code in [(4, 4, 0), (3, 4, atoms["enomem"]), (3, 3, atoms["system_limit"])]:
        with process(lib, quota, cap) as ctx:
            calls = [(), (41, 42), (0, 0xffffffff), (0xffffffff, 0), (42, 42)]
            for args in calls:
                out = Pair(8, 9)
                call = swap if args else main
                assert call(c.byref(out), ctx, *args) == code
                assert (out.before, out.after) == ((8, 9) if code else args or (41, 42))
            n = 0 if code else len(calls)
            stats = CellStats()
            assert read(c.byref(stats), ctx) == 0
            assert (stats.allocations, stats.loads, stats.stores, stats.takes) == (n,) * 4
            assert not (stats.frees or stats.drops or stats.exit_reclaims)


def run_buffer(lib):
    # set/2 is internal. Only main/0 has a public calling convention.
    assert not hasattr(lib, "ebi_8_move_set_set_2")
    main = bind(lib, "ebi_8_move_set_main_0", c.POINTER(Binary), CTX)
    release = bind(lib, "ebi_rt_v1_release_binary", c.POINTER(Binary), result=None)
    for quota, cap, expected in [(1, 1, 0), (0, 1, 3), (1, 0, 3)]:
        out = Binary()
        with process(lib, quota, cap) as ctx:
            assert main(c.byref(out), ctx) == expected  # 3 is the checked badmatch exit.
            stats = Stats()
            assert bind(lib, "ebi_rt_v1_stats", c.POINTER(Stats), CTX)(c.byref(stats), ctx) == 0
            n = 0 if expected else 1
            assert (stats.allocations, stats.freezes, stats.snapshots) == (n, n, n)
            assert stats.copied_bytes == 3 * n
        if expected:
            assert not out.data and not out.size
        else:
            # The returned binary survives destruction of its producing context.
            assert out.size == 1 and out.data[0] == 42
            release(c.byref(out))
            assert not out.data and not out.size


def exercise(image, name, abi):
    # The negative tests operate on separate copies. Never load an edited image.
    lib = c.CDLL(str(image), mode=os.RTLD_NOW | os.RTLD_LOCAL)
    assert bind(lib, "ebi_rt_abi_version", result=U32)() == 1
    assert not hasattr(lib, "ebi_rt_test_fail_next")
    if name == "typed_counter":
        run_cells(lib, abi["atoms"])
    else:
        run_buffer(lib)


def invoke(*args, error=None):
    p = subprocess.run(args, cwd=work, capture_output=True, text=True, timeout=90)
    if p.returncode != int(error is not None) or (error and error not in p.stderr):
        raise AssertionError((args, error, p.returncode, p.stderr[-1300:], p.stdout[-600:]))
    return p.stderr if error else p.stdout.strip()


def snapshot(folder):
    return {p.relative_to(folder): ("link", os.readlink(p)) if p.is_symlink() else p.read_bytes()
            for p in folder.rglob("*") if p.is_symlink() or p.is_file()}


def refuse(folder, *args, error="E_OUTPUT_COLLISION"):
    before = snapshot(folder)
    msg = invoke(*args, error=error)
    assert snapshot(folder) == before, args
    return msg


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check_report(folder, name, level):
    abi = json.loads((folder / f"{name}.abi.json").read_text())
    obj = folder / f"{name}.o"
    calls = list(runtime_calls(obj.read_bytes()))
    image = folder / f"{name}.so"
    path = folder / f"{name}.link.json"
    report = json.loads(path.read_text())
    assert abi["companion_sha256"][".link.json"] == digest(path)
    assert abi["companion_sha256"][".so"] == digest(image)
    public, imports = MODULES[name]
    entries = sorted(e["symbol"] for e in abi["entries"] if e["visibility"] == "external")
    assert entries == sorted(public)
    assert sorted(abi["runtime_imports"]) == sorted("ebi_rt_v1_" + n for n in imports)
    assert {callee for callee, _ in calls} == set(abi["runtime_imports"])
    assert image.read_bytes()[:4] == b"\x7fELF"
    assert report == {
        "schema": 1, "module": name, "target": "x86_64-unknown-linux-gnu",
        "stage": "linked ELF", "runtime_abi": 1, "optimization": level,
        "object_sha256": digest(obj), "runtime_sha256": digest(RT),
        "image_sha256": digest(image), "entries": entries,
        "runtime_imports": sorted(abi["runtime_imports"]), "runtime_call_sites": len(calls),
        "binding": "local",
        "load": "sealed image checked before publication", "cost": None, "future_loads": "unbound",
    }, report
    exercise(image, name, abi)


def matrix():
    # The archive is bound by content, independent of its name and location.
    copied = work / "production runtime.a"
    shutil.copyfile(RT, copied)
    for level in range(4):
        opt = f"-O{level}"
        for name in MODULES:
            source = work / f"{name}.ebi"
            native = work / f"{name}-llvm{opt}"
            default = work / f"{name}-default{opt}"
            for dest, archive, options in ((native, RT, ["--backend", "llvm"]), (default, copied, [])):
                invoke(EBI, "build", source, *options, opt, "--link-runtime", archive,
                       "-o", dest, "--emit-interface", *FLAGS)
                assert (dest / f"{name}.ebii").is_file()
                invoke(PROBE, source, dest, opt, "--verify-linked", RT)
                check_report(dest, name, level)
            assert snapshot(native) == snapshot(default), f"{name}: default and explicit output differ"
            verify_link_code(native, name, opt)
        print(opt, "linked default and explicit LLVM, verified reports, resource ABI and cleanup", flush=True)


def elf_sections(image):
    shoff, = struct.unpack_from("<Q", image, 40)
    stride, count = struct.unpack_from("<HH", image, 58)
    return [struct.unpack_from("<IIQQQQIIQQ", image, shoff + i * stride) for i in range(count)]


def runtime_calls(obj):
    # Count every runtime reference in executable sections, including repeated drops.
    sections = elf_sections(obj)
    for _, kind, _, _, start, size, link, target, _, step in sections:
        if kind != 4 or not sections[target][2] & 4:  # SHT_RELA and SHF_EXECINSTR
            continue
        symbols = sections[link]
        strings = sections[symbols[6]][4]
        for pos in range(start, start + size, step):
            offset, info, addend = struct.unpack_from("<QQq", obj, pos)
            key, = struct.unpack_from("<I", obj, symbols[4] + (info >> 32) * symbols[9])
            key += strings
            if obj.startswith(b"ebi_rt_", key):
                assert info & 0xffffffff in (2, 4) and addend == -4  # PC32 or PLT32
                yield obj[key:obj.index(b"\0", key)].decode(), offset


def functions_in(image):
    # Use ELF64 .symtab since set/2 is local. File offsets need not equal virtual addresses.
    sections = elf_sections(image)
    functions = {}
    for _, kind, _, _, start, size, link, _, _, step in sections:
        if kind != 2:  # SHT_SYMTAB
            continue
        strings = sections[link][4]
        for pos in range(start, start + size, step):
            key, info, _, index, addr, length = struct.unpack_from("<IBBHQQ", image, pos)
            if not index or info & 15 != 2:  # STT_FUNC
                continue
            key += strings
            if image.startswith(b"ebi_", key):
                name = image[key:image.index(b"\0", key)].decode()
                base, offset = sections[index][3:5]
                functions[name] = addr, offset + addr - base, length
    return functions


def verify_link_code(native, name, opt):
    # Only the object and image participate. Never load the modified copies.
    folder = work / f"{name}-code{opt}"
    folder.mkdir()
    for suffix in (".o", ".so"):
        shutil.copyfile(native / (name + suffix), folder / (name + suffix))
    cmd = (PROBE, work / f"{name}.ebi", folder, opt, "--verify-link-code")
    invoke(*cmd)
    path = folder / f"{name}.so"
    image = path.read_bytes()
    obj = (folder / f"{name}.o").read_bytes()
    functions = functions_in(image)
    if name == "move_set":
        caller, callee = "ebi_8_move_set_set_2", "ebi_rt_v1_write"
    else:
        caller, callee = "ebi_13_typed_counter_swap_2", "ebi_rt_v1_cell_store"
    addr, start, size = functions[caller]
    target, drop = functions[callee][0], functions["ebi_rt_v1_drop"][0]
    assert target != drop
    # Follow the object's unique relocation to the linked E8 rel32 displacement.
    field, = (offset for symbol, offset in runtime_calls(obj) if symbol == callee)
    field -= functions_in(obj)[caller][0]
    assert 1 < field <= size - 4 and image[start + field - 1] == 0xe8
    after = addr + field + 4
    assert after + struct.unpack_from("<i", image, start + field)[0] == target
    edited = bytearray(image)
    struct.pack_into("<i", edited, start + field, drop - after)
    path.write_bytes(edited)
    refuse(folder, *cmd, error="E_LINK_ARTIFACT: wrong destination")
    # Restore the call and independently replace the first instruction byte with a NOP.
    edited = bytearray(image)
    assert edited[start] != 0x90
    edited[start] = 0x90
    path.write_bytes(edited)
    refuse(folder, *cmd, error="E_LINK_ARTIFACT: changed instructions")


def verify_linked():
    for name in MODULES:
        copied = shutil.copytree(work / f"{name}-llvm-O2", work / f"{name}-verify")
        cmd = (PROBE, work / f"{name}.ebi", copied, "-O2", "--verify-linked")
        refuse(copied, *cmd, FAULTS, error="E_RUNTIME_BINDING")
        image = copied / f"{name}.so"
        report = copied / f"{name}.link.json"
        for path in (image, report):
            saved = path.read_bytes()
            path.unlink()
            refuse(copied, *cmd, RT, error="E_LINK_ARTIFACT")
            # Identical bytes via a symlink are not a published regular file.
            path.symlink_to(work / f"{name}-llvm-O2" / path.name)
            refuse(copied, *cmd, RT, error="E_LINK_ARTIFACT")
            path.unlink()
            replacement = work / f"{name}-llvm-O0" / path.name
            assert replacement.read_bytes() != saved
            shutil.copyfile(replacement, path)
            refuse(copied, *cmd, RT, error="E_LINK_ARTIFACT")
            path.write_bytes(saved)
        # Change the image while updating every digest claimed by this batch.
        # An independently reproduced image must still disagree.
        image.write_bytes(image.read_bytes() + b"extra")
        link = json.loads(report.read_text())
        link["image_sha256"] = digest(image)
        report.write_text(json.dumps(link, indent=2, sort_keys=True) + "\n")
        path = copied / f"{name}.abi.json"
        abi = json.loads(path.read_text())
        abi["companion_sha256"].update({".so": digest(image), ".link.json": digest(report)})
        path.write_text(json.dumps(abi, indent=2, sort_keys=True) + "\n")
        refuse(copied, *cmd, RT, error="E_LINK_ARTIFACT")


def unsupported():
    pure = work / "other.ebi"
    pure.write_text("-module(other).\n-export([main/0]).\n"
                    "-spec main() -> u32().\nmain() -> 42.\n")
    source = work / "move_set.ebi"
    stacked = work / "stacked.ebi"
    text = source.read_text().replace("-module(move_set).", "-module(stacked).")
    stacked.write_text(text.replace("[main/0]", "[main/0,extra/0]") +
                       "\n-spec extra() -> {ok,binary()} | {error,bounds}.\n"
                       "extra() -> B = stack:hint(ebi_mem:buffer(1)), ebi_mem:read(B,0,1).\n")
    # Direct whole-record replacement now has a retained body for inspection.
    # With neither a caller nor the exact 'ok' match the store can be elided.
    elided = work / "elided.ebi"
    helper = (CASES / "record_replace.ebi").read_text().split("-spec demo(")[0]
    elided.write_text(helper.replace("-module(record_replace).", "-module(elided).")
                      .replace("-export([demo/1]).", ""))
    dest = work / "retained"
    invoke(EBI, "build", elided, "-O2", "-o", dest, "--link-runtime", RT)
    abi = json.loads((dest / "elided.abi.json").read_text())
    update, = abi["updates"]
    assert update["write"]["record_input"] == 2 and update["write"]["layout_bytes"] == 8
    assert "ebi_rt_v1_cell_store" in abi["runtime_imports"]
    elided.write_text(elided.read_text().replace("ok = ebi_heap:store", "ebi_heap:store"))
    for i, args in enumerate(((source, "--cpu", "native"), (pure,), (stacked,),
                              (elided, "-O2"))):
        dest = work / f"unsupported-{i}"
        cmd = (EBI, "build", *args, "--backend", "llvm", "-o", dest)
        invoke(*cmd)
        refuse(dest, *cmd, "--link-runtime", RT, error="E_LINK_UNSUPPORTED")


def publication():
    source = work / "move_set.ebi"
    original = source.read_text()
    wrong = work / "wrong.a"
    wrong.write_bytes(b"not a production archive")
    changed = work / RT.name
    data = bytearray(RT.read_bytes())
    data[-1] ^= 1
    changed.write_bytes(data)
    for level in ("-O0", "-O3"):
        dest = work / f"publish{level}"
        cmd = (EBI, "build", source, "--backend", "llvm", level, "-o", dest, "--emit-interface")
        linked = (*cmd, "--link-runtime")
        # A runtime archive is an input, even if it has an output filename.
        dest.mkdir(parents=True)
        collision = dest / "move_set.so"
        shutil.copyfile(RT, collision)
        refuse(dest, *linked, collision)
        collision.unlink()
        model = dest / "model.v"
        shutil.copyfile(RT, model)
        refuse(dest, *linked, model, "--emit-rocq", model)
        invoke(*linked, RT)
        for archive in (wrong, changed, FAULTS, work / "missing.a"):
            refuse(dest, *linked, archive, error="E_RUNTIME_BINDING")
        for attr in ("in_place", "no_copy"):
            source.write_text(original.replace("\n", "\n-check({set/2, [" + attr + "]}).\n", 1))
            assert attr in refuse(dest, *linked, RT, error="E_TARGET_CAPABILITY:")
        source.write_text(original)
        # An incomplete batch must not leave a stale shared image.
        abi = dest / "move_set.abi.json"
        inventory = abi.read_bytes()
        abi.unlink()
        refuse(dest, *cmd)
        abi.write_bytes(inventory)
        # Rebuilding without linking retires only unchanged companions.
        for suffix in (".so", ".link.json"):
            path = dest / ("move_set" + suffix)
            saved = path.read_bytes()
            path.write_bytes(saved + b"\n")
            refuse(dest, *cmd)
            path.write_bytes(saved)
            (dest / ("other" + suffix)).write_bytes(b"unrelated")
        invoke(*cmd)
        for suffix in (".so", ".link.json"):
            assert not (dest / ("move_set" + suffix)).exists()
            assert (dest / ("other" + suffix)).read_bytes() == b"unrelated"
        assert (dest / "move_set.o").is_file() and (dest / "move_set.ebii").is_file()
        abi = json.loads((dest / "move_set.abi.json").read_text())
        assert not ({".so", ".link.json"} & abi["companion_sha256"].keys())


if __name__ == "__main__":
    EBI, PROBE, RT, FAULTS = (Path(p).resolve() for p in sys.argv[1:])
    with TemporaryDirectory(prefix="ebi-link-") as tmp:
        work = Path(tmp)
        for module in MODULES:
            shutil.copyfile(CASES / f"{module}.ebi", work / f"{module}.ebi")
        matrix()
        verify_linked()
        unsupported()
        publication()
        print("Linked artifacts, runtime binding, publication and retirement verified")
