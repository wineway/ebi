"""PH07–PH11. Trace allocation sites to LLVM calls and execute the resulting objects."""

from collections import Counter
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check

SOURCE = Path(__file__).resolve().parent / "placement" / "memory.ebi"
EXAMPLE = SOURCE.parents[2] / "examples" / "heap" / "placement.ebi"


def allocation_sites():
    # Expected checked operation and V1 entry for each spelling in the fixture.
    entries = {
        "heap:new": ("ebi_heap:alloc", "cell_alloc"),
        "ebi_heap:alloc": ("ebi_heap:alloc", "cell_alloc"),
        "heap:alloc": ("ebi_mem:alloc_uninit", "alloc_uninit"),
        "heap:zalloc": ("ebi_mem:alloc", "alloc"),
        "arena:alloc": ("ebi_mem:alloc_uninit", "arena_alloc_uninit"),
        "arena:zalloc": ("ebi_mem:alloc", "arena_alloc"),
    }
    sites = {}
    for number, line in enumerate(SOURCE.read_text().splitlines(), 1):
        match = re.search(r"\b((?:ebi_heap|ebi_mem|heap|arena):(?:new|z?alloc))\(([^)]*)\)", line)
        if match:
            name, args = match.groups()
            if name == "ebi_mem:alloc":
                name = "arena:zalloc" if "," in args else "heap:zalloc"
            sites[f"{SOURCE}:{number}:{match.start() + 1}"] = entries[name]
    return sites


def artifacts(out, level):
    def report(kind):
        return json.loads((out / f"memory.{kind}.json").read_text())

    abi, costs, opt = map(report, ("abi", "allocation", "opt"))
    check(abi["resource_context"] and abi["optimization"] == level, abi["abi"])
    check(abi["object_bytes"] == (out / "memory.o").stat().st_size, level)
    for key in ("operations", "runtime_imports", "cells"):
        check(abi[key] == costs[key] == opt[key], key)
    check(abi["ownership"] == costs["ownership"], level)
    checks = {"badarith": 1, "badarg": 2, "match": 3, "resource_trap": 7, "closed": 9}
    check(checks.items() <= abi["status"].items(), abi["status"])
    check(Counter(c["operation"] for c in abi["cells"]) == {"alloc": 2, "take": 2}, abi["cells"])
    for cell in abi["cells"]:
        check((cell["identity"], cell["widths"], cell["logical_bytes"]) == ("u32", "4", 4), cell)

    sites = allocation_sites()
    expected = Counter()
    for op in abi["operations"]:
        if op["operation"] in ("ebi_heap:alloc", "ebi_mem:alloc", "ebi_mem:alloc_uninit"):
            name, entry = sites.pop(op["source"])
            check(op["operation"] == name and f"ebi_rt_v1_{entry}" in abi["runtime_imports"], op)
            expected[op["function"], entry] += 1
    check(not sites, sites)
    joins = {"ebi_6_memory_joined_4", "ebi_6_memory_joined_reply_2"}
    for suffix in ("before.ll", "ll"):
        text = (out / f"memory.{suffix}").read_text()
        actual = Counter()
        for symbol, body in re.findall(r"^define [^\n]+@(\w+)\((.*?)^}", text, re.M | re.S):
            for entry in re.findall(r"call i32 @ebi_rt_v1_((?:cell_|arena_)?alloc(?:_uninit)?)\(", body):
                actual[symbol, entry] += 1
            if suffix == "before.ll" and symbol in joins:
                # Both writes are present, but only one continuation reads after the join.
                check(body.count("@ebi_rt_v1_write(") == 2 and body.count("@ebi_rt_v1_read(") == 1,
                      (symbol, level))
        check(actual == expected, (level, suffix, actual - expected, expected - actual))
    return [str(abi["atoms"][tag]) for tag in ("enomem", "system_limit", "bounds")]


def reject_mixed_status(host, out, level):
    # A literal atom or tagged error does not carry a command's status ABI.
    source = host.out / "memory.ebi"
    published = {p.name: p.read_bytes() for p in out.iterdir()}
    write = "ebi_mem:write(B, 0, <<7>>)"
    unsupported = "selection requires scalar values or a single native record layout"
    for left, right, reason in ((write, "ok", unsupported),
                                ("ok", write, "incompatible scalar selection"),
                                (write, "{error, bounds}", unsupported),
                                ("{error, bounds}", write, unsupported)):
        source.write_text(f"""-module(memory).
-export([joined/1]).
-spec joined(boolean()) -> ok.
joined(F) ->
    {{ok, B}} = heap:alloc(4),
    ok = case F of true -> {left}; false -> {right} end,
    ok.
""")
        host.run(host.ebi, "check", source)
        message = host.run(host.ebi, "build", source, f"-O{level}", "--emit-llvm",
                           "--allocation-report", "--opt-report", "-o", out,
                           error="E_LLVM_UNSUPPORTED")
        check(reason in message, message)
        check({p.name: p.read_bytes() for p in out.iterdir()} == published, out)


def execute(host):
    driver = host.out / "driver.o"
    host.compile(SOURCE.with_suffix(".cpp"), driver)
    for level in range(4):
        out = host.out / f"O{level}"
        host.run(host.ebi, "build", SOURCE, "--backend", "llvm", f"-O{level}", "--emit-llvm",
                 "--allocation-report", "--opt-report", "-o", out)
        tags = artifacts(out, level)
        reject_mixed_status(host, out, level)
        example = host.out / f"example{level}"
        host.run(host.ebi, "build", EXAMPLE, f"-O{level}", "-o", example)
        abi = json.loads((example / "placement.abi.json").read_text())
        tags.append(str(abi["atoms"]["enomem"]))
        runner = out / "runner"
        host.link(runner, driver, out / "memory.o", example / "placement.o",
                  flags=["-Wl,--wrap=ebi_rt_v1_drop"])
        check(host.run(runner, *tags).strip() == "ok", level)


if __name__ == "__main__":
    ebi, cxx, runtime, sanitize, *link = sys.argv[1:]
    with TemporaryDirectory(prefix="placement-memory-") as tmp:
        execute(Host([ebi, cxx, runtime, sanitize, tmp, *link], strict=True))
