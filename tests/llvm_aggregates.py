"""Check native constructor identities, nested joins and entry validation with a C ABI peer."""

import ctypes as c
import json
import math
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace

from llvm_frames import validate_frames
from llvm_host import Host
from variant_local import check_result_transfer, function_ir, machine_code

EBI, CXX, OBJDUMP = (Path(p).absolute() for p in sys.argv[1:4])
SOURCE = Path(__file__).resolve().parent / "variants" / "aggregate_abi.ebi"
U8, I8, I32, U32, F64 = c.c_uint8, c.c_int8, c.c_int32, c.c_uint32, c.c_double


class Tiny(c.Structure):
    _fields_ = [("tag", U8), ("value", U8)]


class Triple(c.Structure):
    _fields_ = [("tag", U8), ("first", U8), ("second", U8)]


class TaggedNumber(c.Structure):
    _fields_ = [("tag", U8), ("bits", c.c_uint64)]


class Pair(c.Structure):
    _fields_ = [("number", I32), ("tail", Tiny)]


class Nested(c.Structure):
    _fields_ = [("prefix", U8), ("pair", Pair)]


class More(c.Structure):
    _fields_ = [("option", Tiny), ("n", I8)]


class Fields(c.Union):
    _fields_ = [("pair", Pair), ("more", More)]


class Item(c.Structure):
    _fields_ = [("tag", U8), ("fields", Fields)]


class Items(c.Structure):
    _fields_ = [("first", Item), ("second", Item)]


class Wide(c.Structure):
    _fields_ = [("pair", Tiny), ("wide", I32)]


class Heads(c.Structure):
    _fields_ = [("tag", U8), ("fields", Wide)]


class Unit(c.Structure):
    _fields_ = [("only", U8)]


class Reasons(c.Union):
    _fields_ = [("value", U32), ("error", U8)]


class Response(c.Structure):
    _fields_ = [("tag", U8), ("reason", Reasons)]


class Real(c.Structure):
    _fields_ = [("tag", U8), ("value", F64)]


class Empty(c.Structure):
    _fields_ = []


class Numeric(c.Structure):
    _fields_ = [("tag", U8), ("bits", c.c_uint64), ("kind", U8)]


class Atom(c.Structure):
    _fields_ = [("tag", U8)]


class Split(c.Structure):
    _fields_ = [("tag", U8), ("value", c.c_uint16)]


class Two(c.Structure):
    _fields_ = [("tag", U8), ("value", I32)]


class Payload(c.Structure):
    _fields_ = [("number", I32), ("byte", U8)]


class Row(c.Structure):
    _fields_ = [("key", c.c_uint16), ("payload", Payload)]


class Event(c.Structure):
    _fields_ = [("tag", U8), ("row", Row)]


class SuccessRecord(c.Structure):
    _fields_ = [("value", c.c_uint16)]


class RecordStatus(c.Structure):
    _fields_ = [("tag", U8), ("bits", c.c_uint16)]


class Records(c.Structure):
    _fields_ = [("tag", U8), ("bits", U32)]


class Packet(c.Structure):
    _fields_ = [("tag", U8), ("fields", Nested)]


def exercise(directory, abi, suite):
    so = directory / "host.so"
    subprocess.run([CXX, "-shared", "-Wl,--no-undefined", *directory.glob("*.o"), "-o", so],
                   check=True)
    lib = c.CDLL(str(so))
    entries = {row["function"].split(":")[1].split("/")[0]: row for row in abi["entries"]
               if row["visibility"] == "external"}
    tested = set()
    assert not abi["runtime_imports"]

    def check(name, args, expect, status=0):
        tested.add(name)
        desc = entries[name]
        fn = getattr(lib, desc["symbol"])
        types = [c.POINTER(type(arg)) if isinstance(arg, c.Structure) else type(arg)
                 for arg in args]
        fn.argtypes = [c.c_void_p, *types]
        for arg, layout in zip(args, desc["parameters"], strict=True):
            assert (c.sizeof(arg), c.alignment(arg)) == (layout["bytes"], layout["alignment"])
            assert layout["passing"] == ("pointer" if isinstance(arg, c.Structure) else "scalar")
        payload = desc["payload"]
        assert c.sizeof(expect) == payload["bytes"], (name, payload)
        assert c.alignment(expect) == payload["alignment"]
        output = (c.c_uint64 * (1 + (c.sizeof(expect) + 7) // 8))()
        c.memset(output, 0xA5, c.sizeof(output))
        got = fn(output, *args)
        assert got == status, (name, got, status)
        written = b"" if status else bytes(expect)
        assert bytes(output) == written.ljust(c.sizeof(output), b"\xA5"), (
            name, tuple(bytes(a) for a in args), bytes(output), written)

    suite(check, entries, abi, directory)
    assert tested == entries.keys(), entries.keys() - tested


def local(check, entries, abi, directory):
    if not abi["variant_options"]["inline"]:
        ir = (directory / "aggregate_abi.before.ll").read_text()

        def body(name):
            return function_ir(ir, f"ebi_13_aggregate_abi_{name}")

        # Validate each scalar once. One branch per nonempty constructor
        # protects all loads of its active payload, including the nested tag.
        discard = body("discard_1")
        assert discard.count(" = load ") == 7, discard
        assert len(re.findall(r"^image\.live\d*:", discard, re.M)) == 3, discard
        assert not re.search(r"(?:and|or) i1 (?:true|false),", discard), discard
        assert not re.search(r"ret i32 4\b", body("narrow_1")), body("narrow_1")
        for caller, callee in (("even", "odd"), ("odd", "even")):
            assert f"musttail call i32 @ebi_13_aggregate_abi_{callee}_2" in body(caller + "_2")

    bad, nonfinite = abi["status"]["badarg"], abi["status"]["nonfinite"]
    atoms = abi["atoms"]
    # Specify offsets independently of generated layout metadata.
    layout = entries["round"]["parameters"][0]
    assert (layout["tag_bits"], layout["payload_offset"]) == (8, Item.fields.offset)
    arms = layout["constructors"]
    assert [(a["tag"], a["arity"]) for a in arms] == [("none", 0), ("some", 2), ("more", 3)]
    assert arms[1]["layout"]["fields"][0]["layout"]["offsets"] == [0, Pair.tail.offset]
    assert arms[2]["layout"]["offsets"] == [0, More.n.offset]
    assert entries["nested"]["payload"]["offsets"] == [0, Nested.pair.offset]
    assert entries["mixed"]["tagged"] and entries["pass"]["tagged"]
    assert not entries["box"]["tagged"]
    for name in ("record_status", "pick_status"):
        assert not entries[name]["tagged"]
        assert entries[name]["payload"]["constructors"][0]["layout"]["tag"] == "ok"
    for n in (0, 1, 255, 65535):
        ok = RecordStatus(0, n)
        check("record_status", [ok], ok)
        for b in (0, 1):
            check("pick_status", [U8(1), SuccessRecord(n), U8(b)], ok)
            check("pick_status", [U8(0), SuccessRecord(n), U8(b)], RecordStatus(1, b))
    check("record_status", [RecordStatus(1, 2)], RecordStatus(), bad)

    widths = entries["pick_width"]["payload"]["constructors"]
    assert [(arm["tag"], arm["layout"]["bytes"]) for arm in widths] == [
        ("left", 4), ("byte_row", 1)]
    for flag in (0, 1):
        for x in (0, 1, 255, 256, 2**32 - 1):
            y = 2**32 - 1 - x
            check("shared", [U8(flag), U32(x)], U8(1))
            pair = Records(1 - flag, x if flag else y)
            check("pick_pair", [U8(flag), U32(x), U32(y)], pair)
            check("read_pair", [pair], U32(pair.bits))
            narrow = y & 255
            row = Records(1 - flag, x if flag else narrow)
            check("pick_width", [U8(flag), U32(x), U8(narrow)], row)
            check("read_width", [row], U32(row.bits))
            check("reverse_width", [row], Records(flag, row.bits))
    check("reverse_width", [Records(1, 0xFFFFFF2A)], Records(0, 42))
    check("read_width", [Records(2, 0)], U32(), bad)

    def some(x, y):
        return Item(1, Fields(pair=Pair(x, Tiny(y, x > 0))))

    def more(flag, y, n):
        return Item(2, Fields(more=More(Tiny(flag, y), n)))

    row = entries["event"]["payload"]["constructors"][1]["layout"]
    assert row["tag"] == "row" and row["offsets"] == [0, Row.payload.offset]
    left = Row(65535, Payload(-2**31, 255))
    right = Row(7, Payload(2**31 - 1, 0))
    for b in (0, 1):
        expected = Event(1, left) if b else Event(2, right)
        check("event", [U8(b), Event(1, left), Event(2, right)], expected)
        check("event", [U8(b), Event(), expected], Event() if b else expected)
        check("record", [U8(b), left, right], left if b else right)
        check("record_branch", [U8(b), left, right], expected)
    for x in (-2**31, -1, 0, 1, 11, 44, 55, 2**31 - 1):
        check("direct", [I32(x)], I32({11: 0, 44: -3, 55: 22}.get(x, x)))
        for y in (0, 1, 255):
            for f, item, number in ((0, Item(), 0), (1, some(x, y), x if x > 0 else y),
                                    (2, more(0, 0, -4), -4), (255, more(1, y, 1), y)):
                for name in ("make", "bounce", "joined"):
                    check(name, [U8(f), I32(x), U8(y)], item)
                check("round", [item], item)
                check("read", [item], I32(number))
                check("mixed", [item], item, 0 if f else atoms["bad"])
                default = some(-2, y)
                check("unwrap", [item, default], item if f else default)
                check("bindings", [U8(0), item, default], Items(default, item))
                check("bindings", [U8(1), item, default], Items(item, default))
            nested = Nested(y, Pair(x, Tiny(1, y)))
            check("nested", [nested], nested)

    fallback = more(1, 77, -2)
    check("caught", [U8(0), fallback], fallback)
    for n in (1, 3, 255):
        check("caught", [U8(n), fallback], Item(1, Fields(pair=Pair(7 // n, Tiny(n, 1)))))
    check("turn", [U32(100000), fallback], fallback)
    for n in (0, 1, 2, 7, 12, 1000000, 1000001):
        check("parity", [U32(n), fallback], Item() if n % 2 else fallback)
        other = some(-4, 255)
        check("rotate", [U32(n), other, fallback], fallback if n % 2 else other)
    assert not entries["many_ok"]["tagged"] and entries["coalesce"]["tagged"]
    check("narrow", [Tiny(0, 255)], Tiny())
    for n in range(256):
        for tag in (1, 2):
            item = Tiny(tag, n)
            check("narrow", [item], item if n else Tiny())
        check("many_ok", [U8(n)], Tiny(0, 0) if n == 0 else Tiny(2, 0) if n == 1 else Tiny(1, n))
        check("coalesce", [U8(n)], Tiny(1, n) if n else Tiny(0, 1), atoms["bad"] if n == 1 else 0)
    for flag in (0, 1):
        check("empty", [U8(flag)], Empty(), 0 if flag else atoms["bad"])
        check("empty_read", [U8(flag)], U8(1 if flag else 2))
    for n in (0, 1, 5, 6, 7, 10, 11, 257, 2**64 - 1):
        check("number", [Numeric(1, n, 0)], Numeric(1, n, 0), 0 if 1 <= n <= 10 and n != 6 else bad)
    for f in (-0., 1.25, -math.inf, math.nan):
        bits = c.c_uint64.from_buffer_copy(F64(f)).value
        check("number", [Numeric(0, bits, 9)], Numeric())
        check("number", [Numeric(1, bits, 1)], Numeric(1, bits, 1),
              0 if math.isfinite(f) else nonfinite)
    check("number", [Numeric(1, 0, 2)], Numeric(), bad)
    for i in range(257):
        item = Tiny(i < 256, i & 255)
        check("tiny", [item], item)
    check("unit", [Unit(255)], Unit(255))
    for k, b, expected in ((0, 9, -1), (1, 9, -2), (2, 9, 254), (3, 1, 254), (3, 0, -300)):
        check("arity", [Heads(k, Wide(Tiny(254, b), -300))], I32(expected))
    check("arity", [Heads(3, Wide(Tiny(254, 9), -300))], I32(), bad)

    for x in (0, 1, 255):
        for b in (0, 1):
            r = Response(0, Reasons(value=x)) if x else Response(1, Reasons(error=b))
            status = 0 if x else atoms["true" if b else "false"]
            check("create", [U8(x), U8(b)], U32(x), status)
            check("reason", [U8(x), U8(b)], U32(x or (42 + b)))
            check("pass", [r], U32(x), status)
            check("read_input", [r], U32(x or (20 if b else 10)))
            check("box", [r], r)
            check("merge_input", [r, U8(1)], U32(x), status)
            check("merge_input", [r, U8(0)], U32(), atoms["false"])
            check("join_reason", [U8(x), U8(b), U8(1)], r)
            check("join_reason", [U8(x), U8(b), U8(0)], Response(1, Reasons(error=b)))
    for b in (0, 1):
        for i, expected in enumerate((b, 1, 0)):
            check("as_bool", [Atom(i), U8(b)], U8(expected))
        check("as_bool", [Atom(3), U8(b)], U8(), bad)
    check("box", [Response(1, Reasons(error=2))], Response(), bad)

    # No source-level use is needed for mandatory validation at a public boundary.
    for item in (Item(3), Item(255), more(2, 1, 1), more(0, 0, 0), more(1, 0, -5),
                 more(1, 255, 10), Item(1, Fields(pair=Pair(1, Tiny(7, 2))))):
        check("discard", [item], U8(), bad)
        check("round", [item], Item(), bad)
    check("round", [Item(0, Fields(pair=Pair(123, Tiny(111, 222))))], Item())
    for f in (0., -0., 1.25, -2.5):
        check("real", [Real(1, f)], Real(1, f))
    for f in (math.nan, math.inf, -math.inf):
        check("finite", [Real(0, f)], U8(99))
        check("real", [Real(0, f)], Real())
        check("finite", [Real(1, f)], U8(), nonfinite)
        check("real", [Real(1, f)], Real(), nonfinite)


def heads(check, entries, abi, directory):
    bad = abi["status"]["badarg"]
    one = c.c_uint64.from_buffer_copy(F64(1.)).value
    assert entries["reply"]["tagged"] and not entries["expose"]["tagged"]
    for n in range(256):
        for tag in (0, 1):
            entry = Tiny(tag, n)
            check("make", [Atom(tag), U8(n)], entry)
            check("wrap", [Atom(tag), U8(n)], entry)
            check("via", [Atom(tag), U8(n)], c.c_uint16(256 if tag else n))
            for name in ("ordered", "join", "from_bool"):
                check(name, [U8(tag), U8(n)], Tiny(1 - tag, n))
            for name in ("unpack", "pack", "aliases"):
                check(name, [entry], entry)
            check("partition", [Atom(tag), U8(n)], Tiny(0 if tag else 1 + (n != 0), n))
            for flag in (0, 1):
                args = [U8(flag), Atom(tag), U8(n)]
                check("mixed", args, TaggedNumber(tag, n) if flag else TaggedNumber(2, one))
                check("different", args, Triple(tag, n, 0) if flag else Triple(2, 0, n))
                check("alternate", args, Triple(tag if flag else 2, n, 0))
                check("shared", args, Tiny(tag if flag else tag + 2, n))
                check("observed", args, c.c_uint16(257 if not flag else 256 if tag else n))
        for tag, dest in enumerate((2, 0, 1)):
            check("tags", [Atom(tag), U8(n)], Tiny(dest, n))
    for tag in (0, 1):
        for reason, name in enumerate(("missing", "stale")):
            args = [Atom(tag), Atom(reason)]
            check("reply", args, Atom(reason), abi["atoms"][name] if tag else 0)
            check("expose", args, Tiny(tag, reason))
            check("alternative", [U8(1), *args], Atom(reason), abi["atoms"][name] if tag else 0)
            check("alternative", [U8(0), *args], Atom(), abi["atoms"]["missing"])
    for tag in (2, 3, 255):
        check("make", [Atom(tag), U8(42)], Tiny(), bad)
        check("from_bool", [U8(tag), U8(42)], Tiny(), bad)
        check("reply", [Atom(tag), Atom(0)], Atom(), bad)
        check("reply", [Atom(1), Atom(tag)], Atom(), bad)
    if not abi["variant_options"]["inline"]:
        ir = (directory / "aggregate_heads.before.ll").read_text()
        assert not re.search(r"ret i32 4\b", ir)
        ordered = function_ir(ir, entries["ordered"]["symbol"])
        # Projecting one source tuple into several arms must not execute
        # the tag or payload again. Keep source evaluation order.
        assert re.findall(r"call i32 @ebi_15_aggregate_heads_(\w+)_1\(", ordered) == [
            "label", "byte_value"], ordered
        direct = function_ir(ir, entries["make"]["symbol"])
        assert "select i1" not in direct and "icmp eq i32" not in direct, direct
        if abi["optimization"] == 3:
            code = machine_code(SimpleNamespace(objdump=OBJDUMP), directory / "aggregate_heads.o")
            cost = code[entries["make"]["symbol"]]["machine"]
            assert cost["loads"] == 1 and cost["branches"] <= 2 and not cost["calls"], cost


def domains(check, entries, abi, directory):
    class Number(c.Structure):
        _fields_ = [("bits", c.c_uint64), ("kind", U8)]

    # Computing the ordinal is necessary when one domain supplies several
    # arms. It must never turn a checked value into a range failure.
    ir = (directory / "aggregate_domains.before.ll").read_text()
    assert not re.search(r"ret i32 4\b", ir)
    assert not entries["typed"]["tagged"] and not entries["success"]["tagged"]
    if not abi["variant_options"]["inline"]:
        for name in ("nested_result", "same_formats"):
            check_result_transfer(ir, entries[name]["symbol"], True)
        for name in ("reordered", "changed_width"):
            check_result_transfer(ir, entries[name]["symbol"], False)
    class Wrapped(c.Structure):
        _fields_ = [("tag", U8), ("nested", Tiny)]

    bad = abi["status"]["badarg"]
    layer = entries["layer"]["parameters"][0]
    assert [arm["tag"] for arm in layer["constructors"]] == ["waiting", "none", "some", "empty"]
    assert entries["status"]["tagged"]
    mixed = entries["numeric_layer"]["payload"]["fields"][0]["layout"]["alternatives"]
    assert [(a["tag"], a["bits"]) for a in mixed] == [(0, 8), (1, 64), (2, 32)]
    assert mixed[0]["signed"] and mixed[0]["domains"] == ["-2..-1", "1..127"]
    for tag in range(256):
        inp = Tiny(tag, 77)
        rc = 0 if tag < 4 else bad
        canonical = Tiny(tag, 77 if tag == 2 else 0)
        check("layer", [inp], canonical, rc)
        check("inspect", [inp], c.c_uint16([256, 257, 77, 258][tag] if not rc else 0), rc)
        check("wrap_layer", [inp], Wrapped(1) if tag == 3 else Wrapped(0, canonical), rc)
        status = [0, abi["atoms"]["missing"], abi["atoms"]["bad"]][tag] if tag < 3 else bad
        check("status", [inp], U8(77), status)
        packed = Number(tag, 0)
        check("numeric_layer", [packed], packed, 0 if 1 <= tag <= 127 or tag >= 254 else bad)
    bits = c.c_uint64.from_buffer_copy(F64(1.25)).value
    for packed in (Number(bits, 1), Number(0x3fa00000, 2)):
        check("numeric_layer", [packed], packed)
    for packed in (Number(7, 3), Number(0x100, 0), Number(1 << 34, 2)):
        check("numeric_layer", [packed], packed, bad)
    for n in range(256):
        split = Tiny(n != 0, n)
        status = 0 if n < 128 else abi["status"]["badarg"]
        check("reordered", [U8(n)], Tiny(n == 0, n))
        check("nested_result", [U8(n)], Tiny(n, n), status)
        for name in ("same_formats", "changed_width"):
            check(name, [U8(n), F64(1.25)], Number(n, 0) if n else Number(bits, 1), status)
        for name in ("direct", "scalar", "wrapped"):
            check(name, [U8(n)], split)
        check("reverse", [split], Atom(n))
        check("mixed", [Tiny(0, n)], split)
        check("variant", [Tiny(1, n)], Tiny(1, n))
        for name in ("typed", "success"):
            check(name, [U8(n)], Tiny(2, 0) if n == 1 else split)
        check("failure", [U8(n)], Atom(n + 1 if n < 2 else 0))
        check("data", [Number(n, 0)], TaggedNumber(0, n))
        for other in (0, 1, 255):
            # The first and second fields identify different constructor
            # partitions. Retain their correlation and original order.
            check("nested", [Tiny(n, other)], Triple(n != 0, n, other))
            check("correlated", [U8(n), U8(other)], Triple(2 if n else int(other != 0), n, other))
    check("variant", [Tiny(0, 77)], Tiny())
    check("mixed", [Tiny(1, 33)], Tiny(2, 0))
    for i, expected in enumerate((Tiny(), Tiny(1, 0), Tiny(0, 1))):
        check("enum", [Atom(i)], expected)
    for flag in (0, 1):
        check("bool", [U8(flag)], Atom(flag))
    for f in (-0., 1.25, math.inf, math.nan):
        bits = c.c_uint64.from_buffer_copy(F64(f)).value
        check("data", [Number(bits, 1)], TaggedNumber(1, bits),
              0 if math.isfinite(f) else abi["status"]["nonfinite"])


def cross_module(check, entries, abi, directory):
    bad = abi["status"]["badarg"]
    for i in range(257):
        tag = 0 if i == 0 else 1 if i < 256 else 2
        value = Tiny(tag, i & 255)
        check("take", [value], c.c_uint16(i))
        check("flip", [value], Tiny(2 - tag, i & 255))
    for malformed in (Tiny(0, 1), Tiny(1, 0), Tiny(3, 1)):
        check("take", [malformed], c.c_uint16(), bad)
    for tag, n in ((0, 0), (0, 255), (1, 256), (1, 65535)):
        for name in ("split", "project"):
            check(name, [Split(tag, n)], c.c_uint16(n))
    for tag, n in ((0, -2**31), (0, 2**31 - 1), (1, 0), (1, 255)):
        check("observe", [Two(tag, n)], I32(42 if tag else n))
        check("any", [Two(tag, n)], I32(n))
        check("head", [Two(tag, n)], Atom(tag))
    for i in range(3):
        check("enum", [Atom(i)], Atom(i))
    check("enum", [Atom(3)], Atom(), bad)
    for b in (0, 1):
        check("bool", [U8(b)], Atom(1 + b))
    for tag, number in ((0, 0), (0, 255), (1, 87), (2, 91)):
        check("wrap", [Tiny(tag, number)], Tiny(tag, 0 if tag else number))
        check("status_tag", [Tiny(tag, number)], Atom(bool(tag)))
    for packet in (Packet(), Packet(1, Nested(15, Pair(-2**31, Tiny(1, 0))))):
        check("reorder", [packet], packet)
    # Reconstruct ordinals across two different layouts even without inlining.
    if not abi["variant_options"]["inline"]:
        ir = (directory / "aggregate_client.before.ll").read_text()
        for name in ("response", "shuffle", "reorder", "take"):
            assert f"@ebi_14_aggregate_peer_{name}_1(" in ir


def check_ordinals(check, entries, abi, directory):
    class Word(c.Structure):
        _fields_ = [("tag", c.c_uint16)]

    bad = abi["status"]["badarg"]
    code = machine_code(SimpleNamespace(objdump=OBJDUMP), directory / "ordinals.o")
    for name, count, kind in (("few", 256, Atom), ("many", 257, Word)):
        entry = entries[name]
        original, reversed_order = entry["parameters"][0], entry["payload"]
        for layout in (original, reversed_order):
            assert layout["tag_bits"] == c.sizeof(kind) * 8
            assert [a["ordinal"] for a in layout["constructors"]] == list(range(count))
        assert [a["tag"] for a in original["constructors"]] == [
            a["tag"] for a in reversed(reversed_order["constructors"])]
        for i in range(count):
            check(name, [kind(i)], kind(count - 1 - i))
        if abi["optimization"] == 3:
            # One load for the caller's tag and one for the mapping. No
            # copying a large constant vector into a temporary stack slot.
            cost = code[entry["symbol"]]["machine"]
            assert cost["loads"] <= 2 and cost["stores"] == 1, cost
            assert cost["calls"] == 0 and cost["branches"] <= 2, cost
    for tag in (257, 258, 65535):
        check("many", [Word(tag)], Word(), bad)


def ordinals(root):
    source = root / "ordinals.ebi"
    text = ["-module(ordinals).", "-export([few/1, many/1])."]
    for name, count in (("few", 256), ("many", 257)):
        tags = [f"color{i}" for i in range(count)]
        text.extend([f"-type {name}() :: " + " | ".join(tags) + ".",
                     f"-type {name}_reverse() :: " + " | ".join(reversed(tags)) + ".",
                     f"-spec {name}({name}()) -> {name}_reverse().",
                     f"{name}(X) -> X."])
    source.write_text("\n".join(text) + "\n")
    for level in (0, 3):
        out = root / f"ordinals-{level}"
        subprocess.run([EBI, "build", source, f"-O{level}", "--no-inline", "-o", out], check=True)
        exercise(out, json.loads((out / "ordinals.abi.json").read_text()), check_ordinals)


def reject_heads(root):
    source = root / "invalid_head.ebi"
    missing = "type mismatch in invalid_head:bad/2"
    cases = [("a | b | c", "{a,u8()} | {b,u8()}", missing),
             ("a | b", "{a,u8()} | {b,u8(),u8()}", missing),
             ("atom()", "{a,u8()} | {b,u8()}", missing),
             ("a | b", "{a,u8()} | {b,1..255}", missing),
             ("a | b", "#a{} | #b{}", "E_HEAP_STORAGE")]
    for i, (tags, goal, diagnostic) in enumerate(cases):
        source.write_text(f"""-module(invalid_head).
-export([bad/2]).
-record(a,{{n :: u8()}}).
-record(b,{{n :: u8()}}).
-layout(a,native).
-layout(b,native).
-spec bad({tags}, u8()) -> {goal}.
bad(K, N) -> {{K,N}}.
""")
        out = root / f"bad-head-{i}"
        p = subprocess.run([EBI, "build", source, "-o", out], text=True, capture_output=True)
        assert p.returncode == 1 and diagnostic in p.stderr, p
        assert not list(out.glob("*.o"))


def reject_overlap(root):
    source = root / "overlap.ebi"
    for i, declaration in enumerate(("none | {same, 1..8} | {same, 7..12}",
                                      "extra(none | {same, 1..8})")):
        source.write_text(f"""-module(overlap).
-export([relay/1]).
-type extra(A) :: A | {{same, 7..12}}.
-type t() :: {declaration}.
-spec relay(t()) -> t().
relay(X) -> X.
""")
        out = root / f"invalid-{i}"
        p = subprocess.run([EBI, "build", source, "-o", out], text=True, capture_output=True)
        assert p.returncode == 1 and "overlapping native alternatives" in p.stderr, p
        assert not list(out.glob("*.o"))


def waiting(root):
    source = SOURCE.with_name("aggregate_wait.ebi")
    host = Host([str(EBI), *sys.argv[4:7], root / "waiting", *sys.argv[7:]])
    obj = host.out / "main.o"
    host.compile(source.with_suffix(".cpp"), obj)
    for level in range(4):
        path = host.out / f"O{level}"
        host.run(EBI, "build", source, "--no-inline", "--emit-llvm", "-o", path, f"-O{level}")
        abi = json.loads((path / "aggregate_wait.abi.json").read_text())
        validate_frames(abi, (path / "aggregate_wait.before.ll").read_text())
        assert sorted(row["live_bytes"] for row in abi["invokes"]) == [11, 11, 15]
        exe = path / "test"
        host.link(exe, obj, path / "aggregate_wait.o")
        assert {(cell["shape"], cell["logical_bytes"]) for cell in abi["cells"]} == {
            ("{(4{()()})(1{()()})}", 12)}
        host.run(exe, str(abi["atoms"]["rejected"]), str(abi["status"]["badarith"]),
                 str(abi["status"]["badarg"]))


with TemporaryDirectory(prefix="ebi-aggregate-") as root:
    ordinals(Path(root))
    reject_overlap(Path(root))
    reject_heads(Path(root))
    if len(sys.argv) > 4:
        waiting(Path(root))
    for level in range(4):
        for flags in ([], ["--no-inline"]):
            for source, suite in ((SOURCE, local), (SOURCE.with_name("aggregate_domains.ebi"), domains),
                                  (SOURCE.with_name("aggregate_heads.ebi"), heads)):
                directory = Path(root) / f"{source.stem}-O{level}-{len(flags)}"
                subprocess.run([EBI, "build", source, f"-O{level}", *flags, "--emit-llvm",
                                "--layout-report", "-o", directory], check=True)
                abi = json.loads(next(directory.glob("*.abi.json")).read_text())
                layout = json.loads(next(directory.glob("*.layout.json")).read_text())
                assert abi["entries"] == layout["entries"]
                exercise(directory, abi, suite)

    peer = SOURCE.with_name("aggregate_peer.ebi")
    # Compile the consumer in isolation so interface replay cannot
    # rediscover its provider from a sibling source file.
    client = Path(root) / "aggregate_client.ebi"
    client.write_text(SOURCE.with_name(client.name).read_text())
    package = Path(root) / "pkg"
    subprocess.run([EBI, "check", peer, "--emit-interface", "-o", package], check=True)
    for level in range(4):
        for provider in (peer, package / "aggregate_peer.ebii"):
            directory = Path(root) / f"client-{level}-{provider.suffix}"
            subprocess.run([EBI, "build", client, provider, f"-O{level}", "--no-inline",
                            "--emit-llvm", "-o", directory], check=True)
            abi = json.loads((directory / "aggregate_client.abi.json").read_text())
            exercise(directory, abi, cross_module)
print("Native aggregate calls and joins passed at O0 through O3, with and without inlining.")
