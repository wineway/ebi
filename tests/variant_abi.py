"""VM08. Check the private variant ABI on both sides of real native calls."""

import ctypes as c
import json
from pathlib import Path
import re
import subprocess
import sys
from types import SimpleNamespace

from variant_local import machine_code


EBI, CXX, OBJDUMP = (Path(p).absolute() for p in sys.argv[1:])
SOURCE = Path(__file__).resolve().parent / "variants"
WORK = EBI.parent / "variant-abi-evidence"
WORK.mkdir(exist_ok=True)
MODULE = "abi_roundtrip"
I32S = (-2**31, -1, 0, 1, 2**31 - 1)
BYTE, SHORT, INT, LONG = c.c_uint8, c.c_uint16, c.c_int32, c.c_int64
TARGET = "x86_64-unknown-linux-gnu"
TOOLS = SimpleNamespace(objdump=OBJDUMP)


def run(*args, error=None):
    result = subprocess.run(list(map(str, args)), cwd=WORK, text=True, capture_output=True,
                            timeout=90)
    if (result.returncode != int(error is not None) or (error and error not in result.stderr)
            or "Sanitizer" in result.stderr or "runtime error:" in result.stderr):
        raise AssertionError((args, result.returncode, result.stdout[:1000], result.stderr[:2000]))
    return result.stderr if error else result.stdout


def build(module, directory, level, flags):
    dump = run(EBI, "build", SOURCE / (module + ".ebi"), "-o", directory, f"-O{level}",
               "--emit-llvm", "--emit-asm", "--layout-report", "--opt-report",
               "--allocation-report", "--dump-core", "--dump-runtime", *flags)
    core, marker, runtime = dump.partition("runtime-core entry=")
    assert core and marker and runtime.startswith(module)
    (directory / "typed.core").write_text(core)
    (directory / "runtime.core").write_text(marker + runtime)
    report = json.loads((directory / (module + ".abi.json")).read_text())
    layout = json.loads((directory / (module + ".layout.json")).read_text())
    assert report["entries"] == layout["entries"]
    assert report["optimization"] == level and not report["resource_context"]
    assert report["target"] == TARGET
    assert report["variant_options"] == {
        "layout": True, "inline": "--no-inline" not in flags,
        "normalize": "--no-monad-normalization" not in flags,
    }
    entries = {item["function"].split(":")[1].split("/")[0]: item for item in report["entries"]}
    obj = directory / (module + ".o")
    so = directory / "host.so"
    run(CXX, "-shared", "-Wl,--no-undefined", obj, "-o", so)
    assert report["object_bytes"] == obj.stat().st_size
    return entries, c.CDLL(str(so)), report["variant_costs"]


def function(lib, name, result, *args):
    call = getattr(lib, name)
    call.restype = c.c_uint32
    call.argtypes = [c.POINTER(result), *args]

    def invoke(*values):
        out = result()
        status = call(c.byref(out), *values)
        assert status == 0, (name, values, status)
        return out.value

    return invoke


def exercise(entries, lib):
    def entry(name, *signature):
        item = entries[name]
        assert item["visibility"] == "external" and not item["tagged"]
        assert item["payload"]["passing"] == "caller-owned result slot"
        assert all(arg["passing"] == "scalar" for arg in item["parameters"])
        return function(lib, item["symbol"], *signature)

    single = entry("single", INT, INT)
    plain = entry("plain", INT, INT)
    option = entry("option", INT, BYTE, INT, INT)
    renamed = entry("renamed", INT, BYTE, INT, INT)
    many = entry("many", LONG, BYTE, BYTE, INT)
    heads = entry("heads", SHORT, BYTE, BYTE)
    full = entry("full", SHORT, BYTE, BYTE)
    reverse = entry("reverse", SHORT, BYTE, BYTE)
    nonzero = [entry(name, SHORT, BYTE, BYTE) for name in ("narrow", "flip", "widen", "disjoint")]
    atoms = entry("atoms", BYTE, BYTE)
    local_atoms = entry("local_atoms", BYTE, BYTE)
    subset = entry("subset", LONG, BYTE)
    mixed = entry("mixed", BYTE, BYTE, INT, c.c_double, INT, c.c_double)
    for i in I32S:
        assert single(i) == plain(i) == i
        for f in (-3.125, 0.0, 1.5, 2.0**400):
            assert not mixed(0, i, f, i, f)
            assert mixed(1, i, f, i, f) and not mixed(1, i, f, ~i, f)
            assert mixed(2, i, f, i, f) and not mixed(2, i, f, i, -1.0)
        for flag in (0, 1, 2, 3, 255):
            for j in I32S:
                assert option(flag, i, j) == renamed(flag, i, j) == (i if flag else j)
            for byte in (0, 1, 127, 255):
                left = i * 1024 + byte * 2
                expected = {0: -1, 1: -2, 2: left, 3: byte - 512}.get(flag, left + 1)
                assert many(flag, byte, i) == expected
    for byte in range(256):
        assert atoms(byte) == local_atoms(byte) == min(byte, 2)
        assert subset(byte) == (-2 if byte else -1)
        assert full(0, byte) == 256 and full(1, byte) == byte
        assert reverse(0, byte) == 256 and reverse(1, byte) == byte
        assert heads(0, byte) == 256 and heads(1, byte) == 257 and heads(2, byte) == byte
        if byte:
            for read in nonzero:
                assert read(0, byte) == 256 and read(1, byte) == byte

    # Validate the exported range even when the producer would ignore its input.
    for flag in (0, 1):
        out = SHORT(1234)
        assert getattr(lib, entries["narrow"]["symbol"])(c.byref(out), flag, 0) == 2
        assert out.value == 1234


def check_layouts(entries):
    expected = {
        "single": ("direct", 4, 4, 0),
        "option": ("tagged", 8, 4, 8),
        "renamed": ("tagged", 8, 4, 8),
        "full": ("tagged", 2, 1, 8),
        "narrow": ("zero-reserved", 1, 1, 0),
        "flip": ("zero-reserved", 1, 1, 0),
        "disjoint": ("tagged", 2, 1, 8),
        "many": ("tagged", 8, 4, 8),
        "heads": ("tagged", 2, 1, 8),
        "atoms": ("tagged", 1, 1, 8),
        "mixed": ("tagged", 16, 8, 8),
    }
    for name, physical in expected.items():
        make, take = entries["make_" + name], entries["take_" + name]
        assert make["visibility"] == take["visibility"] == "internal"
        assert not make["tagged"] and not take["tagged"]
        result, parameter = make["payload"], take["parameters"][0]
        assert result["passing"] == "caller-owned result slot"
        assert parameter == dict(result, passing="private value"), name
        assert tuple(result[key] for key in ("encoding", "bytes", "alignment", "tag_bits")) \
            == physical, (name, result)
    many = entries["make_many"]["payload"]
    assert many["tag_offset"] == 5
    assert {a["tag"]: a["offsets"] for a in many["alternatives"]} == {
        "absent": [], "closed": [], "left": [4, 0], "right": [0, 4], "retry": [0],
    }
    heads = entries["make_heads"]["payload"]["alternatives"]
    assert {(a["tuple"], len(a["fields"])) for a in heads} == {(False, 0), (True, 0), (True, 1)}
    assert all(a["tag"] == "data" for a in heads)
    for name, index, tag in (("narrow", 0, "none"), ("flip", 1, "missing")):
        layout = entries["make_" + name]["payload"]
        assert layout["zero_alternative"] == index and layout["alternatives"][index]["tag"] == tag
    reverse = entries["take_reverse"]["parameters"][0]
    assert reverse["alternatives"] == entries["make_full"]["payload"]["alternatives"][::-1]


def probe_bytes(directory, entries, before):
    # Give each private codec a test adapter in a separate IR
    # copy. This observes raw bytes even if two inverse mistakes cancel out
    # when the real object calls its own producer and consumer.
    wrappers = []
    for name, physical in (("narrow", "i8"), ("full", "{ i8, i8 }")):
        make, take = (entries[prefix + name]["symbol"] for prefix in ("make_", "take_"))
        wrappers.append(f"""
define i32 @encode_{name}(ptr %out, i8 %flag, i8 %byte) {{
  %s = call i32 @{make}(ptr %out, i8 %flag, i8 %byte)
  ret i32 %s
}}
define i32 @decode_{name}(ptr %out, ptr %in) {{
  %raw = load {physical}, ptr %in, align 1
  %s = call i32 @{take}(ptr %out, {physical} %raw)
  ret i32 %s
}}
""")
    ir, so = directory / "probes.ll", directory / "probes.so"
    ir.write_text(before + "".join(wrappers))
    run(CXX, "-target", TARGET, "-x", "ir", "-O0", "-fPIC", "-shared",
        "-Wl,--no-undefined", ir, "-o", so)
    lib = c.CDLL(str(so))
    full = entries["make_full"]["payload"]
    assert full["tag_offset"] == 1
    tags = {alt["tag"]: i for i, alt in enumerate(full["alternatives"])}
    assert set(tags) == {"none", "ok"}
    for name, size in (("narrow", 1), ("full", 2)):
        raw = BYTE * size
        emit = getattr(lib, "encode_" + name)
        emit.argtypes = [c.c_void_p, BYTE, BYTE]
        emit.restype = c.c_uint32

        def encode(flag, byte):
            # Check the actual extent of the private producer's store.
            storage = (BYTE * 24)(*([0xA5] * 24))
            assert emit(c.byref(storage, 8), flag, byte) == 0
            assert storage[:8] + storage[8 + size:] == [0xA5] * (24 - size)
            return bytes(storage[8:8 + size])

        decode = function(lib, "decode_" + name, SHORT, c.POINTER(raw))
        empty = raw(0) if size == 1 else raw(0, tags["none"])
        assert encode(0, 255) == bytes(empty) and decode(empty) == 256
        seen = {bytes(empty)}
        for i in range(1 if size == 1 else 0, 256):
            expected = raw(i) if size == 1 else raw(i, tags["ok"])
            assert encode(1, i) == bytes(expected) and decode(expected) == i
            seen.add(bytes(expected))
        assert len(seen) == (256 if size == 1 else 257)


def total(machine, *symbols):
    return {op: sum(machine[key]["machine"][op] for key in symbols)
            for op in machine[symbols[0]]["machine"]}


def direct_option(directory, level):
    """Measure an independent flag/payload implementation with the same ABI."""
    ref = directory / "reference"
    ref.mkdir(exist_ok=True)
    obj, so = ref / "direct.o", ref / "direct.so"
    run(CXX, "-target", TARGET, "-c", f"-O{level}", "-fPIC", SOURCE / "abi_direct.ll", "-o", obj)
    run(CXX, "-shared", "-Wl,--no-undefined", obj, "-o", so)
    direct = function(c.CDLL(str(so)), "direct_option", INT, BYTE, INT, INT)
    for flag in (0, 1, 2, 255):
        for i in I32S:
            for j in I32S:
                assert direct(flag, i, j) == (i if flag else j)
    return total(machine_code(TOOLS, obj), "direct_option", "direct_make", "direct_take")


def check_calls(directory, entries, costs, level):
    assert costs["packs"] > 0 and costs["unpacks"] > 0
    obj = directory / (MODULE + ".o")
    machine = machine_code(TOOLS, obj)
    asm = obj.with_suffix(".disasm").read_text()
    before = (directory / (MODULE + ".before.ll")).read_text()
    after = (directory / (MODULE + ".ll")).read_text()
    probe_bytes(directory, entries, before)
    functions = dict(re.findall(r"^define [^@\n]*@(\w+)\([^\n]*\n(.*?)^\}", after, re.M | re.S))
    bodies = dict(re.findall(r"^[\da-f]+ <(\w+)>:\n(.*?)(?=^[\da-f]+ <|\Z)", asm, re.M | re.S))
    evidence, counts = {}, {}
    for name in ("single", "plain", "option", "renamed", "full", "narrow", "flip", "disjoint",
                 "reverse", "widen", "many", "heads", "atoms", "mixed"):
        outer = entries[name]["symbol"]
        make = entries["make_" + {"reverse": "full", "widen": "narrow"}.get(name, name)]["symbol"]
        take = entries["take_" + ("full" if name == "widen" else name)]["symbol"]
        for symbol in (make, take):
            assert "@" + symbol + "(" in functions[outer], (outer, symbol)
            assert re.search(rf"\b(?:callq?|jmpq?)\s+.*<{symbol}>", bodies[outer]), bodies[outer]
        ir = "".join(functions[k] for k in (outer, make, take))
        assert not re.search(r"@(?:malloc|calloc|realloc|ebi_rt_|llvm\.memcpy)", ir)
        ops = re.findall(r"^\s*(?:%[^=\n]+=\s*)?(?:\w*tail )?(\w+)\b", ir, re.M)
        evidence[name] = {op: ops.count(op) for op in (
            "call", "br", "switch", "load", "store", "alloca", "select",
            "zext", "sext", "trunc", "insertvalue", "extractvalue",
        )}
        counts[name] = total(machine, outer, make, take)
        assert counts[name]["allocations"] == 0
    if level >= 2:
        assert evidence["option"] == evidence["renamed"]
        assert evidence["single"] == evidence["plain"]
        assert counts["option"] == counts["renamed"]
        assert counts["single"] == counts["plain"]
        counts["direct_option"] = direct_option(directory, level)
        for op, limit in counts["direct_option"].items():
            assert counts["option"][op] <= limit, (op, counts["option"], counts["direct_option"])
    facts = {"object_bytes": obj.stat().st_size, "variant_costs": costs,
             "private_entries": sum(e["visibility"] == "internal" for e in entries.values()),
             "optimized_ir_counts": evidence, "machine_counts": counts}
    (directory / "costs.json").write_text(json.dumps(facts, indent=2) + "\n")


def check_record():
    entries, lib, _ = build("abi_record", WORK / "record", 2, ["--no-inline"])

    class Packet(c.Structure):
        _fields_ = [("small", BYTE), ("wide", INT)]

    for item in entries.values():
        param = item["parameters"][0]
        assert param["passing"] == "pointer" and param["offsets"] == [0, 4]
        assert param["bytes"] == c.sizeof(Packet) and param["alignment"] == c.alignment(Packet)
        assert "encoding" not in param
    read = function(lib, entries["read"]["symbol"], LONG, c.POINTER(Packet))
    assert read(Packet(255, -1024)) == -769


def check_public(level):
    class Option(c.Structure):
        _fields_ = [("tag", BYTE), ("payload", BYTE)]

    directory = WORK / "public" / f"O{level}"
    producers, producer, _ = build("abi_public", directory / "out", level, ["--no-inline"])
    readers, reader, _ = build("abi_input", directory / "in", level, ["--no-inline"])
    output = producers["choose"]["payload"]
    param = readers["read"]["parameters"][0]
    assert output["passing"] == "caller-owned result slot"
    assert param["passing"] == "pointer"
    assert param == {**output, "passing": "pointer", "stride": c.sizeof(Option)}
    assert output["bytes"] == c.sizeof(Option) and output["alignment"] == c.alignment(Option)
    assert (output["tag_offset"], output["tag_bits"], output["payload_offset"]) == (0, 8, 1)
    assert [(arm["ordinal"], arm["tag"], arm["arity"]) for arm in output["constructors"]] == [
        (0, "none", 0), (1, "ok", 2)]
    choose = getattr(producer, producers["choose"]["symbol"])
    choose.argtypes = [c.POINTER(Option), BYTE, BYTE]
    read = getattr(reader, readers["read"]["symbol"])
    read.argtypes = [c.POINTER(SHORT), c.POINTER(Option)]
    for n in range(257):
        item = Option(255, 255)
        present = n < 256
        assert choose(item, present, n & 255) == 0
        assert (item.tag, item.payload) == (int(present), n if present else 0)
        if not present:
            item.payload = 255  # An inactive input byte is irrelevant.
        result = SHORT(999)
        assert read(result, item) == 0 and result.value == n
    for tag in range(2, 256):
        result = SHORT(999)
        assert read(result, Option(tag, 0)) == 2 and result.value == 999
    assert read(result, None) == 2 and result.value == 999


check_record()
for level in range(4):
    check_public(level)
for normalization in (True, False):
    mode = "normalized" if normalization else "original"
    flags = ["--no-inline"] + ([] if normalization else ["--no-monad-normalization"])
    reason = run(EBI, "build", SOURCE / (MODULE + ".ebi"), *flags, "--no-variant-layout",
                 "-o", WORK / (mode + "-disabled"), error="E_LLVM_UNSUPPORTED")
    (WORK / (mode + "-disabled.txt")).write_text(reason)
    for level in range(4):
        directory = WORK / mode / f"O{level}"
        entries, lib, costs = build(MODULE, directory, level, flags)
        check_layouts(entries)
        exercise(entries, lib)
        check_calls(directory, entries, costs, level)

for level in range(4):
    entries, lib, _ = build(MODULE, WORK / "default" / f"O{level}", level, [])
    exercise(entries, lib)
print("VM08 passed. Checked 256 narrow and 257 full byte alternatives at O0 through O3.")
