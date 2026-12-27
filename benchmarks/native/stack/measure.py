"""Paired measurements of the same Ebi O3 public entry with two stack limits."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
from random import Random
import re
import shlex
import shutil
from statistics import median
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
ENTRIES = {"points": "ebi_6_points_sum_coords_2", "wide": "ebi_4_wide_wide_2",
           "worker": "ebi_6_worker_wait_sum_2"}
SOURCES = {m: ROOT / ("examples/stack" if m == "worker" else "tests/llvm_stack") / f"{m}.ebi"
           for m in ENTRIES}
THREADS = ("main", "pthread")
PROFILES = [(thread, module) for thread in THREADS for module in ENTRIES]
# Keep the original order bits, input seeds and ABI batches for points and wide.
ORDER_BITS = dict(zip(PROFILES, (0, 1, 5, 2, 3, 6), strict=True))
POLICIES = ("process", "native")
CONTROL = "preemptive"
PHASES = ("warm", "throughput", "latency")
PERIOD_NS = 100_000
STATS = ("quota mode native_limit work_budget reserve peak_bytes process_peak native_peak "
         "process_pushes process_pops native_pushes native_pops process_allocations process_releases "
         "sync_entries sync_leaves sync_fallbacks last_fallback last_native_request last_work_request "
         "last_headroom used_bytes frames sync_depth process_bytes native_bytes work_reserved "
         "native_reserved limit_failures exit_reclaims").split()
MAILBOX = ("queued pending saved_bytes sends receives timeouts suspensions resumes cancellations "
           "exit_discards").split()
FRAME = "frames used_bytes peak_bytes pushes pops grows allocations exit_reclaims".split()


def arguments():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--ebi", type=Path, default=ROOT / "build/native/ebi")
    cli.add_argument("--runtime", type=Path,
                     default=ROOT / "build/native/src/runtime/libebi_runtime.a")
    cli.add_argument("--output", type=Path, default=ROOT / "build/stack-measurement")
    cli.add_argument("--cxx", default="clang++-21")
    cli.add_argument("--objdump", default="llvm-objdump-21")
    cli.add_argument("--link-flags", default="")
    cli.add_argument("--sanitize", default="OFF")
    cli.add_argument("--seed", type=int, default=271828)
    cli.add_argument("--cpu", type=int, default=min(os.sched_getaffinity(0)))
    cli.add_argument("--smoke", action="store_true", help="two short pairs, correctness only")
    args = cli.parse_args()
    args.output = args.output.absolute()
    args.ebi = args.ebi.absolute()
    args.runtime = args.runtime.absolute()
    args.sanitize = args.sanitize.upper() in {"ON", "YES", "TRUE", "1"}
    for key in ("cxx", "objdump"):
        program = shutil.which(getattr(args, key))
        if not program:
            cli.error(f"missing {key} tool")
        setattr(args, key, Path(program).absolute())
    if args.cpu not in os.sched_getaffinity(0):
        cli.error("CPU outside allowed affinity mask")
    return args


def check(test, detail):
    if not test:
        raise ValueError(detail)


def fingerprint(path):
    return {"bytes": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def host(cpu):
    head = None
    if shutil.which("git"):
        head = subprocess.run(["git", "rev-parse", "--verify", "HEAD"], cwd=ROOT, text=True,
                              capture_output=True, timeout=5).stdout.strip() or None
    governor = Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/scaling_governor")
    result = {"git_head": head, "platform": platform.platform(),
              "libc": platform.libc_ver(), "python": platform.python_version(), "cpu": cpu,
              "governor": governor.read_text().strip() if governor.exists() else None,
              "memory": "first touch on pinned CPU, NUMA policy unchanged",
              "active_benchmark_threads": 1}
    for block in Path("/proc/cpuinfo").read_text().split("\n\n"):
        fields = {k.strip(): v.strip() for line in block.splitlines() if ":" in line
                  for k, v in [line.split(":", 1)]}
        if fields.get("processor") == str(cpu):
            result.update({key: fields.get(key) for key in ("model name", "microcode", "flags")})
            break
    return result


def build(args, run, report):
    out = args.output
    symbols, objects, metadata = [], [], {}
    for module, symbol in ENTRIES.items():
        source = SOURCES[module]
        target = out / module
        core = run(args.ebi, "build", source, "--backend", "llvm", "-O3", "--dump-core",
                   "--dump-runtime", "--emit-llvm", "--emit-asm", "--layout-report",
                   "--allocation-report", "--opt-report", "-o", target)
        (target / "program.core").write_text(core)
        (target / source.name).write_bytes(source.read_bytes())
        abi, costs, opt = [json.loads((target / f"{module}.{suffix}.json").read_text())
                           for suffix in ("abi", "allocation", "opt")]
        decisions = {item["symbol"]: item for item in abi["stack_selection"]}
        check(abi["stack_selection"] == opt["stack_selection"], module)
        choice = decisions["ebi_6_worker_sum_2" if module == "worker" else symbol]
        [entry] = [e for e in abi["entries"] if e["symbol"] == symbol]
        check(entry["visibility"] == "external" and abi["optimization"] == 3 and
              abi["resource_context"] and [p["bytes"] for p in entry["parameters"]] == [1, 1] and
              entry["payload"]["bytes"] == (1 if module == "wide" else 2), entry)
        check(choice["strategy"] == "native-if-granted" and
              choice["no_suspend"] and 0 < choice["machine_frame_bytes"] <= choice["native_frame_bytes"]
              and choice["work"] > 0, choice)
        check(abi["stack_sites"] == costs["stack_sites"] == opt["stack_sites"] and
              all(s["bytes"] == 2 and s["alignment"] == 1 for s in abi["stack_sites"]), module)
        metadata[module] = {"entry": entry, "choice": choice, "entry_choice": decisions[symbol],
                            "sites": abi["stack_sites"], "receives": abi.get("receives", []),
                            "abi": abi["abi"], "compiler": abi["compiler"], "target": abi["target"],
                            "cpu": abi["cpu"], "features": abi["features"]}
        ir = (target / f"{module}.ll").read_text()
        if module == "worker":
            [receive] = abi["receives"]
            check(decisions[symbol]["strategy"] == "process" and not decisions[symbol]["no_suspend"]
                  and abi["status"]["waiting"] == 13 and receive["patterns"] == ["ready", "cancel"]
                  and receive["saved_bytes"] == 0 and receive["cleanup_count"] == 1
                  and receive["state_storage"] == "process-stack" and receive["live_bytes"] == 10
                  and receive["frame_bytes"] == 32 and abi["frame_abi"] == "ebi-resident-frame-v1"
                  and abi["receives"] == costs["receives"] == opt["receives"]
                  and "@ebi_rt_v1_receive_frame(" in ir and "@ebi_rt_v1_sync_enter(" in ir,
                  metadata[module])
            check({s["symbol"]: s["kind"] for s in abi["stack_sites"]} ==
                  {symbol: "caller-reservation", "ebi_6_worker_sum_2": "temporary",
                   "ebi_6_worker_make_point_2": "caller-construction"}, abi["stack_sites"])
            # Both entry and resumption must call the same independently guarded helper.
            before = (target / f"{module}.before.ll").read_text()
            for owner in (symbol + ".owned", receive["callback"]):
                body = re.search(rf"^define [^\n]+@{re.escape(owner)}\(.*?^}}", before, re.M | re.S)
                check(body and "@ebi_6_worker_sum_2(" in body[0], owner)
        symbols += re.findall(r"^define [^\n]+@([-\w.]+)\(", ir, re.M)
        objects.append(target / f"{module}.o")
        (target / "object.asm").write_text(run(args.objdump, "-dr", objects[-1]))

    flags = ["-std=c++20", "-O3", "-march=x86-64", "-fno-lto", "-pthread"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    driver, exe = out / "driver.o", out / "measure"
    runtime = out / "runtime.a"
    if args.runtime.resolve() != runtime.resolve():
        shutil.copyfile(args.runtime, runtime)
    check("ebi_rt_test_fail_next" not in run(args.objdump, "-t", runtime),
          "measurement requires the production runtime without fault injection")
    report["build"] = {
        "ebi": run(args.ebi, "--version").strip(), "compiler": run(args.cxx, "--version").splitlines()[0],
        "sanitize": args.sanitize, "runtime": str(args.runtime), "metadata": metadata}
    report["sources"] = {str(p): fingerprint(p) for p in
                         [args.ebi, HERE / "measure.cpp", Path(__file__), ROOT / "src/runtime/ebi_runtime.h",
                          ROOT / "src/runtime/ebi_mailbox.h", *SOURCES.values()]}
    run(args.cxx, *flags, "-I", ROOT / "src/runtime", "-c", HERE / "measure.cpp", "-o", driver)
    run(args.cxx, *flags, *shlex.split(args.link_flags), driver, *objects, runtime, "-o", exe)
    symbols += ["time_" + module for module in ENTRIES]
    linked = run(args.objdump, "-d", "--disassemble-symbols=" + ",".join(symbols), exe)
    (out / "linked.asm").write_text(linked)
    for module, symbol in ENTRIES.items():
        body = re.search(rf"^[0-9a-f]+ <time_{module}>:\n(.*?)(?:\n\n|\Z)", linked, re.M | re.S)
        check(body, f"missing {module} timing loop")
        calls = re.findall(r"\bcallq?\s+[^\n]*<([^>]+)>", body[1])
        clocks = [i for i, name in enumerate(calls) if "steady_clock" in name]
        timed_calls = [symbol]
        if module == "worker":
            timed_calls.extend(["ebi_rt_v1_send_atom", "ebi_rt_v1_resume"])
        check(len(clocks) == 2 and all(c in calls[clocks[0]+1:clocks[1]] for c in timed_calls)
              and not any(c.endswith("_stats") for c in calls), calls)
    for fn in ("sync_enter", "sync_leave", "stack_push", "stack_pop", "process_enter",
               "process_leave", "receive_frame", "frame_cursor", "frame_grow", "frame_shrink"):
        check(f"<ebi_rt_v1_{fn}>" in linked, f"missing {fn} in final executable")
    return exe, metadata


def snapshot(values):
    split = len(STATS) + len(MAILBOX)
    return {"stack": dict(zip(STATS, values[:len(STATS)], strict=True)),
            "mailbox": dict(zip(MAILBOX, values[len(STATS):split], strict=True)),
            "resident": dict(zip(FRAME, values[split:], strict=True))}


def wait_observations(probe, policy, data, receive):
    parked, sent, resumed = map(snapshot, probe)
    native = policy == "native"
    check(parked["stack"] == sent["stack"], "send changed the parked stack")
    check(parked["resident"] == sent["resident"], "send changed the parked frame")
    for index, step in enumerate((parked, sent, resumed)):
        stack, mail = step["stack"], step["mailbox"]
        pending = int(index < 2)
        sync_calls = 2 - pending
        check(stack["frames"] == pending and stack["used_bytes"] == stack["process_bytes"] ==
              2 * pending and stack["peak_bytes"] == 4 and stack["native_bytes"] == 0 and
              stack["process_allocations"] == 1 and stack["process_releases"] == 1 - pending and
              stack["sync_depth"] == stack["work_reserved"] == stack["native_reserved"] == 0 and
              stack["native_pushes"] == stack["native_pops"] == sync_calls * native and
              stack["process_pushes"] == 1 + sync_calls * (not native) and
              stack["process_pops"] == stack["process_pushes"] - pending and
              stack["sync_entries"] == stack["sync_leaves"] == sync_calls * native and
              stack["sync_fallbacks"] == sync_calls * (not native), stack)
        frame = step["resident"]
        check(frame["frames"] == pending and frame["used_bytes"] == pending * receive["frame_bytes"]
              and frame["peak_bytes"] == receive["frame_bytes"] and frame["pushes"] == 1
              and frame["pops"] == 1 - pending and frame["allocations"] == frame["grows"] == 1
              and frame["exit_reclaims"] == 0, (policy, frame))
        check(mail["pending"] == pending and mail["suspensions"] == 1 and
              mail["saved_bytes"] == pending * receive["saved_bytes"] and
              mail["queued"] == (index == 1) and mail["sends"] == (index > 0) and
              mail["resumes"] == mail["receives"] == 1 - pending and
              not (mail["timeouts"] or mail["exit_discards"] or mail["cancellations"]), mail)
    return {"untimed_input": list(data[:2]), "parked": parked, "sent": sent, "resumed": resumed}


def decode(raw, cpu, order, data, n, metadata):
    profiles = {key: {policy: {} for policy in (*POLICIES, CONTROL)} for key in PROFILES}
    observed = {(key, phase): [] for key in PROFILES for phase in PHASES}
    answers = {}
    for count in (len(data) // 2, n):
        pairs = list(zip(data[:count * 2:2], data[1:count * 2:2], strict=True))
        total = sum(x + y for x, y in pairs)
        answers[count] = {"points": total, "worker": 2 * total,
                          "wide": sum(y - x > 64 for x, y in pairs)}
    rows = raw.splitlines()
    per_thread = len(ENTRIES) * len(PHASES) * (len(POLICIES) + 1)
    first = (order >> 4) & 1
    check([row.split()[0] for row in rows] ==
          [THREADS[first]] * per_thread + [THREADS[1 - first]] * per_thread, "thread order")
    for row in rows:
        thread, module, policy, *numbers, counters, probe, trace = row.split()
        key = thread, module
        phase, actual_cpu, count, elapsed, checksum, errors = map(int, numbers)
        phase = PHASES[phase]
        observed[key, phase].append(policy)
        final = snapshot(json.loads(counters))
        stack = final["stack"]
        observed_wait = json.loads(probe)
        if module == "worker" and phase == "warm":
            profiles[key][policy]["round_trip_check"] = wait_observations(
                observed_wait, policy, data, metadata[module]["receives"][0])
        else:
            check(not observed_wait, "unexpected untimed probe")
        requests = json.loads(trace)
        choice = metadata[module]["choice"]
        check(actual_cpu == cpu and count == (n if phase == "latency" else len(data) // 2)
              and not errors and checksum == answers[count][module], row[:200])
        check(stack["last_native_request"] == choice["native_frame_bytes"] and
              stack["last_work_request"] == choice["work"], (module, choice, stack))
        # The retained slot needs one block per public call. Both fallback
        # helpers fit in that same block, including after resumption.
        blocks = count if module == "worker" or policy != "native" else 0
        check(stack["process_allocations"] == stack["process_releases"] == blocks,
              (module, policy, phase, stack))
        if module == "worker":
            check(final["resident"]["peak_bytes"] == metadata[module]["receives"][0]["frame_bytes"],
                  (module, choice, final))
        else:
            check(not any(final["resident"].values()), (module, choice, final))
        check(len(requests) == (n if phase == "latency" else 0) and
              all(delay >= 0 and service >= 0 and status == 0
                  for delay, service, status in requests), (module, phase))
        if requests:
            check(elapsed == PERIOD_NS * (count - 1) + sum(requests[-1][:2]), elapsed)
        profiles[key][policy][phase] = {
            "elapsed_ns": elapsed, "calls": count, "checksum": checksum, "errors": errors,
            "error_rate": errors / count, "calls_per_second": count * 1e9 / elapsed,
            "ns_per_call": elapsed / count if not requests else None, **final, "requests": requests}
    for key, policies in profiles.items():
        for phase in PHASES:
            first = (order >> ORDER_BITS[key]) & 1
            check(observed[key, phase] == [POLICIES[first], POLICIES[1 - first], CONTROL],
                  (key, phase))
            a, b = [policies[k][phase]["stack"] for k in POLICIES]
            c = policies[CONTROL][phase]["stack"]
            check(a["mode"] == b["mode"] == 2 and c["mode"] == 1 and not c["native_pushes"] and
                  a["native_limit"] == 0 and c["native_limit"] == b["native_limit"] >= b["last_native_request"]
                  and all(a[k] == b[k] == c[k] for k in ("quota", "reserve", "work_budget")),
                  (key, "configuration mismatch"))
    return profiles


def summarize(samples):
    times = [row["throughput"] for row in samples]
    trace = [t for row in samples for t in row["latency"]["requests"]]

    # Nearest rank on all requests. Never take the mean of per-batch P99s.
    def p99(samples):
        return sorted(samples)[math.ceil(0.99 * len(trace)) - 1]

    return {
        "median_ns_per_call": median(t["ns_per_call"] for t in times),
        "median_calls_per_second": median(t["calls_per_second"] for t in times),
        "calls": sum(t["calls"] for t in times),
        "error_rate": sum(t["errors"] for t in times) / sum(t["calls"] for t in times),
        "requests": len(trace), "request_error_rate": sum(t[2] != 0 for t in trace) / len(trace),
        "p99_service_ns": p99(t[1] for t in trace),
        "p99_queue_ns": p99(t[0] for t in trace),
        "p99_arrival_to_completion_ns": p99(t[0] + t[1] for t in trace)}


def compare(rows):
    ratios = sorted(row["native_over_process"] for row in rows)
    mid = median(ratios)
    summary = {"sample_pairs": len(rows), "median_time_ratio": mid,
               "median_delta_ns_per_call": median(row["delta_ns_per_call"] for row in rows),
               "ratio_mad": median(abs(r - mid) for r in ratios),
               "ratio_interval": [ratios[1], ratios[8]] if len(rows) == 10 else None,
               "median_throughput_ratio": median(1 / r for r in ratios)}
    for policy in POLICIES:
        summary[policy] = summarize([row[policy] for row in rows])
    return summary


def collect(args, run, exe, metadata, report):
    pairs, calls, requests = (2, 256, 8) if args.smoke else (10, 8192, 256)
    rng = Random(args.seed)
    # Balance AB and BA per thread and function. Bit 4 controls the first thread.
    orders = [0] * pairs
    for bit in range(5):
        for i in rng.sample(range(pairs), pairs // 2):
            orders[i] |= 1 << bit
    worker_rng = Random(args.seed ^ 0xEB17)
    for bit in (5, 6):
        for i in worker_rng.sample(range(pairs), pairs // 2):
            orders[i] |= 1 << bit
    results = {key: [] for key in PROFILES}
    controls = {key: [] for key in PROFILES}
    report["method"] = {
        "pairs": pairs, "calls_per_batch": calls, "requests_per_batch": requests,
        "seed": args.seed, "input": "Python Random.randbytes, x and y are consecutive bytes",
        "variant": "native_limit 0 or 1048576 bytes on one binary, nonpreemptive mode",
        "control": "preemptive, native_limit 1048576 bytes, excluded from paired ratios",
        "worker_unit": "one wait_sum call, immediate ready send and resume on the same thread",
        "worker_slots": "one retained caller slot and one resident frame, guarded sum before and after the wait",
        "round_trip_check": "separate untimed context on first input, before warmup",
        "order": "randomized balanced AB/BA for every profile and thread order",
        "clock": "std::chrono::steady_clock, nanoseconds",
        "timing": "public Ebi call and output stores, validation and setup outside timer",
        "latency": "single server, fixed arrivals, [queue_ns, service_ns, status], pooled nearest rank",
        "arrival_interval_ns": PERIOD_NS, "ratio": "native / process, paired by input and thread",
        "interval": "order statistics 2 and 9 of 10, nominal 97.85% for iid continuous pairs only"}
    (args.output / "inputs").mkdir(exist_ok=True)
    saved = os.sched_getaffinity(0)
    try:
        os.sched_setaffinity(0, {args.cpu})
        for index, order in enumerate(orders):
            seed = rng.getrandbits(32)
            data = Random(seed).randbytes(2 * calls)
            path = args.output / f"inputs/{index}.bin"
            path.write_bytes(data)
            raw = run(exe, path, requests, PERIOD_NS, order)
            profiles = decode(raw, args.cpu, order, data, requests, metadata)
            digest = fingerprint(path)["sha256"]
            for key in PROFILES:
                sample = profiles[key]
                a, b = [sample[p]["throughput"]["ns_per_call"] for p in POLICIES]
                shared = {"index": index, "seed": seed, "input": f"inputs/{path.name}",
                          "input_sha256": digest, "first_thread": THREADS[(order >> 4) & 1]}
                controls[key].append({**shared, **sample.pop(CONTROL)})
                results[key].append({**shared, "first": POLICIES[(order >> ORDER_BITS[key]) & 1],
                                     "native_over_process": b / a, "delta_ns_per_call": b - a,
                                     **sample})
    finally:
        os.sched_setaffinity(0, saved)
    def profile(thread, module):
        return {"thread": thread, "module": module,
                "unit": "wait-send-resume" if module == "worker" else "public-call"}

    report["profiles"] = [{**profile(thread, module), "summary": compare(rows),
                           "pairs": rows} for (thread, module), rows in results.items()]
    report["preemptive_control"] = [
        {**profile(thread, module), "summary": summarize(rows), "samples": rows}
        for (thread, module), rows in controls.items()]


def main():
    args = arguments()
    args.output.mkdir(parents=True, exist_ok=True)
    summary = args.output / "measurement.txt"
    summary.unlink(missing_ok=True)
    report = {"schema": "ebi.stack-pairs.v2", "smoke": args.smoke, "commands": [],
              "invocation": [sys.executable, "-B", *sys.argv], "cwd": str(Path.cwd()),
              "scope": "public LLVM AOT entries and same-thread mailbox round trips",
              "limitations": ["local fiber only, no OS blocking receive or external sender",
                              "host queue includes wakeup delay, no external service clients",
                              "immediate ready send, no separate waiting or scheduling time inferred",
                              "cold startup and first dispatch not measured separately",
                              "fresh context per phase, timings include runtime dispatch and guards",
                              "host noise and serial samples preclude a release or regression decision"],
              "longest_safepoint_interval_ns": None, "other_process_wait_ns": None,
              "os_wait_ns": None, "suspended_time_ns": None,
              "stack_switches": None, "gc_heap_bytes": None, "native_allocator_bytes": None,
              "copied_bytes": None, "regression": None, "release": None}

    def run(*command):
        command = list(map(str, command))
        report["commands"].append(command)
        p = subprocess.run(command, cwd=args.output, text=True, capture_output=True, timeout=90)
        if p.returncode or re.search(r"runtime error:|ERROR: (?:Address|Leak)Sanitizer", p.stderr):
            raise RuntimeError((command, p.returncode, p.stderr[:1800], p.stdout[-300:]))
        return p.stdout

    try:
        report["host"] = host(args.cpu)
        exe, metadata = build(args, run, report)
        collect(args, run, exe, metadata, report)
        artifacts = [exe, args.output / "runtime.a", args.output / "driver.o", args.output / "linked.asm"]
        for module in ENTRIES:
            artifacts.extend(p for p in (args.output / module).iterdir() if p.is_file())
        report["artifacts"] = {str(p.relative_to(args.output)): fingerprint(p) for p in artifacts}
        report["status"] = "verified"
    except Exception as exc:
        report.update(status="failed", error=str(exc))
        raise
    finally:
        (args.output / "measurement.json").write_text(json.dumps(report, separators=(",", ":")) + "\n")
    lines = ["Worker includes a guarded helper before and after the wait, plus send and resume.",
             "thread module limit0-ns/call limit1MiB-ns/call median-paired-ratio "
             "limit0-calls/s limit1MiB-calls/s limit0-P99-ns limit1MiB-P99-ns"]
    for row in report["profiles"]:
        s = row["summary"]
        a, b = s["process"], s["native"]
        lines.append(f"{row['thread']} {row['module']} {a['median_ns_per_call']:.2f} "
                     f"{b['median_ns_per_call']:.2f} {s['median_time_ratio']:.3f} "
                     f"{a['median_calls_per_second']:.0f} {b['median_calls_per_second']:.0f} "
                     f"{a['p99_arrival_to_completion_ns']} {b['p99_arrival_to_completion_ns']}")
    lines.extend(["Separate preemptive control. No performance threshold.",
                  "thread module ns/call calls/s arrival-to-completion-P99-ns"])
    for row in report["preemptive_control"]:
        s = row["summary"]
        lines.append(f"{row['thread']} {row['module']} {s['median_ns_per_call']:.2f} "
                     f"{s['median_calls_per_second']:.0f} {s['p99_arrival_to_completion_ns']}")
    summary.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
