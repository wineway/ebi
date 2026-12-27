"""V3C. Run Ebi spawn and PID messaging in overlapping native process groups."""

import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from linked_updates import digest
from llvm_host import Host, check
from standalone_runtime import EXCEPTIONS, MODES, compare, unique


FIXTURES = Path(__file__).resolve().parent / "processes"
CAPTURES = {
    "identity": {},
    "separate": {"worker_1": 8},
    "exchange": {"worker_2": 12},
    "network": {"listener_1": 8, "relay_2": 16, "finish_2": 16},
    "turns": {"child_1": 8, "grandchild_1": 8},
    "recycle": {"first_1": 8, "second_1": 8},
    "captures": {"check_5": 25},
    "named": {"good_0": 0, "bad_0": 0},
    "park": {"keeper_3": 10},
    "managed": {"child_1": 8},
}


def trial(value=None, *, quota=8, limit=2, cancel=0, status=0, completed=0, failed=0,
          stopped=0, peak=None, sent=0, discarded=0, waits=0, child_waits=0, paused=0,
          allocations=0, child_allocations=0, **extra):
    """Count child suspensions and distinguish parked children from unstarted ones."""
    check((value is not None) == (status == 0), (value, status))
    spawned = completed + failed + stopped
    cancelled = int(status == 13)
    check(not cancelled or cancel == waits, (cancel, waits))
    # Only finished children have an extra turn after their last suspension.
    # A poll that delivers nothing leaves the turn count unchanged.
    turns = 1 + waits - cancelled + completed + failed + child_waits
    counters = dict(status=status, quota=quota, allocations=allocations, releases=allocations,
                    mailbox_suspensions=waits, mailbox_resumes=waits - cancelled,
                    mailbox_cancellations=cancelled, group_status=status, group_spawned=spawned,
                    group_completed=completed, group_failed=failed, group_stopped=stopped,
                    group_peak=peak or 1 + spawned, group_turns=turns, group_sent=sent,
                    group_discarded=discarded, group_child_suspensions=child_waits,
                    group_child_resumes=child_waits - paused, group_child_mailbox_cancellations=paused,
                    group_child_allocations=child_allocations, group_child_releases=child_allocations)
    if value is not None:
        counters["value"] = value
    return (quota, cancel, limit), dict(counters, **extra)


def trials(name):
    if name == "identity":
        yield trial(42, limit=1, sent=2, waits=1, mailbox_sends=3, mailbox_receives=3, order=11)
        yield trial(status=13, cancel=1, limit=1, waits=1, order=1)
    elif name == "separate":
        yield trial(37, completed=1, sent=1, waits=1, child_waits=1, allocations=1, order=1221)
        yield trial(status=13, cancel=1, stopped=1, waits=1, allocations=1, order=1)
    elif name == "exchange":
        yield trial(73, completed=1, sent=4, discarded=1, waits=1, child_waits=1,
                    mailbox_sends=4, mailbox_receives=4, mailbox_timeouts=0)
        yield trial(status=12, limit=1)
    elif name == "network":
        yield trial(201, limit=4, completed=3, sent=6, waits=1, child_waits=1, order=123421,
                    mailbox_receives=3, mailbox_timeouts=0)
        # Only the grandchild exceeds the live process limit. The parent
        # times out and retires the blocked listener after the relay fails.
        yield trial(93, limit=3, failed=1, stopped=1, sent=1, waits=1, child_waits=1, paused=1,
                    mailbox_timeouts=1)
        yield trial(status=12, stopped=1)
    elif name == "turns":
        # Tag processes in creation order. The child fails on its third turn.
        yield trial(79, limit=3, completed=1, failed=1, sent=5, waits=4, child_waits=4,
                    order=12132132131, mailbox_receives=5, mailbox_timeouts=0)
        yield trial(status=13, cancel=3, limit=3, stopped=2, sent=2, waits=3, child_waits=3,
                    paused=2, order=121321, mailbox_exit_discards=2)
    elif name == "recycle":
        yield trial(64, completed=2, peak=2, sent=3, discarded=1, waits=2, mailbox_receives=2)
    elif name == "captures":
        yield trial(42, limit=65536, completed=1, sent=1, waits=1, mailbox_receives=1)
    elif name == "named":
        yield trial(19, quota=4, limit=3, completed=1, failed=1, waits=2, child_waits=1,
                    allocations=1, child_allocations=2, explicit_frees=1)
        yield trial(19, quota=3, limit=3, failed=2, waits=2, allocations=1, explicit_frees=1)
        yield trial(status=12, stopped=1, allocations=1, implicit_drops=1)
        # Cancellation at the first yield precedes either child's first turn.
        yield trial(status=13, quota=4, limit=3, cancel=1, waits=1, stopped=2,
                    allocations=1, exit_reclaims=1)
        yield trial(status=13, quota=4, limit=3, cancel=2, waits=2, failed=1, stopped=1,
                    child_waits=1, paused=1, allocations=1, exit_reclaims=1,
                    child_allocations=2, group_child_exit_reclaims=1)
    elif name == "park":
        held = dict(stopped=1, sent=1, waits=2, child_waits=1, paused=1, child_allocations=2,
                    group_child_exit_reclaims=2, group_child_cell_exit_reclaims=1,
                    group_child_stack_exit_reclaims=1, group_child_mailbox_exit_discards=1)
        yield trial(81, quota=6, allocations=1, explicit_frees=1, **held)
        yield trial(quota=5, status=3, **held)
        yield trial(quota=6, status=13, cancel=2, **held)
    elif name == "managed":
        yield trial(73, quota=3, stopped=1, sent=1, waits=1, child_waits=2, paused=1,
                    group_child_view_collections=2, group_child_view_reclaimed_objects=1,
                    view_collections=1, view_moved_bytes=3, view_reclaimed_objects=1)
        yield trial(quota=3, status=13, waits=1, cancel=1, stopped=1,
                    group_child_view_collections=0, group_child_view_reclaimed_objects=0,
                    view_collections=0, view_reclaimed_objects=1)


def inspect(name, out, core, level):
    abi = json.loads((out / "mail.abi.json").read_bytes())
    check(abi["process_group"] and abi["resource_context"] and abi["optimization"] == level, name)
    if any(not site.get("tail") for key in ("receives", "yields", "invokes")
           for site in abi[key]):
        check(abi["frame_abi"] == "ebi-resident-frame-v1", name)
        check(all(site["saved_bytes"] == 0 for key in ("receives", "yields", "invokes")
                  for site in abi[key] if not site.get("tail")), name)
    public = [e for e in abi["entries"] if e["visibility"] == "external"]
    check(len(public) == 1 and public[0]["symbol"] == "ebi_4_mail_main_0"
          and not public[0]["parameters"] and public[0]["payload"]["bytes"] == 4
          and public[0]["payload"]["type"] == "ebi:u32()", public)
    checked, runtime = core.split("runtime-core entry=")
    effects = checked.split("runtime mail:main/0 ", 1)[1].split("\nruntime ", 1)[0]
    if name == "identity":
        check("spawn" not in effects and "send" in effects, effects)
    else:
        check(re.search(r"  effect now=\{[^}]*spawn[^}]*\} child=\{[^}]+\}", effects), name)
    if name == "captures":
        check("child={send}" in effects and "send" not in effects.split(" child=", 1)[0], name)
    if name == "separate":
        check(not any(row["target"].endswith("_start_1") for row in abi["invokes"]), name)
    rows = abi["process_calls"]
    spawns = [r for r in rows if r["operation"] == "spawn"]
    targets = {"ebi_4_mail_" + symbol: size for symbol, size in CAPTURES[name].items()}
    check({r["target"]: r["capture_bytes"] for r in spawns} == targets
          and len(spawns) == len(targets) == runtime.count(" call spawn :: pid()"), spawns)
    ir = (out / "mail.before.ll").read_text()
    for op, symbol in (("self", "self_pid"), ("send", "send_pid"), ("spawn", "spawn")):
        imported = f"ebi_rt_v1_{symbol}"
        count = sum(row["operation"] == op for row in rows)
        expected = bool(targets) if op == "spawn" else name != "named"
        check((count > 0) == expected, (name, op, count))
        check((imported in abi["runtime_imports"]) == bool(count)
              and ir.count(f"call i32 @{imported}(") == count, (name, imported, count))
    for row in rows:
        op = {"self": r"call (?:erlang:)?self", "send": "binary_op !",
              "spawn": "call spawn"}[row["operation"]]
        check(re.search(rf" {op} :: .+ value={row['value_id']} .+ {re.escape(row['source'])}$",
                        runtime, re.M), row)
    for row in spawns:
        start = row["start"]
        body = ir.split(f"@{start}(", 1)[1].split("\n}", 1)[0]
        check(f"@{row['target']}(" in body and f"i64 {row['capture_bytes']}, ptr @{start})" in ir, row)
    return abi


def standalone(image, mode, flags, observed, gc, site):
    quota, cancel, limit = flags
    command = [image, "--ebi-stats", f"--ebi-quota={quota}", "--ebi-stack=2",
               f"--ebi-scheduler={mode}", f"--ebi-processes={limit}"]
    if cancel:
        command.append(f"--ebi-cancel-after={cancel}")
    p = subprocess.run(command, cwd=image.parent, capture_output=True, text=True, timeout=8,
                       env={"LC_ALL": "C", "PATH": str(image.parent)})
    status = observed["status"]
    code = 2 if status == 13 else int(bool(status))
    expected = "" if code else f"{observed['value']}\n"
    messages = []
    if code == 2:
        messages.append("Ebi cancelled status=13")
    elif code:
        messages.append(f"Ebi exception status={status} label={EXCEPTIONS[status]}")
    lines = p.stderr.splitlines()
    check(p.returncode == code and p.stdout == expected and lines and lines[:-1] == messages,
          (site, p.returncode, p.stdout, p.stderr[:600]))
    stats = json.loads(lines[-1], object_pairs_hook=unique)
    check(0 < stats["group_fiber"] <= 0xffffffff, site)
    check(0 <= stats["group_idle_rounds"] <= stats["group_empty_polls"], site)
    fields = {k: v for k, v in observed.items() if k != "value"}
    if gc:
        fields.update(view_objects=0, view_roots=0, view_pins=0, view_active_bytes=0)
    compare(dict(fields, scheduler=mode, gc=gc, exit_code=code, group_max_processes=limit,
                 charged_bytes=0, live_handles=0, active_bytes=0, active_blocks=0,
                 stack_frames=0, stack_used_bytes=0, stack_sync_depth=0, stack_native_reserved=0,
                 stack_work_reserved=0, mailbox_saved_bytes=0, mailbox_pending=0, mailbox_queued=0),
            stats, site)


def exercise(host, name, level, gc, image):
    cases = list(trials(name))
    # Pair adjacent cases, so a failed or cancelled group can overlap a
    # successful one. Each case runs once with each scheduler setting.
    for left, right in zip(cases, cases[1:] + cases[:1]):
        cmd = [host.out / "probe", *map(str, (*left[0], *right[0]))]
        lines = host.run(*cmd).splitlines()
        check(len(lines) == 2, lines)
        for mode, case, line in zip(MODES, (left, right), lines):
            flags, expected = case
            site = (name, level, mode, flags)
            fields = {key: int(value) for key, value in (pair.split("=") for pair in line.split())}
            compare(dict(expected, stack_mode=MODES[mode], stack_quota=2), fields, site)
            del fields["order"]
            if image:
                standalone(image, mode, flags, fields, gc, site)
    return 2 * len(cases)


def build(host, library, name, level, linked):
    source = FIXTURES / name / "mail.ebi"
    out = host.out / "plain"
    command = [host.ebi, "build", source, f"-O{level}"]
    core = host.run(*command, "--dump-core", "--dump-runtime", "--emit-llvm", "-o", out)
    abi = inspect(name, out, core, level)
    wrapped = ("context_create", "process_claim", "spawn", "process_enter",
               "resume", "context_exit", "context_destroy")
    host.link(host.out / "probe", host.out / "host.o", out / "mail.o", library,
              flags=[f"-Wl,--wrap=ebi_rt_v1_{op}" for op in wrapped])
    if not linked:
        return None
    batch = host.out / "batch"
    host.run(*command, "--standalone", "--link-runtime", host.runtime, "-o", batch)
    other = json.loads((batch / "mail.abi.json").read_bytes())
    for field in ("process_group", "process_calls", "runtime_imports", "entries"):
        check(other[field] == abi[field], (name, level, field))
    report = json.loads((batch / "mail.link.json").read_bytes(), object_pairs_hook=unique)
    compare(dict(process_group=True, processes_sha256=digest(library),
                 scheduler="cooperative process group", system_fibers_per_group=1,
                 process_affinity="lifetime", work_stealing=False), report, (name, level))
    return Path(shutil.copy2(batch / "mail.run", host.out / "isolated"))


def invalid_sources():
    def example(body, reason, *, exports="", code="E_LLVM_UNSUPPORTED"):
        text = (f"-module(mail).\n-export([main/0{exports}]).\n"
                f"-spec main() -> u32().\nmain() -> {body}\n")
        return text, code, reason

    child = "\n-spec child() -> u32().\nchild() -> 7."
    spawn = "_P = spawn(fun child/0), "
    boundary = "process identifiers cannot cross a public native boundary"
    known = "requires a known nullary function or forwarding closure"
    yield example("7." + child + """
-spec launch() -> pid().
launch() -> spawn(fun child/0).""", boundary, exports=",launch/0")
    yield example(spawn + "7." + child + """
-spec echo(pid()) -> u32().
echo(P) -> P ! hello, 7.""", boundary, exports=",echo/1")
    yield example(spawn + "send(_P,true)." + child + """
-spec send(pid(),boolean()) -> u32().
send(P,X) -> P ! X, 7.""", "literal atom")
    yield example("start(fun child/0)." + child + """
-spec start(fun(() -> u32())) -> u32().
start(F) -> _P = spawn(F), 0.""", known)
    yield example("""_P = spawn(fun() -> child(compute()) end), 1.
-spec child(u32()) -> u32().
child(V) -> V.
-spec compute() -> u32().
compute() -> self() ! unexpected, 42.""", "a spawn argument must be captured or literal")
    yield example("_P = spawn(fun() -> self() ! unexpected, child() end), 7." + child, known)
    yield example("""T = {1,2}, _P = spawn(fun() -> child(T) end), 5.
-spec child({u32(),u32()}) -> u32().
child({A,_}) -> A.""", "only independent numeric, boolean and PID arguments")
    yield example(spawn + """7.
-spec child() -> {u32(),u32()}.
child() -> {1,2}.""", "spawned function must return a plain scalar")
    yield example("2 ! forged, 7.", "expected pid()", code="type mismatch")
    for mode, use in (("unique", "ebi_mem:free(B)"), ("borrow", "_ = ebi_mem:read(B,0,1)")):
        yield example(f"""{{ok,B}} = heap:zalloc(4), _P = spawn(fun() -> child(B) end), 7.
-spec child({mode}(buffer())) -> u32().
child(B) -> {use}, 1.""", "resource captured", code="E_RESOURCE_CAPTURE")


def rejected(host, linked):
    """Rejected process operations must leave the preceding batch intact."""
    out = host.out / ("batch" if linked else "plain")
    source = host.out / "mail.ebi"
    flags = ["--standalone", "--link-runtime", host.runtime] if linked else ["--emit-llvm"]
    command = [host.ebi, "build", source, "-O3", *flags, "-o", out]
    original = {path.name: digest(path) for path in out.iterdir()}
    for text, code, reason in invalid_sources():
        source.write_text(text)
        diagnostic = host.run(*command, error=code)
        check(re.search(rf"mail\.ebi:\d+:\d+: error: {code}", diagnostic)
              and reason in diagnostic, (reason, diagnostic))
        check(original == {p.name: digest(p) for p in out.iterdir()}, reason)
    if linked:
        for options in (["0"], ["65537"], ["-1"], ["3", "4"]):
            p = subprocess.run([out / "mail.run", *(f"--ebi-processes={n}" for n in options)],
                               text=True, capture_output=True, timeout=5)
            check(p.returncode == 64 and not p.stdout and p.stderr, (options, p))
    print("PASS process boundaries, spawn arguments, captures and publication")


def run(work, args):
    ebi, cxx, library, runtime, views, sanitize, standalone_flag, *flags = args
    gc = views.upper() in ("1", "ON", "TRUE")
    linked = standalone_flag.upper() in ("1", "ON", "TRUE")
    host = Host([ebi, cxx, runtime, sanitize, work, *flags], strict=True)
    host.compile(FIXTURES / "host.cpp", work / "host.o", "-UNDEBUG", f"-DTEST_VIEWS={int(gc)}",
                 "-I", FIXTURES.parents[1] / "src/processes")
    (work / "isolated").mkdir()
    for level in range(4):
        count = 0
        for name in CAPTURES:
            if name == "managed" and not gc:
                continue
            image = build(host, Path(library), name, level, linked)
            count += exercise(host, name, level, gc, image)
        print(f"PASS V3C O{level}, {count} groups, standalone={linked}", flush=True)
    rejected(host, linked)


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-processes-") as tmp:
        run(Path(tmp), sys.argv[1:])
