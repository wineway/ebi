"""Check permission-specialized payloads against direct calls and failed transfers."""

from itertools import product
import json
from pathlib import Path
import sys
from types import SimpleNamespace

from llvm_host import Host, check
from monad_fixtures import MONAD
from monad_costs import compare

TESTS = Path(__file__).parent
CASES = TESTS / "permissions"
RESULT = (TESTS / "variants/bind_result.ebi").read_text()
DIRECT = {"mapped": "direct", "applied": "direct", "anonymous": "raw"}


def publish(host, work):
    (work / "monad.ebi").write_text(MONAD)
    package = work / "lib"
    error = RESULT.replace("bind_result", "error_result").replace("atom()", "ebi_heap:cell(u32())")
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
    forward = work / "turns.ebi"
    forward.write_bytes((CASES / forward.name).read_bytes())
    host.run(host.ebi, "check", forward, "--emit-interface", "-o", package)
    forward.unlink()
    return package


def run():
    root = Path(sys.argv[1]).resolve().parent / "payload-evidence"
    host = Host(sys.argv[1:5] + [root] + sys.argv[6:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "test.o")
    package = publish(host, root)
    inputs = []
    for name in ("higher", "errors", "permissions", "pats", "passing"):
        path = root / f"{name}.ebi"
        path.write_bytes((CASES / path.name).read_bytes())
        inputs.append(path)
    # The same mismatch now raises inside the imported fail/1. The
    # borrowed case cannot reach the caller's subsequent explicit take.
    panic = root / "panic.ebi"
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
        host.run(root / "run", str(abi["status"]["resource_trap"]),
                 str(pats["atoms"]["pattern_mismatch"]), str(abi["status"]["badarith"]),
                 str(abi["status"]["function_clause"]))
        compare(SimpleNamespace(objdump=sys.argv[5]), out, "higher", DIRECT, arity=1)

    # An actual expansion cycle still needs a callable ABI.
    cycle = root / "turns.ebi"
    cycle.write_text((CASES / cycle.name).read_text().replace(
        "swap(Y, X, F, false)", "swap(Y, X, F, true)"))
    host.run(host.ebi, "build", root / "passing.ebi", cycle, "-o", root / "cycle",
             error="recursive callback specialization requires a callable ABI")
    cycle.unlink()


if __name__ == "__main__":
    run()
