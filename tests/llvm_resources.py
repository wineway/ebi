"""Real Ebi ELF resource operations and controlled C ABI failure injection."""

import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys

from llvm_frames import validate_frames

EBI, PROBE, CXX, OBJDUMP, RUNTIME = (Path(name).absolute() for name in sys.argv[1:6])
SANITIZE = sys.argv[6].upper() in {"ON", "1", "YES", "TRUE"}
PRODUCTION = Path(sys.argv[7]).absolute()
LINK = shlex.split(" ".join(sys.argv[8:]))
ROOT = Path(__file__).resolve().parents[1]
OUTPUT = EBI.parent / "aot-resources"
OUTPUT.mkdir(exist_ok=True)
COMMANDS = []
ZERO_COSTS = {"native_allocations": 0, "payload_bytes_copied": 0, "gc_heap_words": 0,
              "resource_table_updates": 0}


def run(*args, error=None):
    command = list(map(str, args))
    COMMANDS.append(command)
    process = subprocess.run(command, cwd=OUTPUT, timeout=90, text=True, capture_output=True)
    if process.returncode != (1 if error else 0) or (error and error not in process.stderr):
        raise AssertionError((command, process.returncode, process.stdout[-600:], process.stderr[:1500]))
    return process.stdout


def file_hash(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check_transfer(assembly, level):
    entry = re.search(r"^[0-9a-f]+ <ebi_5_owned_pass_1>:\n(.*?)(?:\n\n|\Z)",
                      assembly, re.M | re.S)
    assert entry and not re.search(r"\bcallq?\b", entry.group()), "unexpected transfer call"
    if level == "-O3":
        # Unchanged rdx (the handle) must reach the caller's output pointer.
        assert re.search(r"\bmovq\s+%rdx,\s*\(%rdi\)", entry.group()), entry.group()


def module(source, out, level, *, probe=False):
    directory = out / source.stem
    flags = ["--emit-asm", "--emit-llvm", "--allocation-report", "--layout-report", "--opt-report"]
    text = run(PROBE, source, directory, level) if probe else run(
        EBI, "build", source, "--backend", "llvm", "--dump-core", "--dump-runtime", *flags,
        level, "-o", directory)
    (directory / "program.core").write_text(text)
    entry = json.loads((directory / f"{source.stem}.abi.json").read_text())
    costs = json.loads((directory / f"{source.stem}.allocation.json").read_text())
    assert costs["native_allocations"] is None and costs["cleanup_count"] is None
    assert costs["ownership"] == entry["ownership"] and entry["ownership"]
    assert costs["transfers"] == entry["transfers"]
    assert entry["runtime_imports"] and all(s.startswith("ebi_rt_v1_") for s in entry["runtime_imports"])
    assert entry["resource_context"] and entry["abi"].endswith("+resources-v1")
    assert "ptr context" in entry["calling_convention"]
    obj = directory / f"{source.stem}.o"
    return obj, entry


def execute(level):
    out = OUTPUT / level[1:]
    out.mkdir(exist_ok=True)
    certified, contract = module(ROOT / "tests/llvm_inputs/certified.ebi", out, level)
    [native] = contract["transfers"]
    assert (native["module"], native["function"], native["arity"]) == ("certified", "second", 2)
    assert native["input"] == 2 and native["requirement"] == "no_alloc"
    assert native["destructor_inputs"] == [] and "ELF" in native["evidence"]
    assert native["transfer"] == native["whole_function"] == ZERO_COSTS, native
    packet, normal = module(ROOT / "tests/drop_cases/packet.ebi", out, level)
    owned, controlled = module(ROOT / "tests/llvm_inputs/owned.ebi", out, level, probe=True)
    deferred, waiting = module(ROOT / "tests/llvm_inputs/owned_wait.ebi", out, level, probe=True)
    validate_frames(waiting, (deferred.parent / "owned_wait.before.ll").read_text())
    site, = waiting["yields"]
    assert site["cleanup_count"] == 2 and site["live_bytes"] == 16 and site["frame_bytes"] == 32
    arena, regions = module(ROOT / "tests/llvm_inputs/arena_checks.ebi", out, level)
    assert all(e["visibility"] == "internal" for e in normal["entries"]
               if e["function"] == "packet:encode/1")
    transfers = {t["function"]: t for t in controlled["transfers"]}
    assert set(transfers) == {"pass", "choose"}
    assert transfers["pass"]["input"] == 1 and not transfers["pass"]["destructor_inputs"]
    assert transfers["choose"]["input"] == 2 and transfers["choose"]["destructor_inputs"] == [1]
    assert all(t["transfer"] == ZERO_COSTS for t in transfers.values())
    assert transfers["pass"]["whole_function"] == transfers["pass"]["transfer"]
    assert transfers["choose"]["whole_function"] == dict.fromkeys(ZERO_COSTS)
    for stem in ("owned.before.ll", "owned.ll"):
        data = (out / "owned" / stem).read_text()
        identity = re.search(r"define [^\n]+@ebi_5_owned_pass_1\(.*?^}", data, re.S | re.M)
        assert identity and "call " not in identity.group(), "direct owner transfer called a helper"
    ir = (out / "owned/owned.before.ll").read_text()
    for target in ("release", "drop"):
        assert f"musttail call i32 @ebi_5_owned_{target}_2(ptr %out, ptr %context," in ir
    code = run(OBJDUMP, "-d", owned)
    (out / "owned/object.asm").write_text(code)
    check_transfer(code, level)
    executable = out / "runner"
    flags = ["-std=c++20", "-O2", "-march=x86-64", "-fno-lto", "-pthread"]
    if SANITIZE:
        flags.extend(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])

    def link_driver(path, library, *defines):
        driver = path.with_suffix(".o")
        run(CXX, *flags, "-I", ROOT / "src/runtime", *defines, "-c",
            ROOT / "tests/llvm_resources.cpp", "-o", driver)
        run(CXX, *flags, *LINK, driver, packet, owned, deferred, arena, certified, library, "-o", path)

    link_driver(executable, RUNTIME, "-DEBI_RT_TESTING=1")
    disasm = run(OBJDUMP, "-d", executable)
    (out / "linked.asm").write_text(disasm)
    check_transfer(disasm, level)
    for name in ("alloc", "drop", "read", "write", "copy", "free", "freeze",
                 "arena_open", "arena_alloc", "arena_close"):
        assert f"<ebi_rt_v1_{name}>" in disasm
    before, after, errors = normal["atoms"], controlled["atoms"], regions["atoms"]
    labels = [before["enomem"], before["system_limit"], after["bounds"],
              after["system_limit"], errors["bounds"], errors["enomem"], errors["system_limit"]]
    rows = run(executable, *labels)
    production = out / "production"
    link_driver(production, PRODUCTION)
    assert "ebi_rt_test_fail_next" not in run(OBJDUMP, "-t", production)
    ordinary = run(production, *labels).splitlines()
    assert len(ordinary) == 48 and set(ordinary).issubset(rows.splitlines())
    costs = {}
    fields = ("allocations", "releases", "implicit_drops", "explicit_frees", "freezes",
              "snapshots", "zeroed_bytes", "copied_bytes", "chunks", "arena_closes")
    for line in rows.splitlines():
        name, *values = line.split()
        assert name not in costs
        costs[name] = dict(zip(fields, map(int, values), strict=True))
    assert len(costs) == 56, sorted(costs)
    return {"costs": costs, "production_cases": [line.split()[0] for line in ordinary],
            "sha256": {p.name: file_hash(p) for p in
                       (packet, owned, deferred, arena, certified, executable, production)},
            "abi": normal["abi"], "probe_abi": controlled["abi"]}


def reject_unsupported():
    # A terminal try/after is supported. General handlers and borrowed
    # binary returns remain outside the controlled calling convention.
    cases = [("no_catch", "run/0", "() -> ok", """run() ->
    {ok, B} = ebi_mem:alloc(1),
    try ok catch error:_ -> ok after ebi_mem:free(B) end.""", "catch requires a literal"),
             ("no_borrowed", "run/1", "(binary()) -> binary()", """run(B) ->
    {ok, Tmp} = ebi_mem:alloc(1),
    ok = ebi_mem:free(Tmp),
    B.""", "cannot transfer a borrowed value"),
             ("ambiguous", "run/1", "(boolean()) -> binary()", """run(Flag) ->
    {ok, B} = ebi_mem:alloc(2),
    case Flag of true -> fresh(3); false -> B end,
    ebi_mem:freeze(B).
-spec fresh(non_neg_integer()) -> buffer().
fresh(N) ->
    {ok, B} = ebi_mem:alloc(N),
    B.""", "conditional ownership requires an alias-aware cleanup")]
    for name, export, spec, body, message in cases:
        path, out = OUTPUT / f"{name}.ebi", OUTPUT / f"out-{name}"
        path.write_text(f"-module({name}).\n-export([{export}]).\n-spec run{spec}.\n{body}\n")
        run(EBI, "check", path)
        run(EBI, "build", path, "--backend", "llvm", "-o", out, error=message)
        assert not out.exists()


def check_handoffs(level):
    # Independent, fully valid Ebi sources using the same ABI. Recheck the
    # resulting objects against the original source. Never execute a mismatch.
    base = OUTPUT / level[1:] / "handoffs"
    borrowed, owned = "buffer()", "unique(buffer())"

    def compile_case(case, types, body, claim=None):
        path = base / case / "origin.ebi"
        path.parent.mkdir(exist_ok=True, parents=True)
        out = path.parent / "out"
        name = f"hand/{len(types)}"
        requirement = f"-check({{{name}, [{claim}]}}).\n" if claim else ""
        path.write_text(f"-module(origin).\n-export_ebi([{name}]).\n{requirement}"
                        f"-spec hand({', '.join(types)}) -> buffer().\nhand{body}.\n")
        run(PROBE, path, out, level)
        run(PROBE, path, out, level, "--verify-only")
        return path, out

    base_source, ordinary = compile_case("baseline", [borrowed, owned], "(_, B) -> B", "no_alloc")
    _, swapped = compile_case("other", [owned, borrowed], "(A, _) -> A", "zero_alloc")
    pair, releases = compile_case("releases", [owned, owned], "(_, B) -> B")
    _, first = compile_case("first", [owned, owned], "(A, _) -> A")
    _, extra = compile_case("extra", [borrowed, owned], """(_, B) ->
    {ok, Tmp} = ebi_mem:alloc(1), ok = ebi_mem:free(Tmp), B""")
    _, many = compile_case("many", [owned] * 5, "(_, _, _, _, Last) -> Last")
    for path, claim, position, drops in ((ordinary, "no_alloc", 2, []),
                                         (swapped, "zero_alloc", 1, []),
                                         (many, None, 5, [4, 3, 2, 1])):
        [entry] = json.loads((path / "origin.allocation.json").read_text())["transfers"]
        assert entry["requirement"] == claim and entry["input"] == position
        assert entry["destructor_inputs"] == drops
    for source, replaced, error in [(base_source, swapped, "ORIGIN"), (pair, first, "ORIGIN"),
                                    (base_source, releases, "COST"), (pair, ordinary, "COST"),
                                    (base_source, extra, "COST")]:
        run(PROBE, source, replaced, level, "--verify-only", error=f"E_TRANSFER_{error}")

    # The checked entry is private in production. Confirm it survives LLVM's
    # global optimizer and still carries evidence even with no public caller.
    run(EBI, "build", base_source, "--backend", "llvm", level, "--allocation-report",
        "-o", base / "private")
    [record] = json.loads((base / "private/origin.allocation.json").read_text())["transfers"]
    assert record["requirement"] == "no_alloc" and record["input"] == 2
    rejected = base / "rejected"
    denied = base / "origin.ebi"
    denied.write_text(pair.read_text().replace("-spec", "-no_alloc([hand/2]).\n-spec"))
    run(EBI, "build", denied, "--backend", "llvm", "-o", rejected, error="E_TARGET_CAPABILITY")
    assert not rejected.exists()


def main():
    reject_unsupported()
    results = {level: execute(level) for level in ("-O0", "-O3")}
    for level in results:
        check_handoffs(level)
    assert results["-O0"]["costs"] == results["-O3"]["costs"]
    summary = {"schema": "ebi.native-resources.v1", "source": "instrumented V1 C ABI",
               "measure": "dynamic operation counts and bytes per test case before context exit",
               "runtime_sha256": file_hash(RUNTIME), "production_sha256": file_hash(PRODUCTION),
               "results": results, "commands": COMMANDS,
               "gc_heap_words": None, "peak_stack": None}
    (OUTPUT / "costs.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"Resource ABI passed {len(results['-O3']['costs'])} cases at -O0 and -O3")


if __name__ == "__main__":
    main()
