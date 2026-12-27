"""D17-D22 caller slots and stack selection in actual LLVM objects on Linux x86-64."""

from collections import Counter
import csv
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys

EBI, CXX, OBJDUMP, RUNTIME = (Path(arg).absolute() for arg in sys.argv[1:5])
SANITIZE = sys.argv[5].upper() in {"ON", "TRUE", "YES", "1"}
OUTPUT = Path(sys.argv[6]).absolute()
LINK = shlex.split(" ".join(sys.argv[7:]))
ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "tests/llvm_stack"
COMMANDS = []
OPTIONS = ["--dump-core", "--dump-runtime", "--emit-llvm", "--emit-asm", "--layout-report",
           "--opt-report", "--allocation-report"]
SUM, MAKE = "ebi_6_points_sum_coords_2", "ebi_6_points_make_point_2"
WIDE, SPAN = "ebi_4_wide_wide_2", "ebi_4_wide_span_1"
LOOP = "ebi_11_stack_cases_loop_3"
RUNTIME_CALLS = {"ebi_rt_v1_" + name for name in
                 ("stack_push", "stack_pop", "sync_enter", "sync_leave",
                  "process_enter", "process_leave")}
# Parameter widths, result width. These are the externally callable functions.
EXPORTS = {
    "points": {SUM: ([1, 1], 2), "ebi_6_points_main_0": ([], 2)},
    "wide": {WIDE: ([1, 1], 1)},
    "stack_cases": {**{"ebi_11_stack_cases_" + name + "_2": ([1, 1], 2)
                       for name in ("narrow", "nested", "fault")}, LOOP: ([4, 1, 1], 1)},
}
SSA = r"%[-\w.]+"
COPY_OR_HEAP = re.compile(r"\b(?:memcpy|memmove|malloc|calloc|realloc|free|_Znwm|ebi_rt_v1_alloc)\b")


def check(condition, detail):
    if not condition:
        raise AssertionError(detail)


def run(*args, error=None):
    command = list(map(str, args))
    COMMANDS.append(command)
    process = subprocess.run(command, cwd=OUTPUT, timeout=90, text=True, capture_output=True)
    if (process.returncode != (1 if error else 0) or (error and error not in process.stderr)
            or re.search(r"runtime error:|ERROR: (?:Address|Leak)Sanitizer", process.stderr)):
        raise AssertionError((command, process.returncode, process.stdout[-1000:],
                              process.stderr[:2000]))
    return process.stderr if error else process.stdout


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def fixtures():
    # Keep the spec programs intact, including guards and the local annotations.
    spec = (ROOT / "spec/06-regions.md").read_text()
    points = (SOURCE / "points.ebi").read_text()
    wide = (SOURCE / "wide.ebi").read_text()
    header = "-module(wide).\n-export([wide/2]).\n"
    check(points in spec and wide.startswith(header) and wide[len(header):] in spec, "spec drift")

    bad = OUTPUT / "rejected"
    bad.mkdir(exist_ok=True)
    out = bad / "unchanged"
    out.mkdir(exist_ok=True)
    marker = out / "marker"
    marker.write_bytes(b"previous build")
    error = run(EBI, "build", SOURCE / "points.ebi", "--backend", "llvm",
                "--llvm-target", "missing", "-o", out, error="unknown LLVM target")
    check("missing" in error, error)
    # The production heap linker cannot certify a stack-using module.
    error = run(EBI, "build", SOURCE / "points.ebi", "--link-runtime", RUNTIME,
                "-o", out, error="E_LINK_UNSUPPORTED")
    check("stack" in error, error)
    (bad / "points.ebi").write_text(points.replace("local(point())", "point()"))
    error = run(EBI, "build", bad / "points.ebi", "--backend", "llvm",
                "-o", out, error="E_LOCAL_ESCAPE")
    check("points.ebi:7:9" in error and "points.ebi:8:5" in error, error)
    (bad / "wide.ebi").write_text(wide.replace("[wide/2]", "[wide/2,span/1]"))
    run(EBI, "build", bad / "wide.ebi", "--backend", "llvm",
        "-o", out, error="E_EXPORT_RESOURCE")
    check(list(out.iterdir()) == [marker] and marker.read_bytes() == b"previous build",
          "rejected build published files")


def audit_metadata(module, reports):
    abi, layout, costs, opt = reports
    check(abi["entries"] == layout["entries"] and abi["resource_context"] and
          "ptr context" in abi["calling_convention"], (module, "ABI"))
    check(set(abi["runtime_imports"]) == RUNTIME_CALLS, abi["runtime_imports"])
    expected_status = {"ok": 0, "badarith": 1, "badarg": 2, "not_owner": 8, "closed": 9,
                       "resource_system_limit": 12}
    check(all(abi["status"][k] == v for k, v in expected_status.items()), abi["status"])
    entries = {e["symbol"]: e for e in abi["entries"]}
    public = {symbol: ([arg["bytes"] for arg in entry["parameters"]], entry["payload"]["bytes"])
              for symbol, entry in entries.items() if entry["visibility"] == "external"}
    check(public == EXPORTS[module], public)
    if module == "points":
        payload = entries[MAKE]["payload"]
        check(payload["region"] == "caller stack" and payload["bytes"] == 2 and
              payload["alignment"] == 1 and payload["offsets"] == [0, 1], payload)
    if module == "wide":
        [argument] = entries[SPAN]["parameters"]
        check(argument["passing"] == "pointer" and argument["offsets"] == [0, 1], argument)

    sites = abi["stack_sites"]
    check(sites == costs["stack_sites"] == opt["stack_sites"], (module, "site report drift"))
    expected = {
        "points": [(MAKE, "caller-construction"), (SUM, "caller-reservation")],
        "wide": [(WIDE, "temporary")],
        "stack_cases": [("ebi_11_stack_cases_" + name + "_2", "caller-construction")
                        for name in ("make", "checked_point")] +
                       [("ebi_11_stack_cases_" + name + "_2", "caller-reservation")
                        for name in ("nested", "fault")] * 2 +
                       [("ebi_11_stack_cases_narrow_2", "temporary"), (LOOP, "temporary")],
    }
    check(Counter((s["symbol"], s["kind"]) for s in sites) == Counter(expected[module]), sites)
    check(len({(s["symbol"], s["value_id"]) for s in sites}) == len(sites), sites)
    for site in sites:
        check(site["bytes"] == 2 and site["alignment"] == 1 and site["value_id"] > 0
              and f"{module}.ebi:" in site["source"], site)
    check(abi["stack_selection"] == opt["stack_selection"], (module, "selection report drift"))
    selection = {e["symbol"]: e for e in abi["stack_selection"]}
    owners = {s["symbol"] for s in sites if s["kind"] in ("temporary", "caller-reservation")}
    check(set(selection) == owners, (module, selection))
    for symbol in owners:
        choice = selection[symbol]
        if symbol == LOOP:
            check(choice["strategy"] == "process" and choice["work"] is None and
                  choice["reason"], choice)
        else:
            check(choice["strategy"] == "native-if-granted" and choice["no_suspend"] and
                  choice["work"] > 0 and
                  0 < choice["machine_frame_bytes"] <= choice["native_frame_bytes"], choice)
    return selection


def definitions(ir):
    return dict(re.findall(r"^define [^\n]+@([-\w.]+)(\(.*?^})", ir, re.M | re.S))


def check_dispatch(module, optimized, choices):
    # Ownership precedes dispatch. Only the granted variant may take the
    # address of a native pair, even after optimization and inlining.
    functions = definitions(optimized)
    for symbol in EXPORTS[module]:
        public = functions[symbol]
        enter = public.find("@ebi_rt_v1_process_enter(")
        leave = public.find("@ebi_rt_v1_process_leave(")
        check(0 <= enter < leave and "@ebi_rt_v1_sync_enter(" not in public[:enter],
              (symbol, "unprotected public entry"))
    for symbol, choice in choices.items():
        bodies = [body for name, body in functions.items()
                  if name == symbol or name.startswith(symbol + ".")]
        guarded = [body for body in bodies if "@ebi_rt_v1_sync_enter(" in body]
        if choice["strategy"] == "process":
            check(not guarded and all(".native(" not in body for body in bodies), symbol)
            continue
        [gate] = guarded
        request = f'i64 {choice["native_frame_bytes"]}, i64 {choice["work"]}'
        guard = re.search(r"@ebi_rt_v1_sync_enter\([^\n]*" + request + r"\)", gate)
        check(guard and guard.start() < gate.find("@" + symbol + ".native(")
              < gate.find("@ebi_rt_v1_sync_leave(") and "alloca [2 x i8]" not in gate,
              (symbol, "guard and frame request"))
        native = functions[symbol + ".native"]
        process = functions[symbol + ".process"]
        slots = re.findall(rf"({SSA}) = alloca \[2 x i8\]", native)
        supplied = re.findall(rf"@ebi_rt_v1_stack_push\([^\n]+, ptr (?:nonnull )?({SSA})\)",
                              native)
        check(slots and sorted(slots) == sorted(supplied),
              (symbol, "native storage", slots, supplied))
        uses = re.findall(r"@ebi_rt_v1_stack_push\(([^\n]+)\)", process)
        check(len(uses) == len(slots) and all(args.endswith("ptr null") for args in uses),
              (symbol, "process storage"))
    return list(functions)


def check_fields(body, slot, action):
    # Follow the original pointer, independent of SSA numbering. The two field
    # stores in make_point (or wide) must target this slot, not a local copy.
    pointers = re.findall(rf"({SSA}) = getelementptr .*?\{{ i8, i8 \}}, ptr {re.escape(slot)}, "
                          r"i32 0, i32 ([01])", body)
    accesses = set()
    for address, index in pointers:
        if re.search(rf"{action} i8[^\n]*, ptr {re.escape(address)}(?:,|\n)", body):
            accesses.add(index)
    check(accesses == {"0", "1"}, (slot, action, body[:2000]))


def check_slot(ir, caller, callee):
    functions = definitions(ir)
    calls = 0
    for symbol, body in functions.items():
        if not symbol.startswith(caller) or "@ebi_rt_v1_stack_push(" not in body:
            continue
        # push writes the selected address to a pointer-sized result. Follow
        # that exact address to the callee and the eventual pop.
        push = re.search(rf"@ebi_rt_v1_stack_push\(ptr ({SSA}), ptr {SSA}, i64 2, i64 1,", body)
        check(push, (symbol, "missing two-byte reservation"))
        loaded = re.search(rf"({SSA}) = load ptr, ptr {re.escape(push[1])},", body[push.end():])
        check(loaded, (symbol, "missing selected address"))
        slot = loaded[1]
        call = re.search(rf"@{callee}(?:\.[-\w.]+)?\(([^\n)]*)\)", body)
        check(call and call.start() > push.end() and
              call[1].split(", ")[0 if caller == SUM else 2] == "ptr " + slot, (symbol, slot))
        check(re.search(rf"@ebi_rt_v1_stack_pop\(ptr {SSA}, ptr {re.escape(slot)}\)",
                        body[call.end():]), (symbol, "slot not released"))
        if caller == SUM:
            check_fields(body[call.end():], slot, "load")
        else:
            check_fields(body[:call.start()], slot, "store")
        calls += 1
    check(calls, (caller, "missing real call"))
    if callee == MAKE:
        constructors = [body for symbol, body in functions.items()
                        if symbol.startswith(MAKE) and "store i8" in body]
        check(constructors, "missing make_point definition")
        for body in constructors:
            output = re.match(rf"\(ptr ({SSA}),", body)
            check(output and "alloca " not in body and "@ebi_rt_v1_stack_" not in body,
                  "constructor allocated storage")
            check_fields(body, output[1], "store")


def compile_module(module, level, out):
    directory = out / module
    source = SOURCE / (module + ".ebi")
    core = run(EBI, "build", source, "--backend", "llvm", *OPTIONS, "-O" + str(level),
               "-o", directory)
    (directory / "program.core").write_text(core)
    (directory / source.name).write_bytes(source.read_bytes())

    def artifact(extension):
        return directory / (module + "." + extension)

    reports = [json.loads(artifact(kind + ".json").read_text())
               for kind in ("abi", "layout", "allocation", "opt")]
    obj = artifact("o")
    check(all(r["optimization"] == level and r["object_bytes"] == obj.stat().st_size
              for r in reports), (module, "wrong object or optimization level"))
    selection = audit_metadata(module, reports)
    before, after = (artifact(name).read_text() for name in ("before.ll", "ll"))
    disassembly = run(OBJDUMP, "-dr", obj)
    (directory / "object.asm").write_text(disassembly)
    for stage in (before, after, artifact("s").read_text(), disassembly):
        check(not COPY_OR_HEAP.search(stage), (module, "copy or heap fallback"))
    if module == "points":
        check_slot(before, SUM, MAKE)
    elif module == "wide":
        check_slot(before, WIDE, SPAN)
    else:
        loops = [body for symbol, body in definitions(before).items()
                 if symbol.startswith(LOOP) and "@ebi_rt_v1_stack_push(" in body]
        check(loops and all("@" + LOOP not in body for body in loops), "recursive loop call")
    return obj, selection, check_dispatch(module, after, selection)


def execute(level, driver, flags):
    out = OUTPUT / f"O{level}"
    out.mkdir(exist_ok=True)
    objects, choices, symbols = [], {}, []
    for module in EXPORTS:
        obj, selection, names = compile_module(module, level, out)
        objects.append(obj)
        choices.update(selection)
        symbols.extend(names)
    executable = out / "runner"
    run(CXX, *flags, *LINK, driver, *objects, RUNTIME, "-o", executable)
    code = run(OBJDUMP, "-d", "--disassemble-symbols=" + ",".join(symbols), executable)
    (out / "linked.asm").write_text(code)
    check(not COPY_OR_HEAP.search(code) and all(f"<{name}>" in code for name in RUNTIME_CALLS),
          "linked helpers")
    if level == 0:
        for symbol in (MAKE, SPAN):
            check(re.search(rf"\bcallq?\s+.*<{symbol}(?:\.[-\w.]+)?>", code),
                  (symbol, "no linked call with inlining disabled"))
    arguments = [choices[symbol][field] for symbol in (SUM, WIDE)
                 for field in ("native_frame_bytes", "work")]
    raw = run(executable, *arguments)
    (out / "counters.txt").write_text(raw)
    rows = {}
    for row in csv.DictReader(raw.splitlines(), delimiter=" "):
        name = row.pop("case")
        check(name not in rows, name)
        rows[name] = {key: int(value) for key, value in row.items()}
    check(len(rows) == 76, ("incomplete matrix", list(rows)))
    for mode in ("native", "baseline", "preemptive", "unknown"):
        check(rows["pairs." + mode]["result"] == 65536 * 255 and
              rows["intervals." + mode]["result"] == 191 * 192 // 2, mode)
    return rows


def main():
    OUTPUT.mkdir(exist_ok=True, parents=True)
    report = OUTPUT / "report.json"
    report.unlink(missing_ok=True)
    fixtures()
    flags = ["-std=c++20", "-O2", "-march=x86-64", "-pthread", "-fno-lto"]
    if SANITIZE:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    driver = OUTPUT / "driver.o"
    run(CXX, *flags, "-I", ROOT / "src/runtime", "-c", SOURCE / "driver.cpp", "-o", driver)
    matrix = {level: execute(level, driver, flags) for level in range(4)}
    # Optimization can change machine-frame and work estimates, never semantics.
    for level in (1, 2, 3):
        for name, initial in matrix[0].items():
            final = matrix[level][name]
            for field in ("status", "result", "peak_bytes", "process_peak", "native_peak",
                          "process_pushes", "native_pushes", "limit_failures", "last_fallback",
                          "exit_reclaims"):
                check(initial[field] == final[field], (level, name, field, initial, final))
    artifacts = [EBI, RUNTIME, driver, SOURCE / "driver.cpp", *SOURCE.glob("*.ebi")]
    artifacts.extend(path for path in OUTPUT.glob("O[0-3]/**/*") if path.is_file())
    report.write_text(json.dumps({
        "compiler": run(CXX, "--version").splitlines()[0],
        "commands": COMMANDS,
        "sha256": {str(path): digest(path) for path in sorted(artifacts)},
        "pairs_per_function_per_policy": 65536,
        "stack_address_check": "pthread_getattr_np, native inside stack and process outside",
        "runs": matrix,
    }, indent=2) + "\n")
    print("LLVM stack O0-O3 covered 65536 byte pairs per function and policy,", len(matrix[0]),
          "counter checks per level")


if __name__ == "__main__":
    main()
