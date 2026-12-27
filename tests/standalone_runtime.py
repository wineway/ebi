"""V3B. Compare standalone processes with a direct C ABI host at O0 through O3."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from llvm_frames import validate_frames
from llvm_host import Host, check
from standalone import ARTIFACT, snapshot


SOURCE = Path(__file__).resolve().with_suffix("")
MODES = {"cooperative": 2, "conservative": 0}
EXCEPTIONS = {1: "badarith", 3: "match", 12: "resource_system_limit"}


def trial(quota, value=None, *, status=0, stack=2, cancel=0, **counts):
    check((status == 0) == (value is not None), (status, value))
    counts.update(quota=quota, stack_quota=stack, status=status)
    if value is not None:
        counts["value"] = value
    return quota, stack, cancel, counts


def cases(name, mode):
    if name == "resume":
        # Three sends precede the first yield. The selective receives remove
        # pick, then old, leaving spare queued during the final timed wait.
        yield trial(5, 7943, cancel=4, mailbox_sends=3, mailbox_receives=2, mailbox_timeouts=1,
                    mailbox_exit_discards=1, mailbox_suspensions=3, allocations=2, zeroed_bytes=6,
                    copied_bytes=2, explicit_frees=2, stack_process_pushes=1, stack_peak_bytes=2)
        for n in (1, 2, 3):
            yield trial(5, status=13, cancel=n, mailbox_sends=3, mailbox_receives=n - 1,
                        mailbox_timeouts=0, mailbox_exit_discards=4 - n, allocations=1,
                        zeroed_bytes=5, copied_bytes=2, exit_reclaims=1, stack_exit_reclaims=1)
        yield trial(4, status=3, allocations=0, mailbox_sends=0)
        yield trial(5, status=12, stack=1, allocations=1, implicit_drops=1, stack_limit_failures=1,
                    mailbox_sends=0)
    elif name == "forever":
        # A nonmatching message must not resume an infinite receive.
        yield trial(4, status=13, cancel=1, mailbox_sends=1, mailbox_exit_discards=1,
                    mailbox_timeouts=0, allocations=2, cell_allocations=1, cell_takes=1,
                    exit_reclaims=1)
    elif name == "typed":
        yield trial(4, 47, cell_allocations=1, cell_takes=1, cell_exit_reclaims=0,
                    mailbox_suspensions=1, mailbox_timeouts=1, mailbox_exit_discards=1)
        yield trial(4, status=13, cancel=1, cell_allocations=1, cell_takes=0, cell_exit_reclaims=1,
                    mailbox_timeouts=0, mailbox_exit_discards=1, exit_reclaims=1)
    elif name == "fault":
        yield trial(3, status=1, allocations=1, explicit_frees=1, mailbox_suspensions=2,
                    stack_peak_bytes=2, exit_reclaims=0)
        yield trial(3, status=13, cancel=2, allocations=1, explicit_frees=0, exit_reclaims=1,
                    stack_exit_reclaims=1)
    elif name == "interval":
        # Only worker:sum/2's local result slot can use a native grant.
        native = int(mode == "cooperative")
        yield trial(0, 24, stack=4, stack_peak_bytes=4, stack_process_pushes=3 - 2 * native,
                    stack_native_pushes=2 * native, stack_sync_entries=2 * native,
                    stack_sync_fallbacks=2 - 2 * native, mailbox_suspensions=1,
                    frame_pushes=1, frame_exit_reclaims=0)
        yield trial(0, status=13, cancel=1, stack=4, stack_peak_bytes=4,
                    stack_process_pushes=2 - native, stack_native_pushes=native,
                    stack_sync_entries=native, stack_sync_fallbacks=1 - native,
                    stack_exit_reclaims=1, frame_exit_reclaims=1)
        yield trial(0, status=12, stack=3, stack_limit_failures=1, stack_peak_bytes=2,
                    stack_process_pushes=1, stack_native_pushes=0, stack_sync_entries=native,
                    stack_sync_fallbacks=1 - native, mailbox_suspensions=0, frame_pushes=1)
    elif name == "tail":
        # Only the synchronous final call qualifies for a native interval.
        native = int(mode == "cooperative")
        yield trial(0, 2311, stack_peak_bytes=2, stack_process_pushes=100002 - native,
                    stack_native_pushes=native, stack_sync_entries=native,
                    stack_sync_fallbacks=1 - native)
        yield trial(0, status=12, stack=1, stack_limit_failures=1, stack_process_pushes=0)
    elif name == "memory":
        # A frozen buffer no longer consumes the quota needed for two arenas.
        yield trial(6, 214, allocations=3, zeroed_bytes=9, copied_bytes=10, snapshots=1,
                    freezes=1, arena_closes=2)
        yield trial(5, 6, allocations=2, zeroed_bytes=7, copied_bytes=8, snapshots=1,
                    freezes=1, arena_closes=1)
        yield trial(2, status=3, allocations=0, freezes=0, arena_closes=0)
    elif name == "managed":
        # Collection follows each new suspension with a live root. A repeated
        # poll of the same receive cannot trigger another collection.
        reclaimed = {"view_reclaimed_objects": 1, "view_reclaimed_bytes": 4}
        yield trial(4, 73, view_collections=2, view_moved_objects=2, view_moved_bytes=8,
                    allocations=1, copied_bytes=4, explicit_frees=1, mailbox_suspensions=2,
                    mailbox_timeouts=1, **reclaimed)
        yield trial(3, status=12, view_collections=0, allocations=0, mailbox_suspensions=0)
        yield trial(4, status=13, cancel=1, view_collections=0, allocations=0, **reclaimed)
        yield trial(4, status=13, cancel=2, view_collections=1, view_moved_objects=1,
                    view_moved_bytes=4, allocations=1, copied_bytes=4, exit_reclaims=1, **reclaimed)


def compare(expected, observed, site):
    diff = {key: (value, observed.get(key)) for key, value in expected.items()
            if observed.get(key) != value or type(observed.get(key)) is not type(value)}
    check(not diff, (site, diff))


def reference(host, mode, case, gc, site):
    quota, stack, cancel, expected = case
    flags = [quota, stack, MODES[mode], cancel]
    text = host.run(host.out / "reference", *map(str, flags))
    fields = {key: int(value) for key, value in (pair.split("=") for pair in text.split())}
    empty = ("charged_bytes live_handles active_bytes active_blocks mailbox_queued mailbox_pending "
             "mailbox_saved_bytes stack_used_bytes stack_frames stack_sync_depth stack_native_bytes "
             "stack_process_bytes stack_native_reserved stack_work_reserved "
             "frame_frames frame_used_bytes")
    if gc:
        empty += " view_objects view_active_bytes view_roots view_pins"
        expected = dict(expected, view_quota=quota)
    compare(dict.fromkeys(empty.split(), 0), fields, site)
    compare(expected, fields, site)
    cancelled = int(expected["status"] == 13)
    if cancelled:
        check(fields["mailbox_suspensions"] == cancel, site)
    check(bool(fields["frame_exit_reclaims"]) == bool(cancelled), (site, fields))
    if fields["mailbox_suspensions"]:
        check(fields["frame_peak_bytes"] >= 16 and fields["frame_pushes"]
              and fields["frame_allocations"] > 0, (site, fields))
    compare({
        "stack_mode": MODES[mode],
        "frame_pops": fields["frame_pushes"],
        "stack_process_pops": fields["stack_process_pushes"],
        "stack_process_releases": fields["stack_process_allocations"],
        "stack_native_pops": fields["stack_native_pushes"],
        "stack_sync_leaves": fields["stack_sync_entries"],
        "releases": fields["allocations"],
        "mailbox_cancellations": cancelled,
        "mailbox_suspensions": fields["mailbox_resumes"] + cancelled,
        "mailbox_sends": fields["mailbox_receives"] + fields["mailbox_exit_discards"],
    }, fields, site)
    return fields


def unique(pairs):
    result = dict(pairs)
    check(len(pairs) == len(result), "repeated key in --ebi-stats")
    return result


def observe(image, mode, case, gc, expected, site, *, report=True):
    quota, stack, cancel, _ = case
    command = [image, f"--ebi-quota={quota}", f"--ebi-stack={stack}",
               f"--ebi-scheduler={mode}"]
    if report:
        command.append("--ebi-stats")
    if cancel:
        command.append(f"--ebi-cancel-after={cancel}")
    start = time.monotonic()
    p = subprocess.run(command, cwd=image.parent, text=True, capture_output=True, timeout=10,
                       env={"LC_ALL": "C", "PATH": str(image.parent)})
    elapsed = time.monotonic() - start
    if expected["mailbox_timeouts"]:
        check(elapsed >= 0.020, (site, "25 ms receive expired early", elapsed))
    status = expected["status"]
    exit_code = 2 if status == 13 else int(bool(status))
    stdout = "" if status else f"{expected['value']}\n"
    diagnostic = []
    if exit_code == 2:
        diagnostic = ["Ebi cancelled status=13"]
    elif exit_code == 1:
        diagnostic = [f"Ebi exception status={status} label={EXCEPTIONS[status]}"]
    lines = p.stderr.splitlines()
    check(p.returncode == exit_code and p.stdout == stdout
          and len(lines) == len(diagnostic) + int(report) and lines[:len(diagnostic)] == diagnostic,
          (site, p.returncode, p.stdout, p.stderr[:500]))
    if not report:
        return
    stats = json.loads(lines[-1], object_pairs_hook=unique)
    counters = {key: value for key, value in expected.items() if key != "value"}
    compare(dict(counters, scheduler=mode, gc=gc, exit_code=exit_code), stats, site)
    check(type(stats.get("stack_last_headroom")) is int and stats["stack_last_headroom"] >= 0, site)
    check(not any(k.endswith("_address") for k in stats), site)
    check(gc == any(k.startswith("view_") for k in stats), site)


def check_replay(host, name, command, batch):
    # Mutate one field at a time without changing the original serialization.
    # The wrong root still names a live i64 slot, but belongs to a buffer.
    path = batch / "launch.abi.json"
    original = path.read_text()
    abi = json.loads(original)
    check(json.dumps(abi, indent=2) + "\n" == original, path)
    if name == "managed":
        receive, = abi["receives"]
        root, = receive["byte_root_offsets"]
        other = next(offset for offset in receive["slot_offsets"] if offset != root)
        edits = [(receive, "byte_root_offsets", [other])]
    else:
        caller, = abi["invokes"]
        edits = [(abi, "frame_abi", "ebi-resident-frame-v0"),
                 (caller, "call_offset", caller["call_offset"] + 16),
                 (caller, "frame_bytes", caller["frame_bytes"] + 16)]
    for site, key, value in edits:
        old = site[key]
        site[key] = value
        path.write_text(json.dumps(abi, indent=2) + "\n")
        before = snapshot(batch)
        host.run(*command, "--verify-only", error=ARTIFACT)
        check(before == snapshot(batch), (name, key))
        site[key] = old
    path.write_text(original)
    before = snapshot(batch)
    host.run(*command, "--verify-only")
    check(before == snapshot(batch), name)


def build(host, name, level, work):
    inputs = [SOURCE / name / "launch.ebi"]
    if name in ("tail", "interval"):
        inputs.append(SOURCE / name / "worker.ebi")
    sources = [shutil.copy2(path, work) for path in inputs]
    command = [host.ebi, "build", *sources, f"-O{level}"]
    objects = work / "objects"
    host.run(*command, "-o", objects)
    abi = json.loads((objects / "launch.abi.json").read_bytes())
    public = [e for e in abi["entries"] if e["visibility"] == "external"]
    check(abi["optimization"] == level and abi["resource_context"] and len(public) == 1
          and not public[0]["parameters"]
          and public[0]["symbol"] == "ebi_6_launch_main_0"
          and public[0]["payload"]["type"] == "ebi:u32()", public)
    host.link(host.out / "reference", host.out / "host.o", *sorted(objects.glob("*.o")))
    batch = work / "batch"
    command += ["--standalone", "--link-runtime", host.runtime, "-o", batch]
    host.run(*command)
    published = json.loads((batch / "launch.abi.json").read_bytes())
    validate_frames(published)
    for field in ("optimization", "entries", "runtime_imports", "status"):
        check(abi[field] == published[field], (name, level, field))
    for field in ("frame_abi", "receives", "yields", "invokes"):
        check(abi.get(field) == published.get(field), (name, level, field))
    if level == 3 and name in ("managed", "resume"):
        check_replay(host, name, command, batch)
    return Path(shutil.copy2(batch / "launch.run", host.out / "isolated"))


def run(host, gc):
    host.compile(SOURCE / "host.cpp", host.out / "host.o", "-UNDEBUG", f"-DTEST_VIEWS={int(gc)}")
    (host.out / "isolated").mkdir()
    programs = ["resume", "fault", "forever", "typed", "memory", "tail", "interval"]
    if gc:
        programs.append("managed")
    baseline = {}
    for level in range(4):
        count = 0
        for name in programs:
            # Both programs run after deleting the staged sources and objects.
            with TemporaryDirectory(dir=host.out) as folder:
                image = build(host, name, level, Path(folder))
            check(list(image.parent.iterdir()) == [image], image.parent)
            for mode in MODES:
                for index, case in enumerate(cases(name, mode)):
                    site = (name, level, mode, *case[:3])
                    expected = reference(host, mode, case, gc, site)
                    observe(image, mode, case, gc, expected, site)
                    # Physical frame estimates can change with optimization.
                    stable = {k: v for k, v in expected.items()
                              if k not in ("stack_last_native_request", "stack_last_work_request")}
                    compare(baseline.setdefault((name, mode, index), stable), stable, site)
                    if not level and not index and mode == "cooperative":
                        observe(image, mode, case, gc, expected, site, report=False)
                    count += 1
        print(f"PASS V3B O{level}, {count} matching host and standalone runs", flush=True)


if __name__ == "__main__":
    compiler, cxx, runtime, views = sys.argv[1:]
    with TemporaryDirectory(prefix="ebi-standalone-runtime-") as tmp:
        run(Host([compiler, cxx, runtime, "OFF", tmp], strict=True), views.upper() in ("1", "ON", "TRUE"))
