"""Check permission-specialized payloads against direct calls and failed transfers."""

from itertools import product
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace

from llvm_host import Host, check
from monad_fixtures import MONAD
from monad_costs import compare, measure, check_costs

TESTS = Path(__file__).parent
CASES = TESTS / "permissions"
RESULT = (TESTS / "variants/bind_result.ebi").read_text()
DIRECT = {"mapped": "direct", "applied": "direct", "anonymous": "raw"}


def publish(host, work):
    (work / "monad.ebi").write_text(MONAD)
    package = work / "lib"
    error = RESULT.replace("bind_result", "error_result").replace("atom()", "ebi_heap:cell(u32())")
    # The fixed error field cannot acquire ownership from the generic ok arm.
    invalid = work / "error_result.ebi"
    invalid.write_text(error)
    host.run(host.ebi, "check", invalid, "--emit-interface", "-o", package,
             error="E_PERMISSION: cannot return a borrowed resource as an owner")
    error = error.replace("ebi_heap:cell(u32())", "unique(ebi_heap:cell(u32()))")
    capable = RESULT.replace("bind/2]", "bind/2, fail/1]") + """
-spec fail(atom()) -> result(A).
fail(E) -> {error,E}.
"""
    raising = capable.replace("bind_result", "abort_result").replace(
        "fail(E) ->", "fail(pattern_mismatch) -> erlang:error(badarith);\nfail(E) ->")
    for name, text in (("bind_result", capable), ("error_result", error), ("abort_result", raising)):
        source = work / f"{name}.ebi"
        source.write_text(text)
        host.run(host.ebi, "check", source, "--emit-interface", "-o", package)
        source.unlink()
    (work / "monad.ebi").unlink()
    # A literal state rules out the recursive row only on the inner call.
    # Import the forwarder from its checked interface, including its once bound.
    for module in ("turns", "router"):
        forward = work / f"{module}.ebi"
        forward.write_bytes((CASES / forward.name).read_bytes())
        host.run(host.ebi, "check", forward, "--emit-interface", "-o", package)
        forward.unlink()
    return package


def borrowed_cycles(host, sources, root):
    source = sources / "cycles.ebi"
    header = """-module(cycles).
-export([run/1]).
-type cell() :: ebi_heap:cell(u32()).
-spec run(u32()) -> u32().
"""

    def verify(body, error="recursive tail call retains a borrowed native owner"):
        source.write_text(header + body + "\n")
        host.run(host.ebi, "check", source)
        for flags in (("-O0", "--no-inline"), ("-O3",)):
            host.run(host.ebi, "build", source, *flags, "-o", root / "cycles", error=error)

    cell = """run(N) -> {ok,C} = heap:new(N), read(C).
-spec read(cell()) -> u32().
read(C) -> M = ebi_heap:load(C), """
    verify(cell + "{ok,D} = heap:new(M), read(D).", "tail call retains a borrowed native owner")
    verify(cell + "erlang:yield(), M.", "waiting calls require numeric arguments or booleans")
    for end in ("run(M).", "V = run(M), V.", "F = fun run/1, V = F(M), V."):
        verify(cell + end)

    # Expansion can prevent a jump, but the final loan is still on the
    # recursive path. An explicit use of the result breaks that path.
    via = "-spec via(A, fun((A) -> u32())) -> u32().\nvia(C,F) -> F(C)."
    for call, wrapper in (
        ("F = fun() -> read(C) end, F()", ""),
        ("via(C, fun read/1)", via),
        ("via(C, fun(X) -> read(X) end)", via),
        ("via({a,C})", "-spec via({a,cell()}) -> u32().\nvia({a,X}) -> read(X)."),
    ):
        example = cell + "V = run(M), V.\n" + wrapper
        verify(example.replace("read(C).", call + "."))
        verify(example.replace("read(C).", "R = begin " + call + " end, R."), error=None)

    # A mutable buffer must not mask either its own loan or a second one.
    verify("""run(N) -> {ok,B} = heap:zalloc(N), read(B).
-spec read(borrow_mut(buffer())) -> u32().
read(B) -> {ok,_} = ebi_mem:read(B,0,1), V = run(3), V.
""")
    verify("""run(N) -> {ok,B} = heap:zalloc(N), {ok,C} = heap:new(N), read(B,C).
-spec read(borrow_mut(buffer()),cell()) -> u32().
read(B,C) -> {ok,_} = ebi_mem:read(B,0,1), V = run(ebi_heap:load(C)), V.
""")


def run(sources):
    root = Path(sys.argv[1]).resolve().parent / "payload-evidence"
    host = Host(sys.argv[1:5] + [root] + sys.argv[6:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "test.o")
    # Publishing one module at a time rechecks the other packages in the
    # directory. Rebuild the whole batch on each run, including upgrades
    # of the checked interface format. Keep the native cost reports.
    package = publish(host, sources)
    inputs = []
    for name in ("higher", "errors", "permissions", "pats", "passing", "routes", "exits"):
        path = sources / f"{name}.ebi"
        path.write_bytes((CASES / path.name).read_bytes())
        inputs.append(path)
    # The same mismatch now raises inside the imported fail/1. The
    # borrowed case cannot reach the caller's subsequent explicit take.
    panic = sources / "panic.ebi"
    panic.write_text((CASES / "pats.ebi").read_text().replace("-module(pats)", "-module(panic)")
                     .replace("bind_result", "abort_result"))
    inputs.append(panic)
    for level, inline in product(range(4), (False, True)):
        out = root / f"O{level}-inline-{int(inline)}"
        switches = [] if inline else ["--no-inline"]
        dump = host.run(host.ebi, "build", *inputs, "-I", package, f"-O{level}", *switches,
                        "--emit-llvm", "--opt-report", "--allocation-report", "--dump-core",
                        "--dump-runtime", "-o", out)
        (out / "checked.txt").write_text(dump)
        for op in ("map", "ap", "bind", "pure"):
            check(f"instance bind_result:{op}/" in dump, op)
        check("instance error_result:bind/2" in dump, "error payload")
        abi = json.loads((out / "higher.abi.json").read_bytes())
        check(abi["handoffs"] and all(not any(h["transfer"].values()) for h in abi["handoffs"]),
              abi["handoffs"][:2])
        host.link(root / "run", root / "test.o", *sorted(out.glob("*.o")),
                  flags=["-Wl,--wrap=ebi_rt_v1_drop"])
        pats = json.loads((out / "pats.abi.json").read_bytes())
        exits = json.loads((out / "exits.abi.json").read_bytes())
        host.run(root / "run", str(abi["status"]["resource_trap"]),
                 str(pats["atoms"]["pattern_mismatch"]), str(abi["status"]["badarith"]),
                 str(abi["status"]["function_clause"]), str(exits["atoms"]["missing"]))
        tools = SimpleNamespace(objdump=sys.argv[5])
        compare(tools, out, "higher", DIRECT, arity=1)
        # The two selectors are independent. Repeated forwarding of the same
        # conditional owner must not multiply cleanup edges or tag tests.
        routes = measure(tools, out, "routes", ("forwarded", "plain"))
        check_costs(routes["forwarded"], routes["plain"], (out, "forwarded"))
        check(routes["forwarded"]["bytes"] <= routes["plain"]["bytes"], (out, routes))
        # A final loan requires exactly the same return and cleanup as an
        # explicit binding. Compare the IR before relying on LLVM passes.
        costs = measure(tools, out, "exits", ("last", "bound", "reference"), arity=1)
        for name in ("last", "reference"):
            check_costs(costs[name], costs["bound"], (out, name))
            check(costs[name]["bytes"] <= costs["bound"]["bytes"], (out, costs))
            operation, = (op for op in exits["operations"]
                          if op["function"] == f"ebi_5_exits_{name}_1"
                          and op["operation"] in ("read", "exits:read"))
            check(not operation["tail"], operation)

    borrowed_cycles(host, sources, root)

    # An actual expansion cycle still needs a callable ABI.
    cycle = sources / "turns.ebi"
    cycle.write_text((CASES / cycle.name).read_text().replace(
        "swap(Y, X, F, false)", "swap(Y, X, F, true)"))
    host.run(host.ebi, "build", sources / "passing.ebi", cycle, "-o", root / "cycle",
             error="recursive callback specialization requires a callable ABI")
    cycle.unlink()


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-payload-") as folder:
        run(Path(folder))
