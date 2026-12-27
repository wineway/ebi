"""Check native typed cells across receive, yield and non-tail child calls."""

from collections import Counter
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_frames import validate_frames
from llvm_host import Host, check


SOURCE = Path(__file__).resolve().parent / "placement/cell_waits.ebi"
PARK = "ebi_10_cell_waits_park_2"
EXPIRE = "ebi_10_cell_waits_expire_1"
CHILD = "ebi_10_cell_waits_child_1"
PARENT = "ebi_10_cell_waits_parent_2"
TWICE = "ebi_10_cell_waits_twice_2"
LATER = "ebi_10_cell_waits_later_1"


def inventory(abi, runtime, ir):
    validate_frames(abi, ir)
    sites = {loc: int(node) for node, loc in re.findall(
        rf"\] (?:call |receive ).*? value=(\d+) .* ({re.escape(str(SOURCE))}:\d+:\d+)$", runtime, re.M)}

    def callback(site, caller, kind, cleanups, live):
        name = f"{caller}.{kind}.{sites[site['source']]}"
        check(site["callback"] == name and site["value_id"] == sites[site["source"]], site)
        check(site["cleanup_count"] == cleanups and site["live_bytes"] == live, site)
        return name

    receives = {tuple(site["patterns"]): site for site in abi["receives"]}
    check(len(receives) == len(abi["receives"]) == 3, receives)
    ready = callback(receives["ready", "replace"], PARK, "resume", 1, 13)
    expiry = callback(receives["replace",], EXPIRE, "resume", 1, 9)
    check(receives["replace",]["timeout_ms"] == 10 and
          receives["ready", "replace"]["timeout_ms"] is None, receives)
    child = callback(receives["proceed", "divide"], CHILD, "resume", 0, 4)
    (invoke,) = abi["invokes"]
    check(not invoke["tail"] and invoke["function"] == PARENT and invoke["target"] == CHILD, invoke)
    complete = callback(invoke, PARENT, "complete", 1, 17)
    (after,) = (s for s in abi["yields"] if s["callback"].startswith(LATER + "."))
    later = callback(after, LATER, "yield", 0, 4)
    one, two = sorted((s for s in abi["yields"] if s != after), key=lambda s: s["value_id"])
    first = callback(one, TWICE, "yield", 1, 17)
    second = callback(two, first, "yield", 1, 9)

    # Attribute every checked operation to its actual pre-optimization function.
    expected = {PARK: ["alloc"], EXPIRE: ["alloc"], PARENT: ["alloc"], TWICE: ["alloc"],
                ready: ["take", "store", "take"], expiry: ["take", "load", "free"],
                complete: ["load", "store", "take"], later: ["alloc", "take"],
                first: ["load", "store"], second: ["load", "free"]}
    cells = abi["cells"]
    check(Counter((c["function"], c["operation"]) for c in cells) ==
          Counter((fn, op) for fn, ops in expected.items() for op in ops), cells)
    for c in cells:
        check(c["value_id"] == sites[c["source"]] and c["identity"] == "u32" and
              c["widths"] == "4" and c["logical_bytes"] == c["payload"]["alignment"] == 4, c)
    actual = re.findall(r"\] call ebi_heap:(\w+) .*? value=(\d+) ", runtime)
    check(Counter((op, int(n)) for op, n in actual) ==
          Counter((c["operation"], c["value_id"]) for c in cells), actual)
    ids = dict(re.findall(r"^!(\d+) = !\{i32 (\d+)\}$", ir, re.M))
    functions = re.findall(r"^define (?:internal )?i32 @([\w.]+)\([^\n]*\{\n(.*?)^\}",
                           ir, re.M | re.S)
    calls = {}
    for fn, body in functions:
        for match in re.finditer(r"call i32 @ebi_rt_v1_cell_(\w+)\(.*?\), !ebi\.cell !(\d+)", body):
            node = int(ids[match[2]])
            check(node not in calls, match[0])
            calls[node] = (fn.removesuffix(".owned"), match[1], match[0])
    check(len(calls) == len(cells), calls)
    for c in cells:
        check(calls[c["value_id"]][:2] == (c["function"], c["operation"]), c)
    return (ready, child, first, second, later, invoke["start"], complete), calls.values()


def mutations(ir, callbacks, calls):
    ready, child, first, second, later, start, complete = callbacks

    def change(old, new):
        check(old != new and ir.count(old) == 1, old)
        return ir.replace(old, new)

    def line(pattern):
        (found,) = re.findall(pattern, ir, re.M)
        return found

    def operation(caller, op):
        return next(text for fn, kind, text in calls if fn == caller and kind == op)

    # The exported entry must forward the right caller slot and every argument.
    entry = line(rf"call i32 @{PARK}\.owned\(.*\)")
    yield "wrong-entry", change(entry, entry.replace(PARK, TWICE))
    yield "wrong-arguments", change(entry, re.sub(r"(i32 %\w+), (i32 %\w+)\)", r"\2, \1)", entry))

    # Keep each individual edit well typed. A parser error must never count
    # as rejection by the independent correspondence check.
    for name, target in [("receive", ready), ("yield", first), ("nested-yield", second),
                         ("invoke-start", start), ("invoke-complete", complete)]:
        yield "missing-" + name, change("ptr @" + target + ("," if target == start else ")"),
                                        "ptr null" + ("," if target == start else ")"))
    yield "other-receive", change(f"ptr @{ready})", f"ptr @{child})")
    yield "other-yield", change(f"ptr @{second})", f"ptr @{later})")
    yield "other-child", change(f"call i32 @{CHILD}(", f"call i32 @{LATER}(")
    yield "wrong-ready", change(f"call i32 @{ready}(", f"call i32 @{child}(")
    direct = line(rf"call i32 @{re.escape(ready)}\(.*\)")
    yield "wrong-selection", change(direct, re.sub(r"i32 %\w+\)", "i32 0)", direct))
    yield "wrong-state", change(direct, re.sub(r"ptr %[-\w.]+, i32 ", "ptr null, i32 ", direct))
    # Move the work into an unregistered function with a plausible name.
    header = line(rf"^define internal i32 @{re.escape(ready)}\(.*\{{")
    spare = header.replace(ready, ready.rsplit(".", 1)[0] + ".999999")
    yield "unregistered-copy", change(header, header + "\n  ret i32 0\n}\n\n" + spare)

    take = operation(ready, "take")
    yield "drop-id", change(take, take.split(", !ebi.cell")[0])
    yield "wrong-operation", change(take, take.replace("cell_take", "cell_load"))
    yield "omit-free", change(operation(second, "free"), "add i32 0, 0")
    # Swap the IDs of two loads of the same type. Even within a single
    # Ebi function they cannot cross a second suspension.
    for label, owner in [("same-owner", first), ("other-owner", complete)]:
        a = operation(owner, "load")
        b = operation(second, "load")
        left, right = a.rsplit("!", 1)[1], b.rsplit("!", 1)[1]
        swapped = change(a, a.rsplit("!", 1)[0] + "!" + right)
        yield "swap-" + label, swapped.replace(b, b.rsplit("!", 1)[0] + "!" + left)
    layout = re.search(r"ptr @([\w.]+)\)", operation(complete, "load"))[1]
    descriptor = line(rf"^@{re.escape(layout)} = .*")
    yield "wrong-layout", change(descriptor, descriptor.replace("i32 4, i64 4", "i32 1, i64 4"))


def run(host, probe):
    obj = host.out / "host.o"
    host.compile(SOURCE.with_suffix(".cpp"), obj)
    for level in range(4):
        opt = f"-O{level}"
        batch = host.out / f"O{level}"
        runtime = host.run(host.ebi, "build", SOURCE, "--dump-runtime", "--emit-llvm", opt, "-o", batch)
        abi = json.loads((batch / "cell_waits.abi.json").read_text())
        check(abi["stage"] == "relocatable ELF" and abi["optimization"] == level and
              abi["status"]["waiting"] == 13 and
              abi["cell_validation"] == "checked IR descriptors and reproduced ELF, runtime unbound",
              abi["cell_validation"])
        path = batch / "cell_waits.before.ll"
        ir = path.read_text()
        callbacks, calls = inventory(abi, runtime, ir)
        exe = batch / "host"
        host.link(exe, obj, batch / "cell_waits.o")
        check(host.run(exe).strip() == "cell waits passed", opt)
        host.run(probe, SOURCE, path, opt, "--verify-cell-ir")
        if level == 0:
            for name, altered in mutations(ir, callbacks, calls):
                check(ir != altered, name)
                edited = host.out / f"{name}.ll"
                edited.write_text(altered)
                host.run(probe, SOURCE, edited, opt, "--verify-cell-ir", error="E_CELL_ARTIFACT:")
        print(opt, "verified cell operations, resumed results and cleanup on both stack modes")


if __name__ == "__main__":
    ebi, probe, cxx, runtime, sanitize, *link = sys.argv[1:]
    with TemporaryDirectory(prefix="ebi-cell-waits-") as root:
        run(Host([ebi, cxx, runtime, sanitize, root, *link]), probe)
