"""R11. Execute concrete all and sequence instances through scalar C entries."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import call_targets, runtime_function
from llvm_host import Host, check


FIXTURES = Path(__file__).resolve().with_suffix("")
OPERATIONS = {"all": "result:all", "seq": "sequence:sequence"}
OBSERVATIONS = 805


def wrappers(name, op, size):
    # All public callers use the same ABI. A projection lets the host check
    # each success field independently, including the two signed extremes.
    arguments = "ABCD"[:size]
    inputs = ",".join(arguments)
    params = ",".join(["i32()"] * size)
    public = ",".join([*arguments, *(["_"] * (4 - size)), "Pos" if size > 1 else "_"])
    elements = ",".join(f"field({i},{arg})" for i, arg in enumerate(arguments, 1))
    pattern = ",".join("XYZW"[:size])
    if size < 2:
        value = "X" if size else "73"
    else:
        arms = "".join(f"{i} -> {v}; " for i, v in enumerate("XYZW"[:size - 1], 1))
        value = "case Pos of " + arms + "_ -> " + "XYZW"[size - 1] + " end"
    return f"""
-spec gather_{name}{size}({params}) -> result:result({{{params}}}).
gather_{name}{size}({inputs}) -> {op}({{{elements}}}).

-spec {name}{size}(i32(),i32(),i32(),i32(),i32()) -> result:result(i32()).
{name}{size}({public}) ->
    case gather_{name}{size}({inputs}) of
        {{ok,{{{pattern}}}}} -> {{ok,{value}}};
        {{error,R}} -> {{error,R}}
    end.
"""


def sources(root, lawful=False):
    root.mkdir(exist_ok=True)
    for fixture in FIXTURES.glob("*.ebi"):
        source = fixture.read_text()
        if lawful and fixture.name == "result.ebi":
            source = source.replace("\n\n-spec all", "\n-lawful(tuple_all, [all/1]).\n-spec all")
            check(source.count("-lawful(") == 1, fixture)
        if fixture.name == "matrix.ebi":
            entries = ",".join(f"{op}{n}/5" for op in OPERATIONS for n in range(5))
            source = source.replace("-export([", f"-export([{entries},")
            source += "".join(wrappers(name, op, n) for name, op in OPERATIONS.items()
                              for n in range(5))
        (root / fixture.name).write_text(source)


def expansions(dump):
    """Check the selected instances and binding identities after erasure."""
    ordinary = call_targets(dump, "matrix:ordinary/2")
    check(ordinary == ["matrix:tuple_all/1", "matrix:tuple_sequence/1"], ordinary)
    cases = [(f"gather_{op}{n}/{n}", n, None if op == "all" else "result")
             for op in OPERATIONS for n in range(5)]
    cases += [("pack/4", 3, None), ("via_ap/4", 3, "result"), ("choose/3", 3, "choice"),
              ("empty_option/0", 0, "option"), ("options/2", 2, "option"),
              ("literal_result/0", 3, None), ("literal_option/0", 3, "option")]
    targets = set()
    for name, n, provider in cases:
        key = "matrix:" + name
        expected = "sequence:sequence/1" if provider else "result:all/1"
        check(call_targets(dump, key)[0] == expected, key)
        caller = runtime_function(dump, key)
        [target] = re.findall(r"body\[0\] call \S+ -> (\S+)", caller)
        targets.add(target)
        body = runtime_function(dump, target)
        indices = list(map(str, range(n)))
        bindings = {"Field": indices * 2, "Value": indices * 2}
        if provider:
            calls = [f"{provider}:ap/2"] * n + [f"{provider}:pure/1"]
            check(call_targets(dump, target) == calls and body.count(" lambda ") == n, target)
        else:
            check(body.count("] case ::") == n, target)
            bindings["Error"] = [i for i in reversed(indices) for _ in range(2)]
        for label, order in bindings.items():
            pairs = re.findall(rf"\${label}(\d+) :: .*? binding=(\d+)", body)
            check([i for i, _ in pairs] == order and len(set(pairs)) == n
                  and len({b for _, b in pairs}) == n, (target, label, pairs))
    check(len(targets) == len(cases) and dump.count("  instance result:all/1\n") == 7, targets)


def proofs(core, model):
    prefix = "et_result__all__1__"
    laws = ("length", "round_trip", "success_iff", "first_error")
    names = [prefix + name for name in (*laws, "mapped", "promote", "first", "collect", "all", "cases")]
    expected = {f"result:all/1 TupleAll.{law} by {prefix}{law}" for law in laws}
    actual = re.findall(r"^  rocq verified law (.*)$", core, re.M)
    check(len(actual) == len(laws) and set(actual) == expected, actual)
    claims = re.findall(r"^  rocq kernel (\w+) line=(\d+) source=result\.ebi:\d+:\d+ axioms=\[\]$",
                        core, re.M)
    check(core.count("  rocq kernel ") == len(claims) == len(names)
          and {name for name, _ in claims} == set(names), claims)
    lines = model.splitlines()
    for name, line in claims:
        check(lines[int(line) - 1].startswith(f"Polymorphic Definition {name}@{{u +}}"), name)


def inspect(out, level, inline):
    abi = json.loads((out / "matrix.abi.json").read_bytes())
    check(abi["optimization"] == level and abi["variant_options"]["inline"] == inline,
          (level, abi["variant_options"]))
    public = {e["function"]: e for e in abi["entries"] if e["visibility"] == "external"}
    names = [f"{op}{n}/5" for op in OPERATIONS for n in range(5)]
    plain = ("empty/0", "optional/3", "bytes_all/0", "bytes_ap/0")
    names += ["mixed/5", "heterogeneous/5", "custom/4", "ordinary/2", *plain]
    check(public.keys() == {"matrix:" + name for name in names}, public)
    for name in names:
        entry = public["matrix:" + name]
        check(entry["tagged"] == (name not in plain)
              and entry["payload"]["type"] == "ebi:i32()" and entry["payload"]["bytes"] == 4
              and len(entry["parameters"]) == int(name[-1])
              and all(p["type"] == "ebi:i32()" and p["passing"] == "scalar"
                      for p in entry["parameters"]), entry)
    for suffix in ("before.ll", "ll"):
        ir = (out / f"matrix.{suffix}").read_text()
        check("et_result__" not in ir and "TupleAll" not in ir
              and not re.search(r"\b(?:call|invoke)\b[^@\n]*%\S+\(", ir), suffix)
    atoms = [abi["atoms"][f"e{i}"] for i in range(1, 5)]
    check(len(set(atoms)) == 4 and min(atoms) >= 16, atoms)
    return public, atoms


def execute(host, root, level, inline, lawful):
    out = root / "release"
    command = [host.ebi, "build", "matrix.ebi", f"-O{level}", "--emit-llvm", "--dump-core",
               "--dump-runtime", "-o", out.name]
    if not inline:
        command.append("--no-inline")
    env = os.environ.copy()
    if lawful:
        command += ["--emit-rocq", "release/Laws.v"]
    else:
        env.update(EBI_ROCQ=str(root / "missing"), EBI_ROCQCHK=str(root / "missing"))
    p = subprocess.run(command, cwd=root, capture_output=True, text=True, env=env, timeout=600)
    check(p.returncode == 0 and not p.stderr, (command, p.returncode, p.stderr[-1800:]))
    core, runtime = p.stdout.split("runtime-core entry=")
    expansions(p.stdout)
    if lawful:
        proofs(core, (out / "Laws.v").read_text())
    else:
        check("  rocq " not in core, core[-500:])
    public, atoms = inspect(out, level, inline)
    probe = host.out / "probe"
    host.link(probe, host.out / "host.o", *sorted(out.glob("*.o")),
              flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
    trace = host.run(probe, *map(str, atoms))
    check(len(trace.splitlines()) == OBSERVATIONS, trace[-300:])
    return {"runtime": runtime, "entries": public, "reasons": atoms, "trace": trace}


def run(work, args):
    lawful = args[-1] == "--laws"
    if lawful:
        args = args[:-1]
    host = Host([str(Path(args[0]).resolve()), *args[1:4], work, *args[4:]], strict=True)
    host.compile(FIXTURES / "matrix.cpp", work / "host.o", "-UNDEBUG")
    sources(work / "ordinary")
    if lawful:
        sources(work / "lawful", True)
    for level in range(4):
        # The law suite uses one independent kernel replay per level.
        for inline in ([level % 2 == 0] if lawful else [True, False]):
            ordinary = execute(host, work / "ordinary", level, inline, False)
            if lawful:
                checked = execute(host, work / "lawful", level, inline, True)
                for key in ordinary:
                    check(checked[key] == ordinary[key], (level, key, "changed after law erasure"))
            print("PASS", "lawful" if lawful else "ordinary", f"O{level}",
                  "inline" if inline else "--no-inline", f"31 combinations, {OBSERVATIONS} observations",
                  flush=True)


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-tuple-expansion-") as directory:
        run(Path(directory), sys.argv[1:])
