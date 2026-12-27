#!/usr/bin/env python3
"""Verify explicit yields through the actual LLVM process ABI and scheduler modes."""

from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check

ROOT = Path(__file__).resolve().parents[1]
SOURCE = Path(__file__).resolve().with_suffix("") / "yielding.ebi"
host = Host(sys.argv[1:])
run, EBI, DEST = host.run, host.ebi, host.out
PREFIX = "ebi_8_yielding_"
PUBLIC = {"pause_0": 1, "bound_0": 1, "returned_0": 1, "around_2": 2, "twice_2": 2,
          "slot_2": 2, "via_2": 2, "drain_0": 1, "stages_2": 1, "replace_2": 1}
COLUMNS = """mode status result migrations suspensions resumes cancellations sends receives timeouts
             exit_discards peak_bytes process_pushes process_pops native_pushes native_pops
             sync_entries sync_leaves sync_fallbacks limit_failures slot_exit_reclaims allocations
             frees drops resource_exit_reclaims""".split()
CASES = """pause bound returned around twice short slot cancel_slot delayed queued cancel_child
           stages pending_error cancel_body cancel_after keep keep_error replace replace_error""".split()


def negative(work):
    previous = work / "published"
    previous.mkdir()
    marker = previous / "marker"
    marker.write_text("previous build")

    def deny(module, arity, body, *diagnostics):
        source = work / f"{module}.ebi"
        text = f"-module({module}).\n-export([run/{arity}]).\n" + body
        source.write_text(text)
        pos = text.index("erlang:yield()")
        line, column = text.count("\n", 0, pos) + 1, pos - text.rfind("\n", 0, pos)
        error = run(EBI, "build", source, "--backend", "llvm", "--emit-llvm",
                    "-o", previous, error=": error: ")
        check(any(f"{source.name}:{line}:{column}: error: {diag}" in error
                  for diag in diagnostics), error)
        check(list(previous.iterdir()) == [marker] and marker.read_text() == "previous build",
              f"{module} published partial output")

    target = "E_LLVM_UNSUPPORTED: llvm/linux-x86_64 "
    effect = "E_SUSPEND_EFFECT: erlang:yield/0 requires an effectful body"
    deny("nested", 0, "-spec run() -> boolean().\nrun() -> erlang:yield() =:= true.\n",
         target + "erlang:yield/0 requires a complete statement or a result binding")
    deny("pure", 0, "-check({run/0, [pure]}).\n-spec run() -> ok.\nrun() -> erlang:yield(), ok.\n",
         effect, "E_PURE: effectful or unverified call to erlang:yield")
    deny("guarded", 0, "-spec run() -> ok.\nrun() when erlang:yield() -> ok.\n", effect)
    deny("borrowed", 1, "-spec run(slice(u8())) -> usize().\n"
         "run(S) -> erlang:yield(), ebi_slice:length(S).\n",
         target + "cannot retain a borrowed raw address")


def runtime_flow():
    dump = run(EBI, "check", SOURCE, "--dump-runtime")
    calls = {int(value): source for value, source in
             re.findall(r"call erlang:yield :: true value=(\d+).*?suspend=1 .*?(yielding\.ebi:\d+:\d+)$",
                        dump, re.M)}
    live = {int(value): sorted(map(int, re.findall(r"b(\d+)", refs))) for value, refs in
            re.findall(r"flow \d+ yield v(\d+) .*?live=\[([^\]]*)\] resume=\d+ exception=\d+", dump)}
    check(calls.keys() == live.keys() and len(calls) == SOURCE.read_text().count("erlang:yield()"),
          (calls, live))
    return calls, live


def owner(symbol):
    return symbol.removeprefix(PREFIX).split(".")[0]


def metadata(out, level, flow):
    reports = [json.loads((out / f"yielding.{name}.json").read_text())
               for name in ("abi", "layout", "allocation", "opt")]
    abi = reports[0]
    check(abi["optimization"] == level and abi["resource_context"]
          and abi["stack_abi"] == "ebi-data-stack-v1", "runtime ABI")
    status = {"ok": 0, "badarith": 1, "match": 3, "closed": 9,
              "resource_system_limit": 12, "waiting": 13}
    check(status.items() <= abi["status"].items(), abi["status"])
    imports = {"ebi_rt_v1_" + f for f in ("yield", "receive", "invoke", "process_enter",
               "process_leave", "sync_enter", "sync_leave", "stack_push", "stack_pop",
               "alloc", "free", "drop")}
    check(imports <= set(abi["runtime_imports"]), abi["runtime_imports"])
    for key in ("stack_sites", "stack_selection"):
        check(all(d[key] == abi[key] for d in reports), key)
    check(abi["entries"] == reports[1]["entries"], "entry layouts disagree")
    public = {s["symbol"].removeprefix(PREFIX): s["payload"]["bytes"] for s in abi["entries"]
              if s["visibility"] == "external"}
    check(public == PUBLIC, public)
    make, = (s for s in abi["entries"] if s["symbol"] == PREFIX + "make_2")
    check(make["payload"]["region"] == "caller stack" and
          make["payload"]["offsets"] == [0, 1] and make["payload"]["bytes"] == 2, make)
    sites = Counter((owner(s["symbol"]), s["kind"]) for s in abi["stack_sites"])
    expected = Counter((k, "temporary") for k in ("around_2", "child_2", "slot_2", "stages_2",
                                                     "sync_2", "twice_2", "twice_2", "via_2"))
    expected.update([("slot_2", "caller-reservation"), ("make_2", "caller-construction")])
    check(sites == expected, sites)
    choices = abi["stack_selection"]
    check({owner(s["symbol"]) for s in choices} == {k for k, t in expected
                                                    if t != "caller-construction"}, choices)
    for s in choices:
        if owner(s["symbol"]) == "sync_2":
            check(s["strategy"] == "native-if-granted" and s["no_suspend"] and s["work"] > 0, s)
        else:
            check(s["strategy"] == "process" and not s["no_suspend"] and s["reason"], s)
    verify_callbacks(out, abi, *flow)
    return abi


def verify_callbacks(out, abi, calls, live):
    ir = (out / "yielding.before.ll").read_text()
    bodies = dict(re.findall(r"^define [^\n]+@([-\w.]+)(\(.*?^})", ir, re.M | re.S))
    yields = abi["yields"]
    check(len({p["callback"] for p in yields}) == len(yields)
          == ir.count("call i32 @ebi_rt_v1_yield("), "unmatched yield callbacks")
    # Lowering can emit multiple callbacks for the same after expression on
    # normal and exceptional paths. Every variant must preserve the live names.
    check({p["value_id"] for p in yields} == calls.keys(), "source coverage")
    for p in yields:
        key, value = p["callback"], p["value_id"]
        name = owner(key)
        check(key in bodies and ".yield." in key and p["source"].endswith(calls[value])
              and sorted(p["bindings"]) == live[value], p)
        check(f"i64 {p['saved_bytes']}, ptr @{key})" in ir, p)
        check(p["after_depth"] == int(name in {"stages_2", "replace_2", "make_2"}), p)
        check("@ebi_rt_v1_alloc(" not in bodies[key], ("replayed allocation", p))
        if name != "twice_2":
            check("@ebi_rt_v1_stack_push(" not in bodies[key], ("replayed slot", p))
        if name in {"pause_0", "bound_0", "returned_0", "make_2"}:
            check(p["saved_bytes"] == p["cleanup_count"] == 0, p)
        if name == "around_2":
            check(f"@{PREFIX}sync_2(" in bodies[key] and p["cleanup_count"] == 1, p)
        if name == "stages_2":
            check(p["cleanup_count"] == 2, p)
        if name == "child_2":
            check("@ebi_rt_v1_receive(" in bodies[key] and p["saved_bytes"] == 8, p)
    check({(s["saved_bytes"], s["cleanup_count"]) for s in yields
           if owner(s["callback"]) == "twice_2"} == {(8, 1), (16, 2)}, "retained slots")
    check({(owner(s["function"]), owner(s["target"]), s["slot"]) for s in abi["invokes"]}
          == {("slot_2", "make_2", True), ("via_2", "child_2", False)}, abi["invokes"])
    check({(owner(s["callback"]), tuple(s["patterns"])) for s in abi["receives"]}
          == {("child_2", ("ready",)), ("drain_0", ("old", "late"))}, abi["receives"])


def observations(text):
    rows = []
    for line in text.splitlines():
        name, *values = line.split()
        check(len(values) == len(COLUMNS), line)
        r = dict(zip(COLUMNS, map(int, values)), case=name)
        check(r["migrations"] == r["resumes"] and not r["timeouts"]
              and r["cancellations"] == int(name.startswith("cancel_"))
              and r["suspensions"] == r["resumes"] + r["cancellations"]
              and r["sends"] == r["receives"] + r["exit_discards"]
              and r["process_pushes"] == r["process_pops"]
              and r["native_pushes"] == r["native_pops"]
              and r["sync_entries"] == r["sync_leaves"]
              and r["allocations"] == r["frees"] + r["drops"] + r["resource_exit_reclaims"], r)
        if name != "around":
            check(r["native_pushes"] == r["sync_entries"] == r["sync_fallbacks"] == 0, r)
        if name in ("queued", "delayed"):
            check(r["resumes"] == (2 if name == "queued" else 3) and r["receives"] == 3, r)
        if name in ("cancel_body", "cancel_after"):
            check(r["slot_exit_reclaims"] == r["resource_exit_reclaims"] == 1, r)
        rows.append(r)
    check(Counter((r["case"], r["mode"]) for r in rows)
          == Counter((name, mode) for name in CASES for mode in (1, 2)), rows)
    return rows


def exercise(work, level, flow):
    out = DEST / f"O{level}"
    run(EBI, "build", SOURCE, "--backend", "llvm", f"-O{level}", "--emit-llvm",
        "--layout-report", "--allocation-report", "--opt-report", "-o", out)
    abi = metadata(out, level, flow)
    obj = out / "yielding.o"
    exe = work / f"driver-O{level}"
    host.link(exe, work / "driver.o", obj)
    raw = run(exe)
    (out / "counters.txt").write_text("case " + " ".join(COLUMNS) + "\n" + raw)
    return {"optimization": level, "compiler": abi["compiler"],
            "object_sha256": hashlib.sha256(obj.read_bytes()).hexdigest(),
            "yields": abi["yields"], "invokes": abi["invokes"], "observed": observations(raw)}


def main():
    report = DEST / "yield.json"
    report.unlink(missing_ok=True)
    with TemporaryDirectory(dir=DEST, prefix="yield-") as folder:
        work = Path(folder)
        negative(work)
        flow = runtime_flow()
        host.compile(SOURCE.with_name("driver.cpp"), work / "driver.o")
        results = [exercise(work, level, flow) for level in (0, 3)]
    check(results[0]["observed"] == results[1]["observed"], "O0/O3 scheduler counters disagree")
    data = {"schema": "ebi.llvm-yield.v1", "source": str(SOURCE.relative_to(ROOT)),
            "source_sha256": hashlib.sha256(SOURCE.read_bytes()).hexdigest(), "results": results}
    report.write_text(json.dumps(data, sort_keys=True, indent=2) + "\n")
    print(f"verified {len(CASES)} yield cases at O0/O3 in both scheduler modes")


if __name__ == "__main__":
    main()
