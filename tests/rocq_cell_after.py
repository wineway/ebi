"""RI6. Observe explicit cell cleanup before delivery or rethrow on the native ABI."""

import argparse
from itertools import product
import json
import os
from pathlib import Path
import re
import shutil

from llvm_host import Host, check


parser = argparse.ArgumentParser(allow_abbrev=False)
parser.add_argument("--probe", required=True)
parser.add_argument("--faults", required=True)
options, args = parser.parse_known_args()
host = Host(args, strict=True)
faults = Host([*args[:2], options.faults, *args[3:]], strict=True)
source = Path(__file__).resolve().parent / "rocq/cell_after.ebi"
work = host.out.resolve()
wrap = tuple("-Wl,--wrap=ebi_rt_v1_" + name for name in
             ("cell_alloc", "cell_load", "cell_free", "drop"))
columns = ("checked condition x divisor allocation load status result calls frees "
           "releases copied_bytes charged_bytes")
os.environ["EBI_ROCQ"] = os.environ["EBI_ROCQCHK"] = str(work / "absent")


def audit_flow(dump):
    body = dump.split("  function cell_after:guarded/2 ")[1].split("  function cell_after:run/2")[0]
    check(body.count("cleanup scope") == 1 and "cleanup scope v3 resource=1 exit=exception" in body,
          body)
    points = dict(re.findall(r"^    flow (\d+) (.+)$", body, re.MULTILINE))

    def point(prefix):
        number, = (key for key, row in points.items() if row.startswith(prefix))
        return number

    def edge(start, label, end):
        row = points[point(start)]
        check(f"{label}={point(end)}" in row.split(), (row, end))

    # A rejected allocation never enters the finalizer. Once acquired, every
    # outcome saves the pending value or exception across the same free.
    edge("eval v7 ", "exception", "unwind")
    edge("eval v7 ", "resume", "match v3 read=[v7]")
    edge("match v3 ", "failure", "unwind")
    normal = "pending v9 read=[v9] write=[p9]"
    exceptional = "pending v9 write=[p9]"
    edge("result v9 ", "next", normal)
    edge("eval v12 ", "exception", exceptional)
    edge("eval v11 ", "exception", exceptional)
    edge(normal, "success", "eval v18 ")
    edge(exceptional, "exception", "eval v18 ")
    edge("eval v18 read=[b3]", "next", "eval v17 read=[v18]")
    edge("eval v17 ", "resume", "discard v17 ")
    edge("eval v17 ", "exception", "unwind")
    edge("discard v17 ", "next", "resume v9 read=[p9]")
    edge("resume v9 ", "deliver", "return v9 ")
    edge("resume v9 ", "rethrow", "unwind")


def audit_reports(batch, checked, level):
    def report(kind):
        return json.loads((batch / f"cell_after.{kind}.json").read_bytes())

    abi = report("abi")
    profile = "ebi-checked-probe-v1" if checked else "ebi-test-v1"
    check(abi["abi"] == profile + "+resources-v1+cells-v1" and abi["optimization"] == level
          and "reproduced ELF, runtime unbound" in abi["cell_validation"], batch)
    names = ("ok", "badarith", "match", "resource_trap", "resource_enomem", "resource_system_limit")
    check([abi["status"][name] for name in names] == [0, 1, 3, 7, 11, 12], abi["status"])
    entries = {e["function"]: e for e in abi["entries"]}
    guarded, run = entries["cell_after:guarded/2"], entries["cell_after:run/2"]
    check(guarded["visibility"] == ("test-hidden" if checked else "internal")
          and run["visibility"] == "external", entries)
    for entry in (guarded, run):
        check(not entry["tagged"] and len(entry["parameters"]) == 2
              and entry["payload"]["passing"] == "caller-owned result slot"
              and all(p["type"] == "ebi:u32()" and p["bytes"] == 4
                      for p in [*entry["parameters"], entry["payload"]]), entry)
    events = [(e["action"], e["origin"], e["value_id"], e["resource_id"]) for e in abi["ownership"]]
    check(events == [
        ("acquire", "ebi_heap:alloc", 7, 1),
        ("read", "ebi_heap:load", 13, 1),
        ("move", "ebi_heap:free", 18, 1),
        ("drop", "exception", 3, 1),
    ] and all(e["function"] == guarded["function"] for e in abi["ownership"]), events)
    after, = (e for e in abi["operations"] if e["operation"] == "try/after")
    check(after["function"] == guarded["symbol"] and after["value_id"] == 9
          and after["path"] == "preserve pending result or exception", after)
    division, = (e for e in abi["operations"] if e["operation"] == "div")
    check(division["function"] == guarded["symbol"] and division["value_id"] == 11
          and division["source"].endswith("cell_after.ebi:8:26"), division)
    sites = {"alloc": (7, "7:14"), "load": (12, "8:9"), "free": (17, "8:38")}
    check({e["operation"] for e in abi["cells"]} == set(sites), batch)
    check({"ebi_rt_v1_cell_" + op for op in sites} <= set(abi["runtime_imports"]), batch)
    for e in abi["cells"]:
        value, location = sites[e["operation"]]
        check(e["function"] == guarded["symbol"] and e["abi"] == 1 and e["identity"] == "u32"
              and e["logical_bytes"] == 4 and e["widths"] == "4" and e["payload"]["alignment"] == 4
              and e["value_id"] == value and e["source"].endswith("cell_after.ebi:" + location), e)
    allocation, layout, opt = map(report, ("allocation", "layout", "opt"))
    check(all(r["cells"] == abi["cells"] for r in (allocation, layout, opt))
          and layout["entries"] == abi["entries"] and allocation["ownership"] == abi["ownership"]
          and allocation["operations"] == opt["operations"] == abi["operations"], batch)


def compile_module(batch, checked, level):
    flag = f"-O{level}"
    if checked:
        dump = host.run(options.probe, source, batch, flag)
        host.run(options.probe, source, batch / "cell_after.before.ll", flag, "--verify-cell-ir")
        host.run(options.probe, source, batch, flag, "--verify-only")
        host.run(options.probe, source, batch, flag, "--verify-batch")
    else:
        dump = host.run(host.ebi, "build", source, flag, "--dump-runtime", "--emit-llvm",
                        "--allocation-report", "--layout-report", "--opt-report", "-o", batch)
    audit_flow(dump)
    audit_reports(batch, checked, level)
    return batch / "cell_after.o"


def driver(checked, injected):
    obj = work / f"host-{int(checked)}-{int(injected)}.o"
    flags = ["-DEBI_CHECKED_PROBE"] if checked else []
    if injected:
        flags.append("-DEBI_RT_TESTING")
    host.compile(source.with_suffix(".cpp"), obj, *flags)
    return obj


def negative_controls():
    # Both programs remain legal. The first still releases the cell, but by
    # implicit drop. The second preserves ownership and changes the result.
    original = source.read_text()
    for name, old, new, error in (
        ("drop", "after ebi_heap:free(C)", "after ok", "unexpected implicit drop"),
        ("divisor", "div N", "div 1", "wrong pending result"),
    ):
        batch = work / name
        batch.mkdir(exist_ok=True)
        mutant = batch / source.name
        check(original.count(old) == 1, old)
        mutant.write_text(original.replace(old, new))
        host.run(host.ebi, "build", mutant, "-O3", "-o", batch / "out")
        host.link(batch / "run", drivers[False, False], batch / "out/cell_after.o", flags=wrap)
        host.run(batch / "run", error=error)

    # Substitute each free in turn while leaving the other exits and reports
    # intact. Check each rewritten module independently of batch comparison.
    batch = work / "altered"
    shutil.copytree(work / "checked-O3", batch, dirs_exist_ok=True)
    path = batch / "cell_after.before.ll"
    ir = path.read_text()
    drop, = re.findall(r"call i32 @ebi_rt_v1_drop\([^\n]+", ir)
    frees = list(re.finditer(r"call i32 @ebi_rt_v1_cell_free\([^\n]+", ir))
    check(len(frees) > 1, path)
    for free in frees:
        path.write_text(ir[:free.start()] + drop + ir[free.end():])
        host.run(options.probe, source, path, "-O3", "--verify-cell-ir",
                 error="E_CELL_ARTIFACT: exit skips after v17")

    # The release is correct, but the value or exception delivered after it
    # no longer agrees with the checked computation.
    mismatch = "E_CELL_ARTIFACT: missing or inconsistent checked artifact "
    for old, new in ((r"  ret i32 1\n", "  ret i32 0\n"),
                     (r"store i32 %\d+, ptr %out", "store i32 0, ptr %out")):
        changed = re.sub(old, new, ir, count=1)
        check(ir != changed, old)
        path.write_text(changed)
        host.run(options.probe, source, batch, "-O3", "--verify-batch", error=mismatch + path.name)
    path.write_text(ir)
    obj = batch / "cell_after.o"
    saved = obj.read_bytes()
    check(b"ebi_rt_v1_cell_free" in saved, obj)
    obj.write_bytes(saved.replace(b"ebi_rt_v1_cell_free", b"ebi_rt_v1_cell_take"))
    host.run(options.probe, source, batch, "-O3", "--verify-only", error=mismatch + obj.name)
    obj.write_bytes(saved)
    host.run(options.probe, source, batch, "-O3", "--verify-batch")
    print("PASS detected implicit cleanup, a changed quotient, and altered IR and ELF")


drivers = {(c, f): driver(c, f) for c, f in product((False, True), repeat=2)}
words = (0, 1, 2, 3, 65537, (1 << 31) - 1, 1 << 31, (1 << 32) - 2, (1 << 32) - 1)
matrix = set(product(range(2), range(10), words, words))
previous = None
for level in range(4):
    traces = {}
    for checked in (False, True):
        batch = work / (("checked" if checked else "native") + f"-O{level}")
        obj = compile_module(batch, checked, level)
        for injected, runtime in ((False, host), (True, faults)):
            exe = work / (batch.name + ("-faults" if injected else "-production"))
            runtime.link(exe, drivers[checked, injected], obj, flags=wrap)
            text = runtime.run(exe)
            exe.with_suffix(".txt").write_text(columns + "\n" + text)
            traces[checked, injected] = [tuple(map(int, row.split())) for row in text.splitlines()]

    reference = traces[True, True]
    check(len(reference) == len(matrix) and {r[:4] for r in reference} == matrix, level)
    check([r[1:] for r in reference if r[0]] == [r[1:] for r in reference if not r[0]], level)
    check({(r[5], r[6]) for r in reference if r[3] == 0} ==
          {(-1, 3), (0, 1), (7, 7), (1, 11), (2, 12)}, level)
    for (checked, injected), rows in traces.items():
        check(rows == [r for r in reference if (checked or not r[0]) and
                       (injected or r[1] < 4)], (level, checked, injected))
    check(previous is None or previous == reference, level)
    previous = reference
    print(f"PASS -O{level} compared {sum(map(len, traces.values()))} protected cell calls")

negative_controls()
