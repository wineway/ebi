"""PM27. Compare direct retry with static continuations and field versions."""

from itertools import product
import json
from pathlib import Path
import sys
from types import SimpleNamespace

from llvm_host import Host, check
from monad_fixtures import MONAD
from variant_local import excess, ir_cost, machine_code

TESTS = Path(__file__).parent
FORMS = ("direct", "explicit", "statement", "field", "chain")
WRAP = ("cell_load", "cell_store", "cell_take", "drop")


def check_handoffs(abi):
    selected = [h for h in abi["handoffs"] if h["symbol"] == "ebi_11_retry_field_field_2"]
    check(selected and not any(any(h["transfer"].values()) for h in selected), selected)
    args = [(h["target"], h["path"]) for h in selected if h["kind"] == "specialized argument"]
    check(("lambda", "root") in args, args)
    check([p for call, p in args if call == "retry_field:save/1"] == [".2", ".3"], args)
    check(sum(h["kind"] == "consume" and h["target"] == "ebi_rt_v1_cell_take"
              for h in selected) == 2, selected)


def metrics(out, level):
    opt = json.loads((out / "retry_field.opt.json").read_bytes())
    machine = machine_code(SimpleNamespace(objdump=sys.argv[5]), out / "retry_field.o")
    costs = {}
    for name in FORMS:
        symbol = f"ebi_11_retry_field_{name}_2"
        record = machine[symbol]
        cost = {"machine": record["machine"], "bytes": len(record["code"]) // 2}
        for stage in ("before", "after"):
            row, = (item for item in opt[stage] if item["symbol"] == symbol)
            check(not row["indirect_calls"], row)
            check(all(call.startswith(("ebi_rt_", "llvm.", "ebi_11_retry_field_attempt_"))
                      for call in row["direct_calls"]), row)
            cost[stage] = dict(ir_cost(row), instructions=row["instructions"])
        costs[name] = cost
    (out / "costs.json").write_text(json.dumps(costs, indent=2, sort_keys=True) + "\n")
    check(costs["field"]["before"] == costs["statement"]["before"], costs)
    if level >= 2:
        for name in FORMS[1:]:
            for stage in ("after", "machine"):
                over = excess(costs[name][stage], costs["direct"][stage])
                check(not over, (out, name, stage, over, costs))


def run():
    root = Path(sys.argv[1]).resolve().parent / "retry-field-evidence"
    host = Host(sys.argv[1:5] + [root] + sys.argv[6:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "test.o")
    (root / "monad.ebi").write_text(MONAD)
    (root / "bind_result.ebi").write_bytes((TESTS / "variants/bind_result.ebi").read_bytes())
    source = root / "retry_field.ebi"
    source.write_bytes((TESTS / "permissions" / source.name).read_bytes())
    for level, inline in product(range(4), (False, True)):
        out = root / f"O{level}-inline-{int(inline)}"
        switches = [] if inline else ["--no-inline"]
        dump = host.run(host.ebi, "build", source, f"-O{level}", *switches,
                        "--emit-llvm", "--opt-report", "--allocation-report", "--dump-core",
                        "--dump-runtime", "-o", out)
        (out / "checked.txt").write_text(dump)
        check("instance bind_result:bind/2" in dump, "missing bind specialisation")
        abi = json.loads((out / "retry_field.abi.json").read_bytes())
        check_handoffs(abi)
        host.link(root / "run", root / "test.o", *sorted(out.glob("*.o")),
                  flags=[f"-Wl,--wrap=ebi_rt_v1_{name}" for name in WRAP])
        status = [abi["status"][name] for name in ("resource_trap", "badarith", "match")]
        atoms = [abi["atoms"][name] for name in ("exhausted", "save_failed")]
        host.run(root / "run", *map(str, status + atoms))
        metrics(out, level)


if __name__ == "__main__":
    run()
