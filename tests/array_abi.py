#!/usr/bin/env python3
"""Validate little-endian array and slice entries through the native x86-64 ABI."""

import argparse
import ctypes as c
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


FORMATS = {prefix + str(width): width for prefix in ("u", "i") for width in (8, 16, 32, 64, 128)}
FORMATS.update(usize=64, isize=64, f32=32, f64=64)


def source():
    exports = ["same/2", "count/1", "at/2", "strict/1", "loose/1", "different/1"]
    bodies = ["""
-spec same(slice(N,f32()),slice(N,f32())) -> usize().
same(A,_) -> ebi_slice:length(A).
-spec count(slice(f64())) -> usize().
count(A) -> ebi_slice:length(A).
-spec at(slice(u16()),isize()) -> {ok,u16()} | {error,bounds}.
at(S,I) -> ebi_slice:at(S,I).
-spec strict(slice(2,f32())) -> boolean().
strict(S) -> ebi_slice:get(S,0) =:= ebi_slice:get(S,1).
-spec loose(slice(2,f32())) -> boolean().
loose(S) -> ebi_slice:get(S,0) == ebi_slice:get(S,1).
-spec different(array(2,f64())) -> boolean().
different(A) -> ebi_array:get(A,0) =/= ebi_array:get(A,1).
"""]
    for fmt in FORMATS:
        for kind in ("array", "slice"):
            name = kind + "_" + fmt
            exports.append(name + "/1")
            bodies.append(f"-spec {name}({kind}(2,{fmt}())) -> {fmt}().\n"
                          f"{name}(S) -> ebi_{kind}:get(S,1).\n")
    return "-module(wire).\n-export([" + ",".join(exports) + "]).\n" + "".join(bodies)


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def probe(work, ebi, cxx, level):
    (work / "wire.ebi").write_text(source())
    subprocess.run([ebi, "build", "wire.ebi", "--backend", "llvm", level, "-o", "native"],
                   cwd=work, timeout=90, check=True)
    subprocess.run([cxx, "-shared", "-Wl,--no-undefined", "native/wire.o", "-o", "wire.so"],
                   cwd=work, timeout=90, check=True)
    report = json.loads((work / "native/wire.abi.json").read_text())
    require(report["optimization"] == int(level[-1]), "optimization level")
    entries = {item["function"].split(":")[1].split("/")[0]: item for item in report["entries"]}
    status = {**report["status"], **report["atoms"]}
    lib = c.CDLL(str(work / "wire.so"))

    def call(name, views, expected, payload=None, index=None):
        # Start a byte into each owner, so success cannot depend on alignment.
        buffers = []
        arguments, types = [], [c.c_void_p]
        for data, count in views:
            if data is None:
                pointer = None
            else:
                buffers.append(c.create_string_buffer(b"!" + data))
                pointer = c.byref(buffers[-1], 1)
            arguments.extend((pointer, count))
            types.extend((c.c_void_p, c.c_uint64))
        if index is not None:
            arguments.append(index)
            types.append(c.c_int64)
        function = getattr(lib, entries[name]["symbol"])
        function.argtypes, function.restype = types, c.c_uint32
        marker = b"\xa5" * 16
        dest = c.create_string_buffer(marker, len(marker))
        code = function(c.byref(dest), *arguments)
        require(code == status[expected], f"{name}: expected {expected}, got {code}")
        written = payload or b""
        require(dest.raw == written + marker[len(written):],
                f"{name}: result slot changed unexpectedly to {dest.raw.hex()}")

    for fmt, width in FORMATS.items():
        stride = width // 8
        high = 1 << (width - 1)
        # Signed minimum, unsigned maximum, negative zero and a subnormal.
        floating = fmt.startswith("f")
        values = (high, 1) if floating else (-high,) if fmt.startswith("i") else (high * 2 - 1,)
        for kind in ("array", "slice"):
            name = kind + "_" + fmt
            require(entries[name]["parameters"][0]["stride"] == stride, name)
            for number in values:
                cell = number.to_bytes(stride, "little", signed=number < 0)
                raw = bytes(stride) + cell
                call(name, [(raw, 2)], "ok", cell)
            call(name, [(bytes(stride), 1)], "length")
            if floating:
                # The unused first cell must still be checked before entry.
                infinity = 0x7f800000 if width == 32 else 0x7ff0000000000000
                for bad in (infinity, high | infinity, infinity | 1):
                    raw = bad.to_bytes(stride, "little") + cell
                    call(name, [(raw, 2)], "nonfinite")

    call("count", [(None, 0)], "ok", bytes(8))
    call("count", [(None, 1)], "badarg")
    call("count", [(None, 1 << 63)], "badarg")
    invalid = b"\x00\x00\x80\x7f"
    call("same", [(invalid, 1), (bytes(8), 2)], "length")
    call("same", [(invalid, 1), (bytes(4), 1)], "nonfinite")
    call("same", [(bytes(8), 2), (bytes(8), 2)], "ok", (2).to_bytes(8, "little"))
    for name, size, expected in (("strict", 4, False), ("loose", 4, True), ("different", 8, True)):
        zeros = bytes(size * 2 - 1) + b"\x80"
        call(name, [(zeros, 2)], "ok", bytes([expected]))
    data = b"\x34\x12\x78\x56"
    call("at", [(data, 2)], "ok", data[2:], 1)
    call("at", [(data, 2)], "bounds", index=-1)
    call("at", [(data, 2)], "bounds", index=2)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("ebi", "cxx"):
        parser.add_argument(name, type=lambda p: Path(p).absolute())
    args = parser.parse_args()
    for level in ("-O0", "-O3"):
        with TemporaryDirectory(prefix="ebi-array-abi-") as folder:
            probe(Path(folder), args.ebi, args.cxx, level)
        print(level, len(FORMATS), "scalar formats checked in arrays and slices")


if __name__ == "__main__":
    main()
