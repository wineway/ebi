"""VM01, VM02, VM10–VM12. Compare local variants with direct native entries.

Use --baseline with the compiler frozen before variant lowering. The default
run exercises both independent switches, including the legacy diagnostics.
"""

import argparse
import ctypes as c
import hashlib
import itertools
import json
from pathlib import Path
import random
import re
import subprocess

from llvm_host import check


SOURCES = Path(__file__).resolve().parent / "variants"
MODULES = ("local_direct", "local_option", "local_same", "local_binding", "local_observe")
TARGET = ("--backend", "llvm", "--llvm-target", "linux-x86_64")
REPORTS = ("--emit-llvm", "--emit-asm", "--allocation-report", "--layout-report",
           "--opt-report", "--dump-core", "--dump-runtime")
# Argument count, output bytes and a source-level oracle independent of LLVM.
CONTROLS = {
    "identity": (1, 4, lambda i: i),
    "choose": (3, 4, lambda flag, i, j: i if flag else j),
    "score": (4, 8, lambda flag, i, j, k: i + k if flag else j),
    "absent": (1, 1, lambda i: False),
    "present": (1, 1, lambda i: True),
    "two": (1, 4, lambda i: 2),
    "equal": (2, 1, lambda i, j: i == j),
}
PAIRS = {f"{name}_{tag}": reference for tag in ("ok", "found") for name, reference in {
    "unwrap": "identity", "option": "choose", "empty_first": "choose",
    "same": "choose", "binding": "score", "element": "identity",
    "tag": "present", "size": "two", "integer": "absent",
    "strict": "absent", "loose": "absent", "compare": "equal", "other_tag": "absent",
}.items()}
LEGACY = {
    "element_ok": "cannot lower :element/2",
    "tag_ok": "cannot lower :element/2",
    "size_ok": "cannot lower :tuple_size/1",
    **{f"{name}_ok": "selection requires scalar values or a single native record layout"
       for name in ("same", "empty_first")},
    **{f"{name}_found": "selection requires a declared native record"
       for name in ("same", "empty_first")},
    **{f"compare_{tag}": "unsupported comparison =:=" for tag in ("ok", "found")},
    **{f"{name}_{tag}": "incompatible scalar selection"
       for name in ("option", "binding") for tag in ("ok", "found")},
}
NEGATIVE = {"spill_tag": {"loads", "stores"}, "allocate_tuple": {"calls", "allocations", "stores"}}


def command(*args, rejection=None):
    p = subprocess.run(args, capture_output=True, text=True, timeout=60)
    check("Sanitizer" not in p.stderr and "runtime error:" not in p.stderr, p.stderr)
    if rejection:
        check(p.returncode == 1 and "E_LLVM_UNSUPPORTED:" in p.stderr and rejection in p.stderr,
              (args, rejection, p.returncode, p.stderr))
    else:
        check(p.returncode == 0, (args, p.returncode, p.stderr))
    return p


def function_ir(ir, symbol):
    match = re.search(rf"^define [^\n]*@{re.escape(symbol)}\(.*?^\}}", ir, re.M | re.S)
    assert match, symbol
    return match.group()


def check_result_transfer(ir, symbol, forward):
    """A single tail position must forward %out or use independent result storage."""
    body = function_ir(ir, symbol)
    calls = re.findall(r"(?:musttail )?call i32 @ebi[^(\n]+\(ptr ([^,)]+)", body)
    assert len(calls) == 1, body
    assert (calls[0] == "%out") == forward, body
    assert ("musttail call" in body) == forward, body
    if forward:
        assert "alloca " not in body and " = load " not in body, body
    return body


def machine_code(tools, obj):
    """Use ELF function sizes to exclude alignment padding between x86 symbols."""
    dump = command(tools.objdump, "-drt", "--x86-asm-syntax=intel", obj).stdout
    obj.with_suffix(".disasm").write_text(dump)
    check("file format elf64-x86-64" in dump, obj)
    sizes = {name: (int(start, 16), int(size, 16)) for start, size, name in re.findall(
        r"^([0-9a-f]+)\s+\w+\s+F\s+\.text\s+([0-9a-f]+)\s+(\S+)$", dump, re.M)}
    instructions = {}
    relocations = {}
    for line in dump.splitlines():
        ins = re.match(r"^\s*([0-9a-f]+):((?: [0-9a-f]{2})+)\s+(\S+)\s*(.*)$", line)
        if ins:
            address, encoded, opcode, operands = ins.groups()
            instructions[int(address, 16)] = bytes.fromhex(encoded), opcode, operands
        rel = re.match(r"^\s*([0-9a-f]+):\s+R_X86_64_\w+\s+(\w+)", line)
        if rel:
            relocations[int(rel[1], 16)] = rel[2]

    result = {}
    for name, (start, size) in sizes.items():
        cost = dict(instructions=0, calls=0, allocations=0, branches=0,
                    tests=0, conditional_moves=0, loads=0, stores=0)
        raw = bytearray()
        while len(raw) < size:
            address = start + len(raw)
            check(address in instructions, (obj, name, hex(address)))
            encoded, op, args = instructions[address]
            raw.extend(encoded)
            cost["instructions"] += 1
            cost["calls"] += op == "call"
            cost["branches"] += op.startswith("j")
            cost["tests"] += op in ("test", "cmp")
            cost["conditional_moves"] += op.startswith(("cmov", "set"))
            cost["loads"] += op == "pop"
            cost["stores"] += op == "push"
            if "[" in args and op not in ("lea", "nop"):
                # Intel syntax puts the destination first. Comparisons can
                # read memory in either position, and setcc can write a byte.
                dst = "[" in args.split(",", 1)[0]
                if not dst or op in ("cmp", "test"):
                    cost["loads"] += 1
                else:
                    cost["stores"] += 1
                    cost["loads"] += not op.startswith(("mov", "set"))
        check(size and len(raw) == size, (obj, name, size))
        cost["allocations"] = sum(symbol in ("malloc", "calloc", "realloc") for a, symbol
                                  in relocations.items() if start <= a < start + size)
        result[name] = {"machine": cost, "code": raw.hex()}
    return result


def cases(arity):
    values = (-2**31, -65537, -1, 0, 1, 65536, 2**31 - 1)
    # The first number is the independent discriminator on 3- and 4-argument entries.
    first = (0, 1, -1, -2**31, 2**31 - 1) if arity >= 3 else values
    yield from itertools.product(first, *([values] * (arity - 1)))
    rng = random.Random(0xEB100 + arity)
    for _ in range(64):
        yield tuple(rng.randrange(-2**31, 2**31) for _ in range(arity))


def execute(library, symbol, reference):
    arity, width, oracle = CONTROLS[reference]
    fn = getattr(library, symbol)
    fn.argtypes, fn.restype = [c.c_void_p] + [c.c_int32] * arity, c.c_uint32
    check(fn(None, *([0] * arity)) == 2, (symbol, "null output slot"))
    marker = b"\xa5" * 10
    dest = c.create_string_buffer(marker, len(marker))
    trace = hashlib.sha256()
    for count, args in enumerate(cases(arity), 1):
        dest.raw = marker
        status = fn(c.byref(dest, 1), *args)
        expected = oracle(*args).to_bytes(width, "little", signed=True)
        check(status == 0 and dest.raw == marker[:1] + expected + marker[1 + width:],
              (symbol, args, status, dest.raw, expected))
        trace.update(dest.raw)
    return {"samples": count, "output_sha256": trace.hexdigest()}


def excess(cost, control):
    return {key: n - control[key] for key, n in cost.items() if n > control[key]}


def ir_cost(record):
    return {"allocations": record["stack_allocas"],
            "calls": len(record["direct_calls"]) + record["indirect_calls"],
            **{key: record[key] for key in ("branches", "loads", "stores")}}


def audit_costs(entries, mutations):
    # Exercise the very same comparison on real extra instructions, before
    # accepting any positive results. Each mutation still passes the oracle.
    control = entries["choose"]["machine"]
    for name, required in NEGATIVE.items():
        over = excess(mutations[name]["machine"], control)
        check(required <= over.keys(), (name, over, required))
        mutations[name]["excess"] = over
    for name, reference in PAIRS.items():
        if name not in entries:
            continue
        test, direct = entries[name], entries[reference]
        for stage in ("after", "machine"):
            over = excess(test[stage], direct[stage])
            check(not over, (name, reference, stage, over, test[stage], direct[stage]))
        if name.startswith("unwrap_"):
            check(test["code"] == direct["code"], (name, "different function bytes", test, direct))


def units(directory, layout):
    for module in MODULES:
        source = SOURCES / f"{module}.ebi"
        if layout or module == "local_direct":
            yield source, None
            continue
        # The old emitter stops at its first unsupported entry. Isolate each
        # probe to keep a failure in one from hiding other working operations.
        for body in re.split(r"(?m)^-spec ", source.read_text())[1:]:
            name = body.partition("(")[0]
            arity = CONTROLS[PAIRS[name]][0]
            probe = directory / f"probe_{name}.ebi"
            probe.write_text(f"-module({probe.stem}).\n-export([{name}/{arity}]).\n\n-spec {body}")
            yield probe, name


def check_entry(entry, name):
    arity, width, _ = CONTROLS[PAIRS.get(name, name)]
    scalar = {"alignment": 4, "bytes": 4, "passing": "scalar", "type": "ebi:i32()"}
    result = {"alignment": width, "bytes": width, "passing": "caller-owned result slot",
              "type": {1: "true | false", 4: "ebi:i32()", 8: "ebi:i64()"}[width]}
    check(entry["visibility"] == "external" and entry["tagged"] is False
          and entry["parameters"] == [scalar] * arity and entry["payload"] == result, entry)


def read_entries(tools, base, report):
    abi = json.loads(base.with_suffix(".abi.json").read_text())
    check(abi["compiler"].startswith("LLVM 21.1.") and abi["cpu"] == "x86-64"
          and abi["target"] == "x86_64-unknown-linux-gnu"
          and abi["optimization"] == report["optimization"], base)
    check(abi["status"]["ok"] == 0 and abi["status"]["badarg"] == 2
          and abi["runtime_imports"] == [] and abi["resource_context"] is False, base)
    if not tools.baseline:
        options = abi["variant_options"]
        for key, value in report["variant_options"].items():
            check(options[key] is value, (base, key, options))
    report["compiler"] = abi["compiler"]
    opt = json.loads(base.with_suffix(".opt.json").read_text())
    stages = {stage: {r["symbol"]: ir_cost(r) for r in opt[stage]} for stage in ("before", "after")}
    machine = machine_code(tools, base.with_suffix(".o"))
    for entry in abi["entries"]:
        name = entry["function"].split(":")[1].split("/")[0]
        check_entry(entry, name)
        symbol = entry["symbol"]
        check(name not in report["native"], name)
        report["native"][name] = {"symbol": symbol, **machine[symbol],
                                  **{k: v[symbol] for k, v in stages.items()}}


def run_level(tools, directory, level, layout, normalize):
    directory.mkdir(parents=True, exist_ok=True)
    coverage = directory / "coverage.json"
    coverage.unlink(missing_ok=True)
    switches = []
    if not tools.baseline:
        if not layout:
            switches.append("--no-variant-layout")
        if not normalize:
            switches.append("--no-monad-normalization")
    flags = (*TARGET, f"-O{level}", *switches, *REPORTS)
    native, rejected, mutations = {}, {}, {}
    report = {"optimization": level, "flags": flags, "native": native,
              "diagnostic_only": rejected, "negative_controls": mutations}
    if not tools.baseline:
        report["variant_options"] = {"layout": layout, "normalize": normalize, "inline": True}
    objects = []
    for source, probe in units(directory, layout):
        base = directory / source.stem
        reason = LEGACY.get(probe)
        result = command(tools.ebi, "build", source, *flags, "-o", directory, rejection=reason)
        core, marker, runtime = result.stdout.partition("runtime-core entry=")
        check(core and marker and runtime, (source, "missing Core dump"))
        base.with_suffix(".core").write_text(core)
        base.with_suffix(".runtime").write_text(marker + runtime)
        if reason:
            rejected[probe] = result.stderr.strip()
        else:
            read_entries(tools, base, report)
            objects.append(base.with_suffix(".o"))
    check(set(rejected) == (set() if layout else set(LEGACY)), rejected)
    check(native.keys() == (CONTROLS.keys() | PAIRS.keys()) - rejected.keys(), native.keys())

    if level >= 2:
        obj = directory / "local_cost.o"
        command(tools.cxx, "-std=c++20", "-fPIC", "-fno-lto", "-fno-builtin-malloc",
                "-fno-builtin-free", f"-O{level}", "-c", SOURCES / "local_cost.cpp", "-o", obj)
        objects.append(obj)
        mutations.update(machine_code(tools, obj))
        check(mutations.keys() == NEGATIVE.keys(), mutations.keys())
    so = directory / "local.so"
    command(tools.cxx, "-shared", "-fno-lto", "-Wl,--no-undefined", *objects, "-o", so)
    library = c.CDLL(str(so))
    for name, entry in native.items():
        entry["reference"] = PAIRS.get(name, name)
        entry.update(execute(library, entry["symbol"], entry["reference"]))
    for name, entry in mutations.items():
        entry["reference"] = "choose"
        entry.update(execute(library, name, entry["reference"]))
    for name, entry in {**native, **mutations}.items():
        direct = native[entry["reference"]]
        check(entry["output_sha256"] == direct["output_sha256"], (name, entry["reference"]))
    if level >= 2:
        audit_costs(native, mutations)
    coverage.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    samples = sum(entry["samples"] for entry in native.values())
    print(f"{directory.parent.name} O{level}  {len(native)} native entries including "
          f"{len(CONTROLS)} controls, {samples} sample calls, {len(rejected)} diagnostic-only, "
          f"{len(mutations)} cost mutations")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi")
    parser.add_argument("cxx")
    parser.add_argument("objdump")
    parser.add_argument("--baseline", action="store_true",
                        help="exercise the frozen compiler without passing the new flags")
    tools = parser.parse_args()
    root = Path.cwd() / "variant-local-evidence"
    modes = [(False, False)] if tools.baseline else itertools.product((True, False), repeat=2)
    for layout, normalize in modes:
        mode = "baseline" if tools.baseline else f"layout-{int(layout)}-normalize-{int(normalize)}"
        for level in range(4):
            run_level(tools, root / mode / f"O{level}", level, layout, normalize)


if __name__ == "__main__":
    main()
