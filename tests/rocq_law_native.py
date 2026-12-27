"""B15. Compare the same effectful native binds with and without checked Monad laws."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from law_fixtures import LAWS, OPS
from llvm_host import Host, check
from monad_fixtures import MONAD


TESTS = Path(__file__).resolve().parent
INSTANCES = ("option", "result")
START = """-module(law_trace).
-export([run_option/4, run_result/4]).

-spec bind(M(A), fun((A) -> M(B))) -> M(B) when M :: monad().
bind(R, F) -> M:bind(R, F).

-spec mark(u32()) -> ok.
mark(N) ->
    {ok, B} = heap:zalloc(N),
    ebi_mem:free(B).
"""


def pipeline(kind):
    option = kind == "option"
    module = "bind_" + kind
    wrap = f"{module}:{kind}"
    base = 0 if option else 10

    def reason(atom):
        return "none" if option else "{error, " + atom + "}"

    if option:
        abi = "i32()"
        finish = """Final = bind(Next, make_last_option(B)),
    case Final of none -> -1; {ok, false} -> 0; {ok, true} -> 1 end"""
    else:
        abi = wrap + "(boolean())"
        finish = "bind(Next, make_last_result(B))"
    return f"""
-spec input_{kind}(i32(), i32()) -> {wrap}(i32()).
input_{kind}(Flag, I) ->
    mark({base + 1}),
    case Flag of
        0 -> {reason("missing")};
        1 -> {reason("denied")};
        _ -> {module}:pure(I)
    end.

-spec make_first_{kind}(i32()) -> fun((i32()) -> {wrap}(i32())).
make_first_{kind}(D) ->
    mark({base + 2}),
    _ = 1 div D,
    fun first_{kind}/1.

-spec first_{kind}(i32()) -> {wrap}(i32()).
first_{kind}(I) ->
    mark({base + 3}),
    case I of
        11 -> {reason("first")};
        44 -> {module}:pure(-3);
        55 -> {module}:pure(22);
        _ -> {module}:pure(I)
    end.

-spec make_last_{kind}(i32()) -> fun((i32()) -> {wrap}(boolean())).
make_last_{kind}(D) ->
    mark({base + 4}),
    _ = 1 div D,
    fun last_{kind}/1.

-spec last_{kind}(i32()) -> {wrap}(boolean()).
last_{kind}(I) ->
    mark({base + 5}),
    _ = 1 div I,
    case I of 22 -> {reason("last")}; _ -> {module}:pure(I > 0) end.

-spec run_{kind}(i32(), i32(), i32(), i32()) -> {abi}.
run_{kind}(Flag, I, A, B) ->
    Next = bind(input_{kind}(Flag, I), make_first_{kind}(A)),
    {finish}.
"""


def sources(directory, lawful):
    directory.mkdir()
    (directory / "monad.ebi").write_text(MONAD)
    for kind in INSTANCES:
        filename = f"bind_{kind}.ebi"
        instance = (TESTS / "variants" / filename).read_text()
        check(f"-behaviour(monad, [{kind}/1])." in instance and "-lawful(" not in instance, filename)
        if lawful:
            # Fill a blank line so every executable expression keeps its location.
            request = f"-lawful(monad, [{kind}/1])."
            instance = instance.replace("\n\n", f"\n{request}\n", 1)
            check(request in instance, filename)
        (directory / filename).write_text(instance)
    (directory / "law_trace.ebi").write_text(START + "".join(map(pipeline, INSTANCES)))


def declarations(core, model):
    equations, symbols = set(), {}
    for kind in INSTANCES:
        prefix = f"el_bind_5f{kind}__{kind}__1__"
        module = f"bind_{kind}"
        for operation in OPS:
            symbols[prefix + operation] = module
        for group, laws in LAWS.items():
            for law in laws:
                symbol = prefix + law
                symbols[symbol] = module
                equations.add(f"{module}:{kind}/1 {group}.{law} by {symbol}")
    actual = re.findall(r"^  rocq verified law (.*)$", core, re.M)
    check(len(actual) == 24 and set(actual) == equations, (equations - set(actual), actual))
    kernel = re.findall(r"^  rocq kernel (\w+) line=(\d+) source=(\w+)\.ebi:\d+:\d+ axioms=\[\]$",
                        core, re.M)
    check(len(kernel) == core.count("  rocq kernel ") == 34 and
          {name: module for name, _, module in kernel} == symbols, kernel)
    lines = model.splitlines()
    for name, line, module in kernel:
        check(lines[int(line) - 1].startswith(f"Polymorphic Definition {name}@{{"),
              (name, line, module))


def dispatch(core, abi):
    # Each chain instantiates the generic wrapper twice. Follow both makers
    # to the selected runtime callbacks and the corresponding lowered calls.
    check(len(abi["binds"]) == 4, abi["binds"])
    public = {e["function"]: e for e in abi["entries"] if e["visibility"] == "external"}
    check(public.keys() == {f"law_trace:run_{k}/4" for k in INSTANCES}, public)
    for kind in INSTANCES:
        check(core.count(f"  instance law_trace:bind/2 M=bind_{kind}:{kind}/1\n") == 2, kind)
        entry = public[f"law_trace:run_{kind}/4"]
        result = kind == "result"
        check(entry["tagged"] == result and entry["payload"]["bytes"] == (1 if result else 4), entry)
        rows = [r for r in abi["binds"] if r["function"] == entry["symbol"]]
        check(len(rows) == 2, rows)
        for step, row in zip(("first", "last"), rows):
            target = f"law_trace:{step}_{kind}/1"
            check(f" -> {target} evidence runtime invoked at bind_{kind}.ebi:" in core, target)
            node = row["normalized"]
            check(row["form"] == "hkt" and node["op"] == "BindVariant" and node["success"] == "ok"
                  and node["next"] == target and node["failure"] == "forward"
                  and {"op": "Call", "target": target} in node["operations"], row)


def build(host, directory, level, lawful, *, error=None, **env):
    out = f"O{level}"
    args = [Path(host.ebi).resolve(), "build", "law_trace.ebi", f"-O{level}", "-o", out,
            "--dump-core", "--dump-runtime"]
    if lawful:
        args += ["--emit-rocq", f"{out}/Laws.v"]
    else:
        env.update(EBI_ROCQ=str(directory / "absent"), EBI_ROCQCHK=str(directory / "absent"))
    p = subprocess.run(args, cwd=directory, env={**os.environ, **env},
                       text=True, capture_output=True, timeout=480)
    check(p.returncode == int(error is not None) and (error in p.stderr if error else not p.stderr)
          and not re.search(r"Sanitizer|runtime error:|internal error|terminate called", p.stderr),
          (args, p.returncode, p.stderr[-1200:]))
    if error:
        check("rocq verified" not in p.stdout and "rocq kernel" not in p.stdout
              and "runtime-core" not in p.stdout, p.stdout[-600:])
        return p.stderr
    return p.stdout


def execute(host, directory, level, lawful):
    out = directory / f"O{level}"
    core, runtime = build(host, directory, level, lawful).split("runtime-core entry=")
    if lawful:
        declarations(core, (out / "Laws.v").read_text())
    else:
        check("  rocq " not in core, core[-500:])
    abi = json.loads((out / "law_trace.abi.json").read_bytes())
    check(abi["optimization"] == level, out)
    dispatch(core, abi)
    atoms = [abi["atoms"][name] for name in ("missing", "denied", "first", "last")]
    check(min(atoms) >= 16 and len(set(atoms)) == 4, atoms)
    executable = host.out / "probe"
    host.link(executable, host.out / "driver.o", *sorted(out.glob("*.o")),
              flags=("-Wl,--wrap=ebi_rt_v1_alloc",))
    trace = host.run(executable, *map(str, atoms))
    check(len(trace.splitlines()) == 34, trace)
    return {"trace": trace, "runtime": runtime, "calls": abi["binds"], "entries": abi["entries"]}


def rollback(host, directory):
    out = directory / "O3"

    def snapshot():
        return {p.name: p.read_bytes() for p in out.iterdir()}

    previous = snapshot()
    build(host, directory, 3, True, error="E_ROCQ_TOOL", EBI_ROCQCHK=str(directory / "missing"))
    check(snapshot() == previous, "missing checker changed the native batch")
    result = directory / "bind_result.ebi"
    source = result.read_text()
    check(source.count("-> {error, Why};") == 1, source)
    result.write_text(source.replace("-> {error, Why};", "-> {error, denied};"))
    try:
        diagnostic = build(host, directory, 3, True, error="E_LAW_PROOF")
    finally:
        result.write_text(source)
    check("bind_result:result/1 LawfulMonad.right_identity" in diagnostic, diagnostic)
    check(snapshot() == previous, "invalid Result law changed the native batch")


def main(root, args):
    host = Host([*args[:4], root, *args[4:]], strict=True)
    host.compile(TESTS / "rocq" / "law_trace.cpp", root / "driver.o", "-UNDEBUG")
    ordinary, lawful = root / "ordinary", root / "lawful"
    sources(ordinary, False)
    sources(lawful, True)
    reference = [execute(host, ordinary, level, False) for level in range(4)]
    for level, expected in enumerate(reference):
        actual = execute(host, lawful, level, True)
        for key in expected:
            check(actual[key] == expected[key], (level, key, "law erasure changed native behavior"))
        print(f"PASS B15 O{level}, both instances, 24 laws and 34 matching native traces", flush=True)
    rollback(host, lawful)
    print("PASS B15 missing checker and invalid Result law preserved the native batch")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-law-native-") as directory:
        main(Path(directory), sys.argv[1:])
