"""Check permission-specialized payloads against direct calls and failed transfers."""

from itertools import product
import json
from pathlib import Path
import sys
from types import SimpleNamespace

from llvm_host import Host, check
from monad_fixtures import MONAD
from variant_local import excess, ir_cost, machine_code

TESTS = Path(__file__).parent
CASES = TESTS / "permissions"
RESULT = (TESTS / "variants/bind_result.ebi").read_text()
DIRECT = {"mapped": "direct", "applied": "direct", "anonymous": "raw"}


def publish(host, work):
    (work / "monad.ebi").write_text(MONAD)
    package = work / "lib"
    error = RESULT.replace("bind_result", "error_result").replace("atom()", "ebi_heap:cell(u32())")
    for name, text in (("bind_result", RESULT), ("error_result", error)):
        source = work / f"{name}.ebi"
        source.write_text(text)
        host.run(host.ebi, "check", source, "--emit-interface", "-o", package)
        source.unlink()
    (work / "monad.ebi").unlink()
    return package


def metrics(root, level):
    opt = json.loads((root / "higher.opt.json").read_bytes())
    machine = machine_code(SimpleNamespace(objdump=sys.argv[5]), root / "higher.o")
    costs = {}
    for name in set(DIRECT) | set(DIRECT.values()):
        symbol = f"ebi_6_higher_{name}_1"
        record = machine[symbol]
        cost = {"machine": record["machine"], "bytes": len(record["code"]) // 2}
        for stage in ("before", "after"):
            row, = (item for item in opt[stage] if item["symbol"] == symbol)
            check(not row["indirect_calls"], row)
            check(not any("ebi.private" in call for call in row["direct_calls"]), row)
            cost[stage] = ir_cost(row)
        costs[name] = cost
    (root / "costs.json").write_text(json.dumps(costs, indent=2, sort_keys=True) + "\n")
    if level >= 2:
        for name, direct in DIRECT.items():
            for stage in ("after", "machine"):
                over = excess(costs[name][stage], costs[direct][stage])
                check(not over, (root, name, direct, stage, over, costs))


def run():
    root = Path(sys.argv[1]).resolve().parent / "payload-evidence"
    host = Host(sys.argv[1:5] + [root] + sys.argv[6:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "test.o")
    package = publish(host, root)
    inputs = []
    for name in ("higher", "errors", "permissions"):
        path = root / f"{name}.ebi"
        path.write_bytes((CASES / path.name).read_bytes())
        inputs.append(path)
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
        host.run(root / "run", str(abi["status"]["resource_trap"]))
        metrics(out, level)


if __name__ == "__main__":
    run()
