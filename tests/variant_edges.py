"""VM05-07. Exercise match exits, Result calls, suspended calls and owner cleanup.

Use --baseline only with the original PR0 compiler and a separate output
directory. It records the original rejection, unconditional load and late drops.
"""

import argparse
from hashlib import sha256
from itertools import product
import json
from pathlib import Path
import re
import shutil

from llvm_frames import validate_frames
from llvm_host import Host, check

parser = argparse.ArgumentParser(allow_abbrev=False)
parser.add_argument("--baseline", action="store_true")
parser.add_argument("--objdump")
options, host_args = parser.parse_known_args()
BASELINE = options.baseline
host = Host(host_args, strict=True)
OUT = host.out
SOURCE = Path(__file__).resolve().parent / "variants"
OBJDUMP = options.objdump or shutil.which("llvm-objdump-21") or "llvm-objdump"
MODULES = ["edge_result", "edge_wait", "edge_owner"] + ([] if BASELINE else ["edge_retained"])
WRAPPED = ("alloc", "write", "read", "drop", "free", "freeze", "release_binary")
FLAGS = ["--llvm-target", "linux-x86_64", "--emit-llvm", "--emit-asm", "--allocation-report",
         "--layout-report", "--opt-report", "--dump-core", "--dump-runtime"]
MODES = {"baseline": []} if BASELINE else {
    "default": [],
    "no-monad": ["--no-monad-normalization"],
    "no-layout": ["--no-variant-layout"],
    "both-off": ["--no-monad-normalization", "--no-variant-layout"],
    "no-inline": ["--no-inline"],
}
PAYLOADS = (-(1 << 31), -1, 0, 1, 42, 100, (1 << 31) - 1)
SENTINEL = 0x12345678

# Check exported names, result sizes, and whether an error reason can be
# returned as a value. The pending owner itself has no public native entry.
EXPORTS = {
    "edge_result": {
        "source_3": (4, True), "plain_3": (4, False), "ordinary_4": (4, False),
        "conditional_3": (1, True), "by_case_3": (1, True), "last_3": (4, True),
        "bound_4": (4, True), "bound_case_4": (4, True),
        "partial_3": (4, True), "partial_case_3": (4, True),
        "repeated_2": (8, True), "repeated_case_2": (8, True),
        "nested_2": (12, False), "nested_case_2": (12, False),
    },
    "edge_wait": {"run_3": (4, True)},
    "edge_owner": {
        "move_3": (16, True), "by_case_3": (16, True), "guarded_3": (4, True),
        "sequence_1": (4, False), "conditional_1": (4, True), "pending_1": (16, True),
        "replaced_1": (4, True), "inspect_1": (16, True),
    },
    "edge_retained": {"handed_2": (16, True), "handoff_2": (4, True), "parked_2": (1, False)},
}


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def rejected(work, flags):
    # Each failure must point to the actual use, retain its previous artifact
    # and leave the output directory free of partial publications.
    cases = {
        "wait": (7, "E_LLVM_UNSUPPORTED", "waiting calls require a process and an untagged result",
                 """-export([run/1]).
-spec wait(u32()) -> {ok,u32()} | {error,missing}.
wait(X) -> receive ready -> {ok,X}; missing -> {error,missing} end.
-spec run(u32()) -> {ok,u32()} | {error,missing}.
run(X) ->
    R = wait(X),
    maybe {ok,Y} ?= R, {ok,Y} end."""),
        "scope": (6, "unbound variable Y", "", """-export([run/1]).
-spec run(u32()) -> u32().
run(X) ->
    maybe {ok,Y} ?= {ok,X}, Y end,
    Y."""),
        "join": (7, "E_USE_AFTER_MOVE", "consumed at", """-export([run/1]).
-spec run(u32()) -> ok.
run(X) ->
    {ok,B} = ebi_mem:alloc(2),
    maybe ok ?= ebi_mem:write(B,X,<<7>>), ok = ebi_mem:free(B) end,
    ebi_mem:free(B)."""),
        "alias": (10, "E_USE_AFTER_MOVE", "consumed at", """-export([run/1]).
-spec send(unique(buffer())) -> buffer().
send(B) -> B.
-spec run(u32()) -> ok.
run(X) ->
    {ok,B} = ebi_mem:alloc(2),
    Alias = B,
    maybe _C = send(B), 0 ?= X, 1 end,
    ebi_mem:free(Alias)."""),
        "pending": (8, "E_BORROW_CONFLICT", "reserved at",
                    """-spec run(u32()) -> {ok,buffer()} | {error,atom()}.
run(X) ->
    {ok,B} = ebi_mem:alloc(2),
    try
        maybe ok ?= ebi_mem:write(B,X,<<7>>), {ok,B} end
    after
        ebi_mem:free(B)
    end."""),
        "double": (9, "E_USE_AFTER_MOVE", "consumed at", """-export([run/1]).
-spec run(u32()) -> ok.
run(X) ->
    {ok,B} = ebi_mem:alloc(2),
    try
        maybe ok ?= ebi_mem:write(B,X,<<7>>), ok = ebi_mem:free(B) end
    after
        ebi_mem:free(B)
    end,
    ok."""),
    }
    diagnostics = {}
    for name, (line, code, detail, body) in cases.items():
        folder = work / "rejected" / name
        output = folder / "out"
        output.mkdir(parents=True, exist_ok=True)
        path = folder / "bad.ebi"
        path.write_text("-module(bad).\n" + body + "\n")
        previous = output / "bad.o"
        previous.write_bytes(b"previous")
        if name == "wait":
            host.run(host.ebi, "check", path)
        error = host.run(host.ebi, "build", path, *flags, "-o", output, error=code)
        check(re.search(rf"bad\.ebi:{line}:\d+: error: {re.escape(code)}", error)
              and detail in error, error)
        if code in ("E_USE_AFTER_MOVE", "E_BORROW_CONFLICT"):
            check("resource acquired from ebi_mem:alloc" in error, error)
        check(list(output.iterdir()) == [previous] and previous.read_bytes() == b"previous", name)
        diagnostics[name] = error
    if BASELINE:
        host.run(host.ebi, "check", SOURCE / "edge_retained.ebi")
        diagnostics["retained"] = host.run(host.ebi, "build", SOURCE / "edge_retained.ebi",
                                           "-o", work / "retained",
                                           error="nested resource scopes need pending-cleanup support")
    return diagnostics


def guarded_load(ir, caller, callee, physical):
    # Walk the unoptimized CFG of a concrete tagged call. A propagation
    # check that accepts both 0 and user errors cannot license a load.
    body = re.search(rf"^define [^\n]+@{re.escape(caller)}\(.*?^}}", ir, re.M | re.S)
    check(body, ("missing caller", caller))
    code = body.group()
    calls = re.findall(rf"(%[\w.]+) = call i32 @{re.escape(callee)}\(ptr (%[\w.]+),", code)
    check(len(calls) == 1, ("expected a single producer call", caller, callee, calls))
    status, slot = map(re.escape, calls[0])
    blocks = dict(re.findall(r"^([\w.-]+):(.*?)(?=^[\w.-]+:|^})", code, re.M | re.S))
    loads = [(name, ty) for name, text in blocks.items()
             for ty in re.findall(rf"load (.+?), ptr {slot},", text)]
    if not physical:
        return not loads  # A command needs only its status.
    check(len(loads) == 1 and loads[0][1] == physical,
          ("expected one Result payload load", caller, callee, loads))
    guards = set(re.findall(rf"(%[\w.]+) = icmp eq i32 {status}, 0\b", code))
    work = ["entry"]
    seen = set()
    while work:
        node = work.pop()
        if node in seen:
            continue
        seen.add(node)
        text = blocks[node]
        targets = re.findall(r"label %([\w.-]+)", text)
        branch = re.search(r"br i1 (%[\w.]+),", text)
        if branch and branch[1] in guards:
            targets = targets[1:]  # Remove only the proven status == 0 edge.
        work.extend(targets)
    return loads[0][0] not in seen


def compile_module(directory, module, level, flags):
    out = directory / module
    dump = host.run(host.ebi, "build", SOURCE / f"{module}.ebi", *FLAGS, *flags, f"-O{level}",
                    "-o", out)
    check(f"runtime-core entry={module}" in dump, module)
    (directory / f"{module}.core").write_text(dump)

    def file(suffix):
        return out / f"{module}.{suffix}"

    obj = file("o")
    abi = json.loads(file("abi.json").read_text())
    convention = "ebi-test-v1" if module == "edge_result" else "ebi-test-v1+resources-v1"
    check(abi["module"] == module and abi["optimization"] == level
          and abi["object_bytes"] == obj.stat().st_size and abi["target"].startswith("x86_64-")
          and abi["resource_context"] == (module != "edge_result")
          and abi["abi"] == convention, abi)
    if not BASELINE:
        switches = {"layout": "--no-variant-layout" not in flags,
                    "normalize": "--no-monad-normalization" not in flags,
                    "inline": "--no-inline" not in flags}
        check(switches.items() <= abi["variant_options"].items(),
              (module, switches, abi["variant_options"]))
    for report in ("layout", "allocation", "opt"):
        other = json.loads(file(report + ".json").read_text())
        for key in ("compiler", "target", "optimization", "runtime_imports", "object_bytes"):
            check(abi[key] == other[key], (module, report, key))
        if report == "layout":
            check(other["entries"] == abi["entries"], module)
        if report == "allocation":
            check(other["ownership"] == abi["ownership"], module)
    for suffix, expected in abi["companion_sha256"].items():
        check(digest(out / (module + suffix)) == expected, (module, suffix))
    symbols = {e["symbol"]: (e["payload"]["bytes"], e["tagged"]) for e in abi["entries"]
               if e["visibility"] == "external"}
    prefix = f"ebi_{len(module)}_{module}_"
    check(symbols == {prefix + k: v for k, v in EXPORTS[module].items()}, symbols)
    check(all(e["payload"]["passing"] == "caller-owned result slot" for e in abi["entries"]), module)
    required = {"ok": 0, "badarith": 1, "badarg": 2, "match": 3, "waiting": 13}
    check(required.items() <= abi["status"].items(), abi["status"])
    tags = list(abi["atoms"].values())
    check(sorted(tags) == list(range(16, 16 + len(tags))), abi["atoms"])
    asm = host.run(OBJDUMP, "-dr", obj)
    (directory / f"{module}.disasm").write_text(asm)
    checks = {
        "edge_result": [("conditional_3", "source_3", "i32"), ("conditional_3", "zero_1", "i8"),
                        ("by_case_3", "source_3", "i32"), ("bound_4", "accepted_1", "i32")],
        "edge_wait": [("run_3.owned", "pick_2", "i32")],
        "edge_owner": [("conditional_1", "write_2", None), ("inspect_1", "peek_2", "{ ptr, i64 }")],
        "edge_retained": [("handed_2.owned", "retained_2", "i64")],
    }
    before = file("before.ll").read_text()
    if not BASELINE:
        validate_frames(abi, before)
    for caller, callee, physical in checks[module]:
        guarded = guarded_load(before, prefix + caller, prefix + callee, physical)
        check(guarded != BASELINE, ("unexpected Result payload load", module, caller, callee))
    if module == "edge_result":
        if not BASELINE:
            # The bound variable and the literal pattern can both mismatch
            # within the ok arm. Only fresh Y covers that entire arm.
            binds = abi["binds"]
            expected = {} if "--no-monad-normalization" in flags else {
                prefix + "conditional_3": "maybe", prefix + "by_case_3": "case"}
            check(len(binds) == len(expected) and
                  {b["function"]: b["form"] for b in binds} == expected, binds)
            if binds:
                first, second = [b["normalized"] for b in binds]
                failure = "{error, missing | blocked}"
                check(first == second and first["op"] == "BindVariant"
                      and first["failure"] == "forward" and first["next"] == "edge_result:zero/1"
                      and first["input"] == failure + " | {ok, ebi:i32()}"
                      and first["output"] == failure + " | {ok, true | false}", first)
        if "--no-inline" in flags:
            name = prefix + "source_3"
            check(f"call i32 @{name}(" in file("ll").read_text(), "inlined Result producer")
            entry = re.search(rf"<{prefix}conditional_3>:\n(.*?)(?:\n\n|\Z)", asm, re.S)
            check(entry and name in entry[1], "no out-of-line Result producer in object")
    if module == "edge_owner":
        for fn, actions in [("move/3", "acquire write move acquire write move"),
                            ("inspect/1", "acquire write read move acquire move")]:
            events = [e for e in abi["ownership"] if e["function"] == "edge_owner:" + fn
                      and e["action"] != "drop"]
            check([e["action"] for e in events] == actions.split()
                  and len({e["resource_id"] for e in events}) == 1, events)
    return abi, obj


def scalar_rows(tags):
    for x in PAYLOADS:
        for flag, divisor in product((0, 1, 255), (0, 1)):
            args = f"{flag} {x} {divisor}"
            status = {0: int(not divisor), 1: tags["missing"], 255: tags["blocked"]}[flag]
            match = 3 if status >= 16 else status
            payload = SENTINEL if status else x
            yield f"source {args} {status} {payload}"
            yield f"plain {args} {match} {payload}"
            yield f"last {args} {status} {payload}"
            for name in ("conditional", "by_case"):
                yield f"{name} {args} {status} {91 if status else int(x == 0)}"
            for name in ("partial", "partial_case"):
                yield f"{name} {args} {status} {17 if not status and x == 42 else payload}"
            for y in (x, ~x):
                ordinary = match or (3 if x != y else 0)
                yield f"ordinary {args} {y} {ordinary} {SENTINEL if ordinary else x}"
                bound = status or (tags["blocked"] if x == y == 0 else 0)
                result = SENTINEL if bound else 17 if x == y else x
                for name in ("bound", "bound_case"):
                    yield f"{name} {args} {y} {bound} {result}"
        a = x & 0xffffffff
        for b in (a, a ^ 0xffffffff, 0, 4):
            p, q = (1, 2) if a == b else (a, b)
            local = {0: 7, 4: 9}.get(b, b)
            yield f"patterns {a} {b} {p} {q} {local} {a} 11"


def wait_rows(abi):
    [invoke], [receive] = abi["invokes"], abi["receives"]
    check(not invoke["tail"] and invoke["bindings"] and receive["patterns"] == ["ready"], invoke)
    saved = invoke["saved_bytes"] + receive["saved_bytes"]
    if BASELINE:
        check(saved > 0, abi)
        suffix = ""
    else:
        check(saved == 0 and (invoke["live_bytes"], receive["live_bytes"]) == (9, 1), abi)
        suffix = f" {invoke['frame_bytes'] + receive['frame_bytes']}"
    for flag, divisor, queued in product((0, 1), repeat=3):
        # The untagged child still runs on a saved error. Its exception wins.
        status = 1 if not divisor else abi["atoms"]["missing"] if flag else 0
        yield (f"wait {flag} -2147483648 {divisor} {queued} {status} "
               f"{SENTINEL if status else -2147483648} {0 if queued else saved}{suffix}")


def resource_rows(abis):
    tags = abis["edge_owner"]["atoms"]
    bounds, nomem = tags["bounds"], tags["enomem"]

    def row(args, status, result, events):
        ops = [event[:-1] for event in events.split(",")]
        counts = " ".join(str(ops.count(op)) for op in ("drop", "free", "freeze"))
        if status:
            result = "unchanged" if isinstance(result, str) else SENTINEL
        return f"{args} {status} {result} {events} {counts}"

    # Two independent write offsets straddle the move. The first error
    # skips both division by zero and the second write.
    for args, status, result, events in (
        ("2 0 1 1", 0, "11,22", "alloc2A,write11@0A,write22@1A,freezeA"),
        ("2 1 0 1", 0, "22,11", "alloc2A,write11@1A,write22@0A,freezeA"),
        ("2 0 0 1", 0, "22,0", "alloc2A,write11@0A,write22@0A,freezeA"),
        ("2 2 0 0", bounds, "", "alloc2A,write11@2A!3,dropA"),
        ("2 0 2 1", bounds, "", "alloc2A,write11@0A,write22@2A!3,dropA"),
        ("2 0 1 0", 1, "", "alloc2A,write11@0A,dropA"),
        ("1 0 1 0", nomem, "", "alloc2!1"),
    ):
        for name in ("move", "move_case"):
            yield row(name + " " + args, status, result, events)

    for offset in (0, 2):
        first = f"write11@{offset}A" + ("!3" if offset else "")
        events = f"alloc2A,{first},write22@1A,freeA"
        yield row(f"sequence 2 {offset}", 0, tags["ok"], events)
        yield row(f"command 2 {offset}", bounds if offset else 0, tags["ok"],
                  f"alloc2A,{first},dropA" if offset else events)
        yield row(f"inspect 2 {offset}", bounds if offset else 0, "11,0",
                  "alloc2A,write11@0A," + ("read@2A!3,dropA" if offset else "read@0A,freeA"))
        first = first.replace("A", "B")
        # PR0 exhausted the quota in after before releasing the inner B.
        rest = "alloc1!1,dropB" if BASELINE else "dropB,alloc1C,freeC"
        status = 3 if BASELINE else bounds if offset else 0
        yield row(f"replaced 1 {offset}", status, 42, f"alloc1A,freeA,alloc1B,{first},{rest}")

    start = "alloc1A,alloc2B,write11@0B"
    finalizer = "write33@0A,freeA"
    for after in (0, 1):
        yield row(f"pending 3 {after}", 0 if after else 3, "11,0",
                  f"{start},freezeB,{finalizer}" + ("" if after else ",release"))
        if not BASELINE:
            reason = abis["edge_retained"]["atoms"]["bounds"]
            yield row(f"handed 3 0 {after}", 0 if after else 3, "11,0",
                      f"{start},{finalizer}," + ("freezeB" if after else "dropB"))
            yield row(f"handed 3 2 {after}", reason if after else 3, "",
                      f"alloc1A,alloc2B,write11@2B!3,dropB,{finalizer}")
            for divisor in (0, 1):
                status = int(not divisor) if after else 3
                releases = "freeB,freeC" if divisor else "dropC,dropB"
                yield row(f"handoff 3 {divisor} {after}", status, 7,
                          f"alloc1A,alloc1B,alloc1C,{releases},{finalizer}")
                yield (f"parked {divisor} {after} {status} {93 if status else 7} "
                       "alloc1A,freeA,alloc1B,dropB,alloc1C,write33@0C,freeC")
        for args, status, events in (
            ("3 0 1", 0, f"{start},freeB,{finalizer}"),
            ("3 2 0", bounds, f"alloc1A,alloc2B,write11@2B!3,dropB,{finalizer}"),
            ("3 0 0", 1, f"{start},dropB,{finalizer}"),
            ("1 0 0", nomem, f"alloc1A,alloc2!1,{finalizer}"),
            ("0 0 1", 3, "alloc1!1"),
        ):
            if BASELINE:
                events = events.replace(f"dropB,{finalizer}", f"{finalizer},dropB")
            yield row(f"guarded {args} {after}", status if after else 3, 42, events)


def exercise(directory, flags, level, driver):
    directory.mkdir(parents=True, exist_ok=True)
    abis, objects = {}, []
    for module in MODULES:
        abi, obj = compile_module(directory, module, level, flags)
        abis[module] = abi
        objects.append(obj)
    exe = directory / "runner"
    host.link(exe, driver, *objects, flags=[f"-Wl,--wrap=ebi_rt_v1_{op}" for op in WRAPPED])
    observed = host.run(exe, *map(str, PAYLOADS))
    (directory / "observed.txt").write_text(observed)
    expected = [*scalar_rows(abis["edge_result"]["atoms"]), *wait_rows(abis["edge_wait"]),
                *resource_rows(abis)]
    actual = observed.splitlines()
    check(len(actual) == len(expected), (directory, len(actual), len(expected)))
    for line, (want, got) in enumerate(zip(expected, actual), 1):
        check(want == got, (directory, line, "expected", want, "observed", got))
    return {"optimization": level, "rows": len(actual), "compiler": abis["edge_result"]["compiler"],
            "target": abis["edge_result"]["target"],
            "observed_sha256": digest(directory / "observed.txt"),
            "objects": {obj.name: digest(obj) for obj in objects}}


report = OUT / "edges.json"
report.unlink(missing_ok=True)
driver = OUT / "edge_driver.o"
host.compile(SOURCE / "edge_driver.cpp", driver, *(["-DEBI_VM_BASELINE"] if BASELINE else []))
results = {}
for mode, flags in MODES.items():
    # Each compiler configuration retains its own reports and object files.
    work = OUT / mode
    work.mkdir(exist_ok=True)
    results[mode] = {"flags": flags, "diagnostics": rejected(work, flags),
                     "runs": [exercise(work / f"O{n}", flags, n, driver) for n in range(4)]}
summary = {"schema": "ebi.variant-edges.v1", "baseline": BASELINE, "build": FLAGS,
           "compiler_sha256": digest(Path(shutil.which(host.ebi) or host.ebi)),
           "host_compiler": host.run(host.cxx, "--version").splitlines()[0],
           "host_sanitizers": host.sanitizers, "host_link_flags": host.link_flags,
           "sources": {path.name: digest(path) for path in sorted(SOURCE.glob("edge*"))
                       if path.is_file()},
           "driver": digest(driver), "runtime": digest(host.runtime), "results": results}
report.write_text(json.dumps(summary, indent=2) + "\n")
print("Recorded the PR0 baseline" if BASELINE else "PASS VM05-07",
      "with", len(MODES), "configurations at O0-O3")
