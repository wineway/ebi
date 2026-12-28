"""Compare a concrete Monad implementation with its direct native controls."""

from collections import Counter
import json

from llvm_host import check
from variant_local import excess, ir_cost, machine_code


def compare(tools, out, module, pairs, *, arity=2):
    opt = json.loads((out / f"{module}.opt.json").read_bytes())
    machine = machine_code(tools, out / f"{module}.o")
    costs = {}
    for name in set(pairs) | set(pairs.values()):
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
    (out / "costs.json").write_text(json.dumps(costs, indent=2, sort_keys=True) + "\n")
    for name, direct in pairs.items():
        test, control = costs[name], costs[direct]
        for stage in ("before_targets", "after_targets"):
            extra = test[stage] - control[stage]
            check(not extra, (out, name, direct, stage, extra, test, control))
        # Require the lowering itself to meet its direct control, even
        # for custom callbacks with intervening effects and at O0.
        for stage in ("before", "after", "machine"):
            over = excess(test[stage], control[stage])
            check(not over, (out, name, direct, stage, over, test, control))
    return costs
