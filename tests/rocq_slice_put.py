"""RI6. Compare checked slice writes and the public caller that freezes the owner."""

import argparse
from itertools import product
import json
import os
from pathlib import Path

from llvm_host import Host, check


parser = argparse.ArgumentParser(allow_abbrev=False)
parser.add_argument("--probe", required=True)
parser.add_argument("--faults", required=True)
options, args = parser.parse_known_args()
host = Host(args, strict=True)
faults = Host([*args[:2], options.faults, *args[3:]], strict=True)
source = Path(__file__).resolve().parent / "rocq/slice_put.ebi"
work = host.out.resolve()
wrap = tuple("-Wl,--wrap=ebi_rt_v1_" + op for op in
             ("alloc", "check_range", "write", "drop", "freeze"))
columns = ("input fault offset count index value range_status write_status entry_status "
           "drops freezes snapshots copied_bytes charged_bytes")
os.environ["EBI_ROCQ"] = os.environ["EBI_ROCQCHK"] = str(work / "absent")


def compile_module(src, batch, checked, level):
    flag = f"-O{level}"
    if checked:
        host.run(options.probe, src, batch, flag)
    else:
        host.run(host.ebi, "build", src, flag, "--emit-llvm", "-o", batch)
    return batch / "slice_put.o"


def audit(batch, checked, level):
    abi = json.loads((batch / "slice_put.abi.json").read_bytes())
    profile = "ebi-checked-probe-v1" if checked else "ebi-test-v1"
    check(abi["abi"] == profile + "+resources-v1" and abi["optimization"] == level, batch)
    check(abi["atoms"]["bounds"] == 16 and abi["atoms"]["ok"] == 17, abi["atoms"])
    names = ("badarg", "match", "resource_trap", "not_owner", "closed",
             "resource_enomem", "resource_system_limit")
    check([abi["status"][name] for name in names] == [2, 3, 7, 8, 9, 11, 12], abi["status"])
    entries = {e["function"]: e for e in abi["entries"]}
    put, run = entries["slice_put:put/5"], entries["slice_put:run/4"]
    owner, *args = put["parameters"]
    check(put["visibility"] == ("test-hidden" if checked else "internal") and put["tagged"]
          and put["payload"]["type"] == "ok" and put["payload"]["bytes"] == 4
          and owner["ownership"] == "borrowed" and owner["passing"] == "opaque handle"
          and owner["type"] == "ebi:borrow_mut(ebi_mem:buffer())", put)
    check(run["visibility"] == "external" and not run["tagged"]
          and run["payload"]["release"] == "ebi_rt_v1_release_binary"
          and args == run["parameters"]
          and [a["type"] for a in args] == ["ebi:u64()"] * 3 + ["ebi:u8()"], run)
    events = [(e["function"], e["action"], e["origin"], e["value_id"]) for e in abi["ownership"]]
    check(events == [
        ("slice_put:put/5", "acquire", "argument 1", 1),
        ("slice_put:put/5", "write", "ebi_slice:checked_sub_mut", 8),
        ("slice_put:run/4", "acquire", "ebi_mem:alloc", 32),
        ("slice_put:run/4", "write", "slice_put:put/5", 37),
        ("slice_put:run/4", "move", "ebi_mem:freeze", 43),
        ("slice_put:run/4", "drop", "exception", 28),
    ] and all(e["resource_id"] == 1 for e in abi["ownership"]), events)
    view, write = (op for op in abi["operations"] if op["function"] == put["symbol"])
    check(view["operation"] == "ebi_slice:checked_sub_mut" and view["value_id"] == 7
          and view["source"].endswith("slice_put.ebi:6:10") and not view["tail"], view)
    check(write["operation"] == "ebi_slice:put" and write["value_id"] == 14
          and write["source"].endswith("slice_put.ebi:7:19") and write["tail"], write)
    ir = (batch / "slice_put.before.ll").read_text()
    body = ir.split("@" + put["symbol"] + "(", 1)[1].split("\n}", 1)[0]
    calls = [line for line in body.splitlines() if "call i32 @ebi_rt_v1_" in line]
    check(len(calls) == 2 and "@ebi_rt_v1_check_range(" in calls[0]
          and "@ebi_rt_v1_write(" in calls[1] and "i64 1)" in calls[1]
          and "inttoptr" not in ir and not abi["updates"], calls)


def driver(checked, injected):
    obj = work / f"host-{int(checked)}-{int(injected)}.o"
    flags = ["-DEBI_CHECKED_PROBE"] if checked else []
    if injected:
        flags.append("-DEBI_RT_TESTING")
    host.compile(source.with_suffix(".cpp"), obj, *flags)
    return obj


def negative_controls():
    # The public entry discards a returned bounds tag. Only the checked
    # invocation can expose a spurious success when no bytes have changed.
    text = source.read_text()
    for checked, name, old, new, error in (
        (False, "swap", "checked_sub_mut(B, O, N)", "checked_sub_mut(B, N, O)",
         "wrong range operands"),
        (False, "index", "ebi_slice:put(S, I, V)", "ebi_slice:put(S, O, V)", "unexpected write"),
        (True, "ignore", "{error,bounds} -> {error,bounds}", "{error,bounds} -> ok",
         "wrong entry status"),
    ):
        batch = work / name
        batch.mkdir(exist_ok=True)
        mutant = batch / source.name
        check(text.count(old) == 1, old)
        mutant.write_text(text.replace(old, new))
        obj = compile_module(mutant, batch / "out", checked, 3)
        host.link(batch / "run", drivers[checked, False], obj, flags=wrap)
        host.run(batch / "run", error=error)
    print("PASS detected swapped view arguments, a changed index, and a suppressed bounds result")


def coverage(rows):
    observed = {r[:6]: r[6:9] for r in rows}
    check(len(observed) == len(rows) and set(observed) == matrix, len(rows))
    # Buffer 2 has initialized bytes in [0,2) and [3,5). Each row records the
    # actual range check, write and entry statuses. A skipped call is -1.
    for inputs, result in (
        ((2, 0, 2, 5, 0, 255), (3, -1, 16)),   # Outside the buffer, also contains a gap.
        ((2, 0, 1, 2, 2, 255), (4, -1, 2)),    # Gap takes precedence over the bad index.
        ((2, 0, 0, 2, 2, 255), (0, -1, 16)),   # Valid view, invalid relative index.
        ((2, 0, 6, 0, 0, 255), (0, -1, 16)),   # Empty view at the end.
        ((2, 0, 3, 2, 1, 255), (0, 0, 0)),     # Gaps on both sides remain outside the view.
        ((2, 7, 0, 2, 1, 183), (0, 7, 7)),     # The write itself failed.
    ):
        check(observed[inputs] == result, (inputs, observed[inputs]))


drivers = {(c, f): driver(c, f) for c, f in product((False, True), repeat=2)}
maximum = (1 << 64) - 1
positions = [*range(8), 1 << 63, maximum - 1, maximum]
matrix = set(product(range(5), [0], positions, positions, positions, [255]))
matrix.update(product(range(5), [0], [3], [2], [1], [0, 127, 128]))
for args in ((0, 2, 1), (1, 2, 0), (1, 2, 2), (2, 5, 0), (5, 0, 0), (maximum, 1, 0)):
    matrix.update((kind, fault, *args, 183) for kind, fault in product(range(5), range(1, 8)))
matrix.update((0, fault, 2, 3, 1, 149) for fault in (8, 9, 10))
matrix.add((0, 10, 5, 1, 0, 149))

previous = None
for level in range(4):
    traces = {}
    for checked in (False, True):
        batch = work / (("checked" if checked else "native") + f"-O{level}")
        obj = compile_module(source, batch, checked, level)
        audit(batch, checked, level)
        for injected, runtime in ((False, host), (True, faults)):
            exe = work / (batch.name + ("-faults" if injected else "-production"))
            runtime.link(exe, drivers[checked, injected], obj, flags=wrap)
            text = runtime.run(exe)
            exe.with_suffix(".txt").write_text(columns + "\n" + text)
            traces[checked, injected] = [tuple(map(int, row.split())) for row in text.splitlines()]

    reference = traces[True, True]
    coverage(reference)
    for (checked, injected), rows in traces.items():
        check(rows == [r for r in reference if (checked or r[0] == 0) and
                       (injected or r[1] in (0, 8))], (level, checked, injected))
    check(previous is None or previous == reference, level)
    previous = reference
    print(f"PASS -O{level} compared {sum(map(len, traces.values()))} slice calls and owner exits")

negative_controls()

# The final expression in the client borrows a local buffer for the call.
# Its cleanup must occur after the call, including on the trap path.
client = source.with_name("aa_editor.ebi")
obj = work / "editor-host.o"
host.compile(client.with_suffix(".cpp"), obj)
for level in range(4):
    target = work / f"tail-O{level}"
    host.run(host.ebi, "build", client, source, "-o", target, f"-O{level}", "--no-inline")
    abi = json.loads((target / "aa_editor.abi.json").read_bytes())
    host.link(target / "editor", obj, target / "aa_editor.o",
              flags=("-Wl,--wrap=ebi_rt_v1_write", "-Wl,--wrap=ebi_rt_v1_drop"))
    host.run(target / "editor", str(abi["atoms"]["ok"]))
print("PASS 2048 final synchronous borrows, caller release after return or exception")
