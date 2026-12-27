#!/usr/bin/env python3
"""C03. Compare exclusive byte views across native optimization and inlining modes."""

import argparse
from collections import Counter
import json
from pathlib import Path
import re
from tempfile import TemporaryDirectory

from llvm_host import Host, check


SOURCE = Path(__file__).resolve().parent / "placement/mutable_views.ebi"
WRAP = tuple("-Wl,--wrap=ebi_rt_v1_" + name for name in
             ("write", "check_range", "arena_alloc", "arena_close", "drop"))


def audit(out, abi, level, inline):
    check(abi["abi"] == "ebi-test-v1+resources-v1" and abi["optimization"] == level
          and abi["variant_options"]["inline"] == inline, out)
    entries = {e["function"]: e for e in abi["entries"]}
    expected = {"extent/2", "nested/4", "owned/4", "paired/1", "regional/4", "recover/1"}
    external = {name for name, entry in entries.items() if entry["visibility"] == "external"}
    check(external == {"mutable_views:" + name for name in expected}, entries)
    for name in ("owned", "regional", "nested"):
        entry = entries[f"mutable_views:{name}/4"]
        check(entry["tagged"] and entry["payload"]["type"] == "ok"
              and entry["payload"]["bytes"] == 4 and
              [p["type"] for p in entry["parameters"]] == ["integer()"] * 3 + ["ebi:u8()"], entry)
    loans = {e["function"] for e in abi["ownership"]
             if e["action"] == "write" and e["origin"] == "ebi_slice:checked_sub_mut"}
    check(external <= loans, loans)
    # Neither the checked helper nor the private fixed-length helper should
    # acquire a native pointer-and-length signature, even with --no-inline.
    helpers = (entries["mutable_views:change/3"], entries["mutable_views:stamp/2"])
    for entry, view in zip(helpers, ("ebi:slice(ebi:u8())", "ebi:slice(3, ebi:u8())")):
        arg = entry["parameters"][0]
        check(entry["visibility"] == "internal" and arg["ownership"] == "borrow_mut"
              and arg["type"] == f"ebi:borrow_mut({view})"
              and arg["passing"] == "opaque handle, byte offset and count"
              and arg["bytes"] == 24 and arg["stride"] == 1, entry)
    operations = {op["operation"] for op in abi["operations"]}
    check({"ebi_slice:checked_sub_mut", "ebi_slice:put", "ebi_slice:get"} <= operations, operations)
    imports = set(abi["runtime_imports"])
    required = {"ebi_rt_v1_check_range", "ebi_rt_v1_write", "ebi_rt_v1_load_u8",
                "ebi_rt_v1_drop", "ebi_rt_v1_arena_close"}
    copies = {"ebi_rt_v1_read", "ebi_rt_v1_freeze", "ebi_rt_v1_copy", "ebi_rt_v1_release_binary"}
    check(required <= imports and not copies & imports, imports)
    for kind in ("before.ll", "ll"):
        ir = (out / f"mutable_views.{kind}").read_text()
        check("inttoptr" not in ir and all(f"@{name}(" in ir for name in required)
              and not any(f"@{name}(" in ir for name in copies), (out, kind))
        for entry in helpers:
            symbol = re.escape(entry["symbol"])
            if kind == "before.ll":
                params, = re.findall(rf"^define internal .*@{symbol}\((.*)\)", ir, re.MULTILINE)
                check([p.split()[0] for p in params.split(",")][:5] ==
                      ["ptr", "ptr", "i64", "i64", "i64"], params)
            if not inline:
                check(re.search(rf"\bcall\b.*@{symbol}\(", ir), (out, kind, symbol))


def run(host, driver, source, out, level, inline, error=None):
    flags = () if inline else ("--no-inline",)
    host.run(host.ebi, "build", source, f"-O{level}", *flags, "--emit-llvm", "-o", out)
    abi = json.loads((out / "mutable_views.abi.json").read_bytes())
    if not error:
        audit(out, abi, level, inline)
    runner = out / "run"
    host.link(runner, driver, out / "mutable_views.o", flags=WRAP)
    return host.run(runner, str(abi["atoms"]["bounds"]), str(abi["atoms"]["ok"]), error=error)


def controls(host, driver, root):
    # The changed helpers remain well typed. Observe the actual writes so a
    # wrong absolute offset cannot pass by still returning the expected tag.
    for name, old, new, error in (
        ("shift", "ebi_slice:put(S, 2, V)", "ebi_slice:put(S, 1, V)", "wrong write operands"),
        ("skip_index", "change(S, I, V) -> ebi_slice:put(S, I, V)",
         "change(S, I, V) -> ebi_slice:put(S, 0, V)", "unexpected write"),
    ):
        mutant = root / name / SOURCE.name
        mutant.parent.mkdir()
        text = SOURCE.read_text()
        check(text.count(old) == 1, old)
        mutant.write_text(text.replace(old, new))
        run(host, driver, mutant, mutant.parent / "out", 3, False, error)
    print("PASS detected a displaced child write and a suppressed index check")


def execute(host, root, probe):
    if probe:
        out = root / "probe"
        error = host.run(probe, SOURCE, out, "-O2",
                         error="an exclusive byte slice requires a checked internal caller")
        check("E_LLVM_UNSUPPORTED" in error and not (out / "mutable_views.o").exists(), error)
    driver = root / "driver.o"
    host.compile(SOURCE.with_suffix(".cpp"), driver)
    reference = None
    for level in range(4):
        for inline in (True, False):
            mode = f"O{level}" + ("" if inline else "-no-inline")
            trace = run(host, driver, SOURCE, root / mode, level, inline)
            rows = [tuple(map(int, line.split())) for line in trace.splitlines()]
            # Each writable source covers 16 offsets, counts and indices, all
            # seven runtime write faults, then four successful byte values.
            counts = Counter(row[0] for row in rows)
            writes = 16 ** 3 + 7 + 4
            check(counts == {0: writes, 1: writes, 2: writes, 3: 16 ** 2, 4: 10, 5: 16},
                  (mode, counts))
            check(reference is None or trace == reference, mode)
            reference = trace
            print(f"PASS {mode} compared {len(rows)} calls and owner exits")
    controls(host, driver, root)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("--probe")
    options, args = parser.parse_known_args()
    ebi, cxx, runtime, sanitize, *link = args
    with TemporaryDirectory(prefix="mutable-slices-") as tmp:
        host = Host([ebi, cxx, runtime, sanitize, tmp, *link], strict=True)
        execute(host, Path(tmp), options.probe)
