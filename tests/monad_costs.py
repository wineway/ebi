"""Compare a concrete Monad implementation with its direct native controls."""

from collections import Counter
import json

from llvm_host import check
from variant_local import excess, ir_cost, machine_code


def measure(tools, out, module, names, *, arity=2):
    opt = json.loads((out / f"{module}.opt.json").read_bytes())
    machine = machine_code(tools, out / f"{module}.o")
    costs = {}
    for name in names:
        symbol = f"ebi_{len(module)}_{module}_{name}_{arity}"
        record = machine[symbol]
        cost = {"machine": record["machine"], "bytes": len(record["code"]) // 2}
        for stage in ("before", "after"):
            row, = (item for item in opt[stage] if item["symbol"] == symbol)
            check(not row["indirect_calls"], row)
            check(not any("ebi.private" in call for call in row["direct_calls"]), row)
            cost[stage] = dict(ir_cost(row), instructions=row["instructions"])
            cost[f"{stage}_targets"] = Counter(row["direct_calls"])
        costs[name] = cost
    return costs


def check_costs(test, control, site):
    for stage in ("before_targets", "after_targets"):
        extra = test[stage] - control[stage]
        check(not extra, (site, stage, extra, test, control))
    # Require the lowering itself to meet its direct control, even for
    # custom callbacks with intervening effects and at O0.
    for stage in ("before", "after", "machine"):
        over = excess(test[stage], control[stage])
        check(not over, (site, stage, over, test, control))


def compare(tools, out, module, pairs, *, arity=2):
    costs = measure(tools, out, module, set(pairs) | set(pairs.values()), arity=arity)
    (out / "costs.json").write_text(json.dumps(costs, indent=2, sort_keys=True) + "\n")
    for name, direct in pairs.items():
        check_costs(costs[name], costs[direct], (out, name, direct))
    return costs
