"""SU6. Exercise the extra native runtime checks without granting a contract."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

from linked_updates import CASES, elf_sections, functions_in, snapshot


def invoke(*args, error=None, **env):
    proc = subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=90,
                          env={**os.environ, **env})
    if proc.returncode != int(error is not None) or (error and error not in proc.stderr):
        raise AssertionError((args, error, proc.returncode, proc.stderr[-1200:]))


def check_static_edits(path, command):
    # All edits below stay in the static inspector. The loading probe has no
    # input image argument and always regenerates its own objects.
    original = path.read_bytes()
    sections = elf_sections(original)
    strings = sections[struct.unpack_from("<H", original, 62)[0]][4]

    def part(name):
        found, = (s for s in sections if original.startswith(name + b"\0", strings + s[0]))
        return found

    def entries(table):
        return range(table[4], table[4] + table[5], table[9])

    def reject(offset, message):
        data = bytearray(original)
        data[offset] ^= 1
        path.write_bytes(data)
        invoke(*command, error=message)
        assert path.read_bytes() == data

    functions = functions_in(original)
    for name in ("cell_store", "write", "drop"):
        _, start, _ = functions["ebi_rt_v1_" + name]
        reject(start, "changed runtime function")

    runtime = part(b".ebi.runtime")
    calls = part(b".rela.ebi.runtime")
    symbols = sections[calls[6]]
    for pos in entries(symbols):
        info, _, section, start, size = struct.unpack_from("<BBHQQ", original, pos + 4)
        if info == 2 and section == sections.index(runtime) and size:  # Local helper, STT_FUNC
            reject(runtime[4] + start - runtime[3], "changed runtime function")
            break
    else:
        raise AssertionError("no local runtime helper")
    destinations = {}
    for pos in entries(calls):
        address, info = struct.unpack_from("<QQ", original, pos)
        if info & 0xffffffff != 4:  # R_X86_64_PLT32
            continue
        index = symbols[4] + (info >> 32) * symbols[9]
        target = struct.unpack_from("<H", original, index + 6)[0]
        local = target != 0
        destinations.setdefault(local, runtime[4] + address - runtime[3])
    reject(destinations[True], "wrong local destination")
    reject(destinations[False], "E_RUNTIME_BINDING:")
    # Change the dynamic symbol attached to the original call's PLT slot
    # without touching any instruction or changing the dependency list.
    plt = part(b".plt")
    field = destinations[False]
    stub = field - runtime[4] + runtime[3] + 4 + struct.unpack_from("<i", original, field)[0]
    stub_offset = stub - plt[3] + plt[4]
    assert original[stub_offset:stub_offset + 2] == b"\xff\x25"
    slot = stub + 6 + struct.unpack_from("<i", original, stub_offset + 2)[0]
    slots = {struct.unpack_from("<Q", original, pos)[0]: pos for pos in entries(part(b".rela.plt"))}
    target = slots[slot] + 8
    other = next(pos + 8 for address, pos in slots.items() if address != slot)
    edited = bytearray(original)
    edited[target:target + 8] = original[other:other + 8]
    path.write_bytes(edited)
    invoke(*command, error="unexpected external destination")
    # Keep the root's spelling but change the address exported by the loader.
    table = part(b".dynsym")
    names = sections[table[6]][4]
    for pos in entries(table):
        key, = struct.unpack_from("<I", original, pos)
        if original.startswith(b"ebi_rt_v1_write\0", names + key):
            reject(pos + 8, "inconsistent runtime export")
            break
    else:
        raise AssertionError("no exported write implementation")
    for pos in entries(part(b".dynamic")):
        if struct.unpack_from("<Q", original, pos)[0] == 1:  # DT_NEEDED
            reject(pos + 8, "unexpected dynamic dependency")
            break
    else:
        raise AssertionError("no system dependencies")
    path.write_bytes(original)
    invoke(*command)


def exercise(module):
    source = CASES / f"{module}.ebi"
    dest = root / module
    dest.mkdir()
    for level in range(4):
        args = (PROBE, source, dest, f"-O{level}")
        checked = (*args, "--verify-runtime-binding", RT)
        static = (*args, "--verify-runtime-code", RT)
        invoke(*checked)
        assert {p.name for p in dest.iterdir()} == {"runtime-audit.elf"}
        invoke(*static)
    before = snapshot(dest)
    invoke(*checked)
    assert snapshot(dest) == before
    invoke(*checked, error="E_RUNTIME_BINDING:", LD_LIBRARY_PATH=str(root))
    assert snapshot(dest) == before
    check_static_edits(dest / "runtime-audit.elf", static)
    assert snapshot(dest) == before
    # The ordinary command never grants a reviewed implementation by default.
    normal = root / f"{module}-ordinary"
    invoke(EBI, "build", source, "--link-runtime", RT, "-o", normal)
    report = json.loads((normal / f"{module}.link.json").read_text())
    assert "runtime_binding" not in report
    print(module, "checked runtime code, local and external calls, loader and isolation", flush=True)


if __name__ == "__main__":
    EBI, RT, PROBE = (Path(p).resolve() for p in sys.argv[1:])
    with TemporaryDirectory(prefix="ebi-runtime-binding-") as tmp:
        root = Path(tmp)
        exercise("record_replace")
        exercise("move_set")
