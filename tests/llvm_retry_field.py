"""PM27. Compare direct retry with static continuations and field versions."""

from itertools import product
import json
from pathlib import Path
import sys
from types import SimpleNamespace

from llvm_host import Host, check
from monad_fixtures import MONAD
from monad_costs import compare

TESTS = Path(__file__).parent
PAIRS = dict.fromkeys(("explicit", "statement", "field", "chain"), "direct")
PLAIN = {"early": "early_direct", "late": "late_direct"}
WRAP = ("cell_load", "cell_store", "cell_take", "drop")


def check_handoffs(abi):
    selected = [h for h in abi["handoffs"] if h["symbol"] == "ebi_11_retry_field_field_2"]
    check(selected and not any(any(h["transfer"].values()) for h in selected), selected)
    args = [(h["target"], h["path"]) for h in selected if h["kind"] == "specialized argument"]
    check(("lambda", "root") in args, args)
    check([p for call, p in args if call == "retry_field:save/1"] == [".2", ".3"], args)
    check(sum(h["kind"] == "consume" and h["target"] == "ebi_rt_v1_cell_take"
              for h in selected) == 2, selected)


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
        tools = SimpleNamespace(objdump=sys.argv[5])
        costs = compare(tools, out, "retry_field", PAIRS | PLAIN, level, check_lowering=True)
        check(costs["field"]["before"] == costs["statement"]["before"], costs)
        # A plain handback before or after a true field bind adds no
        # continuation, even before optimization or with inlining disabled.
        for name, direct in PLAIN.items():
            body = dump.rsplit(f"  function retry_field:{name}/2 ", 1)[1].split("\n  function ", 1)[0]
            check(body.count(" lambda ") == body.count("call handback ") == 1, body)
            check("call pure " not in body, body)
            for metric in ("allocations", "calls", "loads", "stores"):
                check(costs[name]["before"][metric] == costs[direct]["before"][metric], costs)


if __name__ == "__main__":
    run()
