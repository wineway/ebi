"""Compare a concrete Monad implementation with its direct native controls."""

import json

from llvm_host import check
from variant_local import excess, ir_cost, machine_code


def compare(tools, out, module, pairs, level, *, arity=2, check_lowering=False):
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
            cost[f"{stage}_targets"] = sorted(set(row["direct_calls"]))
        costs[name] = cost
    (out / "costs.json").write_text(json.dumps(costs, indent=2, sort_keys=True) + "\n")
    for name, direct in pairs.items():
        test, control = costs[name], costs[direct]
        for stage in ("before_targets", "after_targets"):
            extra = set(test[stage]) - set(control[stage])
            check(not extra, (out, name, direct, stage, extra, test, control))
        # Single constructors, owned payloads and retry already match
        # their controls in the emitted IR. No optimizer is required.
        stages = ["before"] if check_lowering else []
        if check_lowering or level >= 1:
            stages += ["after", "machine"]
        for stage in stages:
            over = excess(test[stage], control[stage])
            check(not over, (out, name, direct, stage, over, test, control))
    return costs
