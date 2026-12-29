"""PM26, PM29. Check immediate, relayed and delayed continuation execution."""

from itertools import product
import json
from pathlib import Path
import re
import sys
from types import SimpleNamespace

from llvm_host import Host, check
from llvm_monad_maybe import MARKS
from monad_costs import compare
from monad_fixtures import MONAD

TASK = """-module(task).
-behaviour(monad, [job/1]).
-export_type([job/1]).
-export_ebi([pure/1,bind/2,fail/1]).
-type job(A) :: fun(() -> {ok,A} | {error,atom()}).
-spec pure(A) -> job(A).
pure(X) -> fun() -> {ok,X} end.
-spec fail(atom()) -> job(A).
fail(Reason) -> marks:event(6), fun() -> marks:event(5), {error,Reason} end.
-spec bind(job(A),fun((A) -> job(B))) -> job(B).
bind(Task,K) -> BODY.
"""
BIND = {
    "immediate": "{ok,X} = Task(), K(X)",
    "local": "G = fun() -> {ok,X} = Task(), K(X) end, G()",
    "delayed": "fun() -> {ok,X} = Task(), Next = K(X), Next() end",
}
IMMEDIATE = """marks:event(3),
    Failed = case N of
        7 -> marks:event(6), true;
        _ -> false
    end,
    marks:event(4),
    case Failed of
        true -> marks:event(5), 11;
        false -> N
    end"""
DELAYED = """marks:event(4),
    marks:event(3),
    case N of
        7 -> marks:event(6), marks:event(5), 11;
        _ -> N
    end"""


def check_dispatch(out, pairs, costs, kind):
    # A two-way callback choice and its direct boolean control can
    # use different instruction forms. Audit both dispatch counts against
    # the serialized functions independently of the compiler's counters.
    for stage, file in (("before", "late.before.ll"), ("after", "late.ll")):
        ir = (out / file).read_text()
        for name in set(pairs) | set(pairs.values()):
            symbol = f"ebi_4_late_{name}_1"
            body, = re.findall(rf"^define [^\n]+@{symbol}\(.*?^}}", ir, re.M | re.S)
            branches = len(re.findall(r"^\s+(?:br|switch)\s", body, re.M))
            check(branches == costs[name][stage]["branches"], (file, name, body))
            if kind == "delayed":
                check("closure.target" not in body, (file, name, body))


def delayed_owners(host, root):
    tests = Path(__file__).parent
    host.compile(tests / "llvm_delayed.cpp", root / "delayed.o")
    client = root / "delayed.ebi"
    source = (tests / "permissions" / client.name).read_text()
    task = root / "task.ebi"
    task.write_text(TASK.replace("BODY", BIND["delayed"]))
    package = root / "lib"
    host.run(host.ebi, "check", task, "--emit-interface", "-o", package)
    for name in ("task", "monad", "marks"):
        (root / f"{name}.ebi").unlink()
    for old, new, error in (
            ("{ok,X} = Job(), X.", "{ok,X} = Job(), Job(), X.", "E_USE_AFTER_MOVE"),
            ("reader(unique(cell()))", "reader(cell())", "E_RESOURCE_CAPTURE"),
            ("Job = build(C),", "Job = build(C), ebi_heap:load(C),", "E_USE_AFTER_MOVE"),
            ("{ok,X} = Job(), {ok,X}", "ebi_heap:take(C), {ok,X}", "E_USE_AFTER_MOVE"),
    ):
        check(old in source, old)
        client.write_text(source.replace(old, new, 1))
        host.run(host.ebi, "check", client, "-I", package, error=error)
    client.write_text(source)
    for level, inline in product(range(4), (False, True)):
        out = root / "owned" / f"O{level}-inline-{int(inline)}"
        switches = [] if inline else ["--no-inline"]
        dump = host.run(host.ebi, "build", client, "-I", package, f"-O{level}", *switches,
                        "--dump-core", "--dump-runtime", "--emit-llvm", "--opt-report",
                        "--allocation-report", "-o", out)
        (out / "checked.txt").write_text(dump)
        abi = json.loads((out / "delayed.abi.json").read_bytes())
        check(abi["handoffs"] and all(not any(h["transfer"].values()) for h in abi["handoffs"]),
              abi["handoffs"][:2])
        host.link(root / "run", root / "delayed.o", *sorted(out.glob("*.o")),
                  flags=["-Wl,--wrap=ebi_rt_v1_drop"])
        host.run(root / "run", str(abi["status"]["resource_trap"]), str(abi["status"]["badarith"]))


def run():
    root = Path(sys.argv[1]).resolve().parent / "timing-evidence"
    host = Host(sys.argv[1:5] + [root] + sys.argv[6:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "host.o")
    tools = SimpleNamespace(objdump=sys.argv[5])
    (root / "monad.ebi").write_text(MONAD)
    (root / "marks.ebi").write_text(MARKS)
    source = (Path(__file__).parent / "variants/late.ebi").read_text()
    pairs = dict.fromkeys(("run", "explicit", "field"), "direct")
    for kind, level, inline in product(BIND, range(4), (False, True)):
        (root / "task.ebi").write_text(TASK.replace("BODY", BIND[kind]))
        control = DELAYED if kind == "delayed" else IMMEDIATE
        (root / "late.ebi").write_text(source + f"""
-spec direct(u32()) -> u32().
direct(N) ->
    {control}.
""")
        out = root / kind / f"O{level}-inline-{int(inline)}"
        switches = [] if inline else ["--no-inline"]
        dump = host.run(host.ebi, "build", root / "late.ebi", f"-O{level}", *switches,
                        "--dump-core", "--dump-runtime", "--emit-llvm", "--opt-report",
                        "--allocation-report", "-o", out)
        (out / "checked.txt").write_text(dump)
        paths = dump.split("runtime task:bind/2 ", 1)[1].split("\nruntime ", 1)[0]
        scope, count = ("result.call", 0) if kind == "delayed" else ("now", 1)
        check(f"effect source {scope} arg2.call ->" in paths, paths)
        check(f"callback parameter 2 maximum calls {count}" in paths, paths)
        host.link(root / "run", root / "host.o", *sorted(out.glob("*.o")),
                  flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
        host.run(root / "run", kind)
        costs = compare(tools, out, "late", pairs, arity=1)
        check_dispatch(out, pairs, costs, kind)
    delayed_owners(host, root)


if __name__ == "__main__":
    run()
