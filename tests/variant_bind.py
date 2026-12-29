"""VM03, VM04, VM09, VM13–VM15. Compare real Monad instances with case and maybe.

Use --baseline with the frozen compiler to run the same host against first-order
controls and record diagnostic-only results separately.
"""

import ctypes as c
import hashlib
from itertools import chain, product
import json
from pathlib import Path
import re
import sys
from types import SimpleNamespace

from llvm_host import Host, check
from monad_costs import check_costs, measure
from monad_fixtures import MONAD
from variant_local import cases, excess, ir_cost, machine_code


SOURCE = Path(__file__).resolve().parent / "variants"
VALUES, EVENTS = "bind_values", "bind_events"
FORMS = ("case", "maybe", "hkt")
FLAGS = ("--backend", "llvm", "--llvm-target", "linux-x86_64", "--dump-core", "--dump-runtime",
         "--emit-llvm", "--emit-asm", "--opt-report", "--allocation-report", "--layout-report")
STEPS = ("first", "second", "third")
CONTROLS = {
    VALUES: {**{f"via_{form}": "plain" for form in (*FORMS, "pure")}, "chain": "plain_chain"},
    EVENTS: {"via_maybe": "via_case", "via_hkt": "via_case"},
}


def prepare(host, frozen):
    src = host.out / "sources"
    src.mkdir(exist_ok=True)
    (src / "monad.ebi").write_text(MONAD)
    for file in SOURCE.glob("bind_*.ebi"):
        (src / file.name).write_bytes(file.read_bytes())
    # All three Result constructors have the same structure. Dispatch must still
    # select the actual implementation, including its nonstandard behavior.
    for module, implementations in ((VALUES, ("bind_option:option",)),
                                    (EVENTS, ("bind_result:result", "bind_custom:result",
                                              "bind_redirect:result"))):
        dump = host.run(host.ebi, "check", src / f"{module}.ebi", "--dump-core", "--dump-runtime")
        (src / f"{module}.dump").write_text(dump)
        for impl in implementations:
            label = f"instance {module}:bind/2 M={impl}/1"
            instance = dump.partition(label)[2].split("\nruntime ", 1)[0]
            maximum = "many" if impl == "bind_custom:result" else "1"
            check(f"callback parameter 2 maximum calls {maximum}\n" in instance, label)
            for derived in ("map", "ap"):
                check(f"runtime {impl.split(':')[0]}:{derived}/2" in dump, (module, derived))
    # Unreachable definitions must still pass source checking. An unsupported
    # exported ABI must never disappear in the same pruning pass.
    invalid = src / "bind_unchecked.ebi"
    invalid.write_text("""-module(bind_unchecked).
-export([run/1]).
-spec run(i32()) -> i32().
run(I) -> I.
-spec unused(fun((A) -> B), A) -> B.
unused(F, X) -> missing(F, X).
""")
    host.run(host.ebi, "build", invalid, "-o", host.out / "unchecked", error="unknown function missing/2")
    public = src / "bind_public.ebi"
    public.write_text("""-module(bind_public).
-export([unsupported/2]).
-spec unsupported(fun((i32()) -> i32()), i32()) -> i32().
unsupported(F, I) -> F(I).
""")
    host.run(host.ebi, "check", public)
    error = host.run(host.ebi, "build", public, "-o", host.out / "public", error="E_LLVM_UNSUPPORTED")
    check("bind_public.ebi:4:" in error and "fun(" in error, error)
    dynamic = src / "bind_dynamic.ebi"
    host.run(host.ebi, "check", dynamic)
    if frozen:
        error = host.run(host.ebi, "build", dynamic, "-o", host.out / "dynamic",
                         error="E_LLVM_UNSUPPORTED")
        (host.out / "dynamic.err").write_text(error)
    else:
        # The flag is dynamic, but both callback identities are checked.
        # No public callback ABI or indirect call is needed.
        for level in (0, 3):
            out = host.out / "dynamic" / f"O{level}"
            host.run(host.ebi, "build", dynamic, "--emit-llvm", f"-O{level}", "--no-inline",
                     "-o", out)
            for suffix in ("before.ll", "ll"):
                ir = (out / f"bind_dynamic.{suffix}").read_text()
                check(not re.search(r"\b(?:call|invoke)\b[^@\n]*%\S+\(", ir), suffix)
            choose = scalar_library(host, out).ebi_12_bind_dynamic_choose_2
            choose.argtypes = [c.POINTER(c.c_uint8), c.c_int32, c.c_int32]
            choose.restype = c.c_int32
            for flag, value in product((0, 1, -1), (-2**31, -1, 0, 1, 2**31 - 1)):
                slot = c.c_uint8(42)
                status = choose(c.byref(slot), flag, value)
                expected = value < 0 if flag else value > 0
                check(not status and slot.value == expected, (level, flag, value, status, slot.value))
    return src


def frozen_controls(host, src):
    """Isolate each old rejection so a bad generic symbol cannot hide an ABI failure."""
    controls = host.out / "controls"
    controls.mkdir(exist_ok=True)
    (controls / f"{EVENTS}.ebi").write_bytes((SOURCE / "bind_reference" / f"{EVENTS}.ebi").read_bytes())
    text = (src / f"{VALUES}.ebi").read_text()

    def function(name):
        return re.search(rf"^-spec {name}\(.*?\n\n", text, re.M | re.S)[0]

    plain = "-module(bind_values).\n-export([plain/2, plain_chain/2]).\n\n"
    (controls / f"{VALUES}.ebi").write_text(plain + function("plain") + function("plain_chain"))
    reasons = {VALUES: "requires identifier names", EVENTS: "requires identifier names",
               "bind_result": "has no controlled ABI for {error, atom()} | {ok, fun((A) -> B)}"}
    for form in ("case", "maybe"):
        module = f"option_{form}"
        body = function(f"via_{form}").replace("bind_option:pure(I)", "{ok, I}")
        body = body.replace("nonzero(X)", "{ok, X =/= 0}")
        (src / f"{module}.ebi").write_text(f"-module({module}).\n-export([via_{form}/2]).\n\n{body}")
        reasons[module] = "incompatible scalar selection"
    for level in range(4):
        out = host.out / "baseline" / f"O{level}" / "diagnostic-only"
        out.mkdir(exist_ok=True, parents=True)
        for module, reason in reasons.items():
            err = host.run(host.ebi, "build", src / f"{module}.ebi", *FLAGS, f"-O{level}", "-o", out,
                           error="E_LLVM_UNSUPPORTED")
            check(reason in err, (module, err))
            (out / f"{module}.err").write_text(err)
    return controls


def producer_expansion(host, src):
    # The same producer can select constructors via clauses, guards, or
    # cases. The first failure is observable even when a later call would
    # also fail. Repeated calls count towards the transitive expansion cost.
    path = src / "producers.ebi"
    path.write_text("""-module(producers).
-export([run/2, fanout/2]).
-spec first(i32()) -> ok.
first(D) -> _ = 1 div D, ok.
-spec second(i32()) -> ok.
second(0) -> error(badarg);
second(_) -> ok.
-spec choose(i32(),i32()) -> bind_result:result(i32()).
choose(X,D) when X < 0 -> first(D), {error,negative};
choose(X,D) ->
    first(D),
    second(X),
    case X of
        1 -> {error,one};
        2 -> {error,two};
        3 -> {ok,42};
        4 -> {ok,17};
        _ -> {ok,X}
    end.
-spec run(i32(),i32()) -> i32().
run(X,D) ->
    case choose(X,D) of {ok,V} -> V; {error,_} -> -1 end.
-spec repeat(i32(),i32()) -> bind_result:result(i32()).
repeat(X,D) -> choose(X,D), choose(X,D), choose(X,D), choose(X,D).
-spec fanout(i32(),i32()) -> i32().
fanout(X,D) ->
    case repeat(X,D) of {ok,V} -> V; {error,_} -> -1 end.
""")
    prefix = "ebi_9_producers_"
    for label, flags in (("expand", []), ("ordinary", ["--no-inline"]),
                         ("plain", ["--no-monad-normalization"])):
        out = host.out / "producers" / label
        host.run(host.ebi, "build", path, "-O0", "--emit-llvm", "--opt-report", *flags, "-o", out)
        info = json.loads((out / "producers.opt.json").read_text())
        targets = {row["symbol"]: row["direct_calls"] for row in info["before"]}
        calls = targets[prefix + "run_2"]
        if not flags:
            check(calls.count(prefix + "first_1") == 2 and
                  calls.count(prefix + "second_1") == 1 and prefix + "choose_2" not in calls, calls)
        else:
            check(calls == [prefix + "choose_2"], calls)
        check(targets[prefix + "fanout_2"] == [prefix + "repeat_2"], targets)
        codes = json.loads((out / "producers.abi.json").read_text())["status"]
        lib = scalar_library(host, out)
        for name in ("run", "fanout"):
            fn = getattr(lib, prefix + name + "_2")
            fn.argtypes, fn.restype = [c.c_void_p, c.c_int32, c.c_int32], c.c_int32
            for x, d in product((-17, -1, 0, 1, 2, 3, 4, 9, 2147483647), (-1, 0, 1)):
                answer = c.c_int32(-77)
                status = fn(c.byref(answer), x, d)
                expected = codes["badarith"] if not d else codes["badarg"] if x == 0 else 0
                value = -77 if expected else -1 if x <= 2 else {3: 42, 4: 17}.get(x, x)
                check((status, answer.value) == (expected, value),
                      (label, name, x, d, status, answer.value, expected, value))


def recursive_calls(host, src):
    """Keep ordinary recursion valid. Reject incompatible tail adapters on every cycle."""
    # Identical forwarding of arguments is insufficient for expansion. Two
    # private status producers in a cycle still require their tail edges.
    cycle = src / "adapters.ebi"
    cycle.write_text("""-module(adapters).
-export([run/1]).
-spec run(i32()) -> bind_result:result(i32()).
run(0) -> {ok, 0};
run(I) -> one(I).
-spec one(i32()) -> bind_result:result(i32()).
one(I) -> two(I).
-spec two(i32()) -> bind_result:result(i32()).
two(I) -> one(I).
""")
    out = host.out / "adapters"
    host.run(host.ebi, "build", cycle, "-O0", "--emit-llvm", "-o", out)
    ir = (out / "adapters.before.ll").read_text()
    for name in ("one", "two"):
        check(f"musttail call i32 @ebi_8_adapters_{name}_1" in ir, ir)

    module = "bind_recursive"
    source = src / f"{module}.ebi"
    text = source.read_text()
    direct = text.replace("not invoke", "invoke")
    mutual = text.replace("not invoke(fun run/1", "invoke(fun other/1")
    mixed = mutual.replace("invoke(fun run/1, I - 1)", "run(I - 1)")
    # The I=1 arm crosses to other/1. All larger I use the loop backedge.
    selected = direct.replace("-> invoke(fun run/1, I - 1);",
                              "-> F = case I of 1 -> fun other/1; _ -> fun run/1 end, "
                              "invoke(F, I - 1);", 1)
    local = selected.replace("fun run/1 end", "fun(V) -> run(V) end end")
    for name, body in (("direct", direct), ("mutual", mutual), ("mixed", mixed),
                       ("selected", selected), ("local", local)):
        out = host.out / "cycles" / name
        out.mkdir(exist_ok=True, parents=True)
        probe = out / source.name
        probe.write_text(body)
        host.run(host.ebi, "check", probe)
        # The specialized invoke body no longer needs a returning adapter.
        # Check the actual backedge before a deep run, even without LLVM
        # optimizations or optional inlining.
        host.run(host.ebi, "build", probe, "-O0", "--no-inline", "--emit-llvm", "-o", out)
        ir = (out / f"{module}.before.ll").read_text()
        if name == "direct":
            check(ir.count("br label %loop") >= 2 and "call i32 @ebi_" not in ir, ir)
        else:
            check(ir.count("musttail call i32 @ebi_14_bind_recursive_") == 2, ir)
            if name in ("selected", "local"):
                check(ir.count("br label %loop") >= 3, ir)
        library = out / "tail.so"
        host.run(host.cxx, "-shared", "-Wl,-z,defs", out / f"{module}.o", "-o", library)
        run = c.CDLL(str(library)).ebi_14_bind_recursive_run_1
        run.argtypes, run.restype = [c.POINTER(c.c_uint8), c.c_int32], c.c_int32
        for value in (-1, 0, 1, 1000000, 1000001):
            result = c.c_uint8(42)
            status = run(c.byref(result), value)
            expected = value >= 0 and (name == "direct" or value % 2 == 0)
            if name in ("selected", "local"):
                expected = value == 0
            check(not status and result.value == expected, (name, value, status, result.value))
    # A callback that actually changes arity on the cycle must still fail.
    for name, body in (("both", mutual), ("mixed", mixed)):
        out = host.out / "cycles" / f"incompatible-{name}"
        out.mkdir(exist_ok=True, parents=True)
        probe = out / source.name
        probe.write_text(body.replace("fun other/1", "fun(X) -> other(X, true) end")
                         .replace("other(i32())", "other(i32(), boolean())")
                         .replace("other(0)", "other(0, _)").replace("other(I)", "other(I, _)")
                         .replace("other(_)", "other(_, _)"))
        host.run(host.ebi, "check", probe)
        error = host.run(host.ebi, "build", probe, "-o", out, error="E_LLVM_UNSUPPORTED")
        check("recursive tail transfer requires a compatible ABI" in error, error)
        (out / "diagnostic.txt").write_text(error)
    for level in range(4):
        out = host.out / "cycles" / f"O{level}"
        host.run(host.ebi, "build", source, f"-O{level}", "--emit-llvm", "-o", out)
        library = out / "recursive.so"
        host.run(host.cxx, "-shared", "-Wl,-z,defs", out / f"{module}.o", "-o", library)
        run = c.CDLL(str(library)).ebi_14_bind_recursive_run_1
        run.argtypes, run.restype = [c.POINTER(c.c_uint8), c.c_int32], c.c_int32
        for value in (-2**31, -1, *range(35), 100, 101):
            result = c.c_uint8(42)
            status = run(c.byref(result), value)
            check(not status and result.value == (value >= 0 and value % 2 == 0),
                  (level, value, status, result.value))


def snapshots(abi, module, runtime, enabled):
    binds = abi["binds"]
    if not enabled:
        check(not binds, binds)
        return
    failure = "none" if module == VALUES else "{error, atom()}"
    expected_input = failure + " | {ok, ebi:i32()}"
    expected_output = failure + " | {ok, true | false}"

    def steps(name, form, arity=2):
        symbol = f"ebi_{len(module)}_{module}_{name}_{arity}"
        rows = [row for row in binds if row["function"] == symbol]
        body = runtime.split(f"  function {module}:{name}/{arity} ", 1)[1].split("\n  function ", 1)[0]
        # bind_events uses a registered Result. bind_values joins none
        # with a named branch, so R retains an ordinary structural type.
        maybe = " call " if module == EVENTS else " case maybe :: "
        pattern = {"case": " case :: ", "maybe": maybe, "hkt": " call "}[form]
        for row in rows:
            node = row["normalized"]
            value = f' value={row["value_id"]} '
            check(row["form"] == form and row["source"] and any(
                pattern in line and value in line and row["source"] in line
                for line in body.splitlines()), row)
            check(node["op"] == "BindVariant" and node["failure"] == "forward"
                  and node["success"] == "ok", node)
            check(node["operations"] == [
                {"op": "SwitchVariant", "success": "ok"},
                {"op": "Project", "tag": "ok", "field": 2},
                {"op": "Call", "target": node["next"]},
                {"op": "Forward", "narrow": "failure"},
            ], node)
        return [row["normalized"] for row in rows]

    # These snapshots precede callback inlining. Each caller has one bind
    # changing the payload from i32 to boolean, with the same continuation.
    callback = "nonzero" if module == VALUES else "counted"
    reference = steps("via_case", "case")
    check(len(reference) == 1, (module, reference))
    node, = reference
    check(node["input"] == expected_input and node["output"] == expected_output
          and node["next"] == f"{module}:{callback}/1", node)
    for form in ("maybe", "hkt"):
        other = steps(f"via_{form}", form)
        check(other == reference, (module, form, reference, other))
    sequence = steps("chain", "hkt")
    check([s["next"] for s in sequence] == [f"{module}:{name}/1" for name in STEPS], sequence)
    for step, result in zip(sequence, ("input", "input", "output")):
        check(step["input"] == node["input"] and step["output"] == node[result], step)
    if module == EVENTS:
        check(steps("eager", "hkt", 3) == reference, binds)
        check(steps("owned", "hkt", 3) == reference, binds)
        check(not steps("custom", "hkt", 3), binds)
        check(not steps("redirect", "hkt"), binds)
    check(len(binds) == (8 if module == EVENTS else 6), binds)


def check_fusion(out, module, abi, opt, switch_cases):
    for key in ("variant_costs", "variant_fusion", "binds", "operations"):
        check(abi[key] == opt[key], (out, key))
    rows = abi["variant_fusion"]
    if not abi["optimization"] or switch_cases is None:
        check(not rows, (out, rows))
        return
    if abi["optimization"] < 2:
        return
    symbol = f"ebi_{len(module)}_{module}_chain_2"
    record, = (row for row in rows if row["function"] == symbol)

    def body(suffix):
        ir = (out / f"{module}.{suffix}").read_text()
        return re.search(rf"^define [^\n]*@{symbol}\(.*?^}}", ir, re.M | re.S)[0]

    before, after = body("before.ll"), body("ll")
    check(record["incoming_tags"] == before.count("!ebi.variant") > 0, (out, record))
    check(record["remaining_tags"] == after.count("!ebi.variant") == 0, (out, record))
    check(record["switch_cases"] == switch_cases, (out, record))
    if switch_cases:
        check("switch i32" in after and all(f"i32 {v}, label" in after for v in (11, 22, 33)), after)


def scalar_library(host, out):
    # No runtime or closure library is needed by these scalar entry points.
    library = out / "values.so"
    host.run(host.cxx, "-shared", "-Wl,-z,defs", *sorted(out.glob("*.o")), "-o", library)
    return c.CDLL(str(library))


def scalar_cases(native, symbol, errors, zeros=(0,), probes=(11, 22, 33)):
    fn = getattr(native, symbol)
    fn.argtypes, fn.restype = [c.c_void_p, c.c_int32, c.c_int32], c.c_int32
    check(fn(None, 0, 1) == 2, symbol)
    samples = chain(cases(2), product((0, 1, -1), probes))
    outputs = hashlib.sha256()
    for count, (flag, value) in enumerate(samples, 1):
        expected = -1 if not flag or value in errors else int(value not in zeros)
        slot = (c.c_int32 * 3)(101, 42, 102)
        status = fn(c.byref(slot, 4), flag, value)
        check(not status and slot[:] == [101, expected, 102], (symbol, flag, value, status, slot[:]))
        outputs.update(bytes(slot)[4:8])
    return {"samples": count, "output_sha256": outputs.hexdigest()}


def fusion_guards(host, src):
    # A changed payload breaks the run of identical inputs. A repeated
    # literal cannot be a second arm of the same LLVM switch.
    source = (src / f"{VALUES}.ebi").read_text()
    source = re.sub(r"(?m)^-export\(.*$", "-export([chain/2]).", source)
    for module, original, replacement, errors, zeros in (
        ("bind_changed", "second(I) -> {ok, I}", "second(I) -> {ok, I div 2}",
         (11, 22, 66, 67), (-1, 0, 1)),
        ("bind_repeated", "second(22)", "second(11)", (11, 33), (0,)),
    ):
        check(source.count(original) == 1, original)
        probe = src / f"{module}.ebi"
        probe.write_text(source.replace(VALUES, module).replace(original, replacement))
        for level in range(4):
            out = host.out / "guards" / module / f"O{level}"
            host.run(host.ebi, "build", probe, *FLAGS, f"-O{level}", "-o", out)
            abi = json.loads((out / f"{module}.abi.json").read_text())
            opt = json.loads((out / f"{module}.opt.json").read_text())
            check_fusion(out, module, abi, opt, 0)
            symbol = f"ebi_{len(module)}_{module}_chain_2"
            probes = (11, 22, 33, 65, 66, 67, 68)
            results = scalar_cases(scalar_library(host, out), symbol, errors, zeros, probes)
            (out / "results.json").write_text(json.dumps(results, indent=2) + "\n")


def exercise_values(host, out, abi, baseline):
    native = scalar_library(host, out)
    outcomes = {}
    for entry in abi["entries"]:
        if entry["visibility"] != "external":
            continue
        symbol = entry["symbol"]
        name = entry["function"].split(":")[1].split("/")[0]
        check(not abi["resource_context"] and abi["status"]["badarg"] == 2
              and entry["payload"]["type"] == "ebi:i32()", entry)
        outcomes[name] = scalar_cases(native, symbol, (11, 22, 33) if name.endswith("chain") else ())
    expected = set(CONTROLS[VALUES].values())
    if not baseline:
        expected.update(CONTROLS[VALUES])
        for name, reference in CONTROLS[VALUES].items():
            check(outcomes[name] == outcomes[reference], (name, reference, outcomes))
    check(outcomes.keys() == expected, outcomes)
    return outcomes


def exercise_events(host, out, abi):
    entries = {e["function"]: e for e in abi["entries"] if e["visibility"] == "external"}
    expected = {"via_case/2", "via_maybe/2", "via_hkt/2", "chain/2", "custom/3",
                "redirect/2", "eager/3", "owned/3"}
    check(abi["resource_context"] and entries.keys() == {f"{EVENTS}:{name}" for name in expected}, entries)
    for entry in entries.values():
        check(entry["tagged"] and entry["payload"]["type"] == "true | false"
              and entry["payload"]["bytes"] == 1, entry)
    tags = [abi["atoms"][tag] for tag in ("missing", "denied", "translated", *STEPS)]
    check(len(set(tags)) == len(tags) and min(tags) >= 16, tags)
    check(abi["status"]["badarith"] == 1 and abi["status"]["resource_trap"] == 7, abi["status"])
    runner = out / "events"
    host.link(runner, host.out / "driver.o", *sorted(out.glob("*.o")),
              flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
    trace = host.run(runner, *map(str, tags))
    (out / "events.txt").write_text(trace)
    check(len(trace.splitlines()) == 47, trace)
    return {"traces": len(trace.splitlines()), "atoms": abi["atoms"]}


def redirect_control(host, tools, out, level):
    # The alternative instance changes the error, even though the wrappers
    # above and below bind both forward their values unchanged.
    ref = out / "first-order"
    host.run(host.ebi, "build", SOURCE / "bind_reference" / "bind_events.ebi",
             *FLAGS, f"-O{level}", "-o", ref)
    abi = json.loads((ref / "bind_events.abi.json").read_text())
    exercise_events(host, ref, abi)
    pair = {key: measure(tools, folder, EVENTS, ("redirect",))["redirect"]
            for key, folder in (("specialized", out), ("direct", ref))}
    (out / "redirect-costs.json").write_text(json.dumps(pair, indent=2, sort_keys=True) + "\n")
    check_costs(pair["specialized"], pair["direct"], out)


def direct_calls(out, module, abi, symbols, opt):
    """Confirm the targets in optimized IR and in the ELF under --no-inline."""
    rows = {row["symbol"]: row for row in opt["after"]}
    assembly = (out / f"{module}.disasm").read_text()
    prefix = f"ebi_{len(module)}_{module}_"

    def verify(entry, callee, count=1):
        caller = prefix + entry
        check(callee in symbols and caller in symbols, (caller, callee, symbols.keys()))
        row = rows[caller]
        check(row["direct_calls"].count(callee) == count and not row["indirect_calls"], row)
        body = assembly.split(f"<{caller}>:\n", 1)[1].split("\n\n", 1)[0]
        calls = re.findall(rf"\b(?:call|jmp)\b.*<{re.escape(callee)}>", body)
        check(len(calls) == count, (callee, count, body))

    for form in FORMS:
        verify(f"via_{form}_2", prefix + ("nonzero_1" if module == VALUES else "counted_1"))
    for step in STEPS:
        verify("chain_2", prefix + step + "_1")
    if module == EVENTS:
        verify("custom_3", prefix + "custom_counted_1", 2)
        verify("redirect_2", prefix + "redirect_input_2")
        verify("redirect_2", prefix + "redirect_counted_1")
        return
    private = [e for e in abi["entries"] if e["function"].startswith("bind_option:")]
    if abi["variant_options"]["normalize"]:
        check(not private, private)
        check(not rows[prefix + "via_pure_2"]["direct_calls"], rows[prefix + "via_pure_2"])
        return
    check(len({e["symbol"] for e in private}) == len(private) == 2, private)
    check({e["parameters"][0]["type"] for e in private} == {"ebi:i32()", "true | false"}, private)
    for entry in private:
        check(entry["visibility"] == "internal" and "$" not in entry["symbol"], entry)
        verify("via_pure_2", entry["symbol"])


def costs(abi, symbols, opt):
    metrics = {}
    for entry in abi["entries"]:
        if entry["visibility"] != "external":
            continue
        symbol = entry["symbol"]
        name = entry["function"].split(":")[1].split("/")[0]
        code = bytes.fromhex(symbols[symbol]["code"])
        metrics[name] = {"machine": symbols[symbol]["machine"], "code_sha256": hashlib.sha256(code).hexdigest()}
        for stage in ("before", "after"):
            row, = (r for r in opt[stage] if r["symbol"] == symbol)
            metrics[name][stage] = ir_cost(row)
    return metrics


def audit(summary):
    # Save all observations before checking the cost limits. A regression at
    # one optimization level must not hide its counterpart at the other.
    failures = []
    for level in ("O2", "O3"):
        for module, pairs in CONTROLS.items():
            metrics = summary["native"][level][module]["costs"]
            for name, reference in pairs.items():
                for stage in ("after", "machine"):
                    cost, control = metrics[name][stage], metrics[reference][stage]
                    extra = excess(cost, control)
                    if extra:
                        failures.append((level, module, name, reference, stage, extra, cost, control))
    check(not failures, failures)


def execute(host, tools, src, name, level, *options):
    baseline = name == "baseline"
    report = {"flags": (*FLAGS, f"-O{level}", *options)}
    if baseline:
        rejected = host.out / name / f"O{level}" / "diagnostic-only"
        report["diagnostic_only"] = {p.stem: p.read_text().strip() for p in sorted(rejected.glob("*.err"))}
    modes = {"layout": "--no-variant-layout" not in options,
             "normalize": "--no-monad-normalization" not in options,
             "inline": "--no-inline" not in options}
    for module in (VALUES, EVENTS):
        out = host.out / name / f"O{level}" / module
        out.mkdir(parents=True, exist_ok=True)
        args = [host.ebi, "build", src / f"{module}.ebi", *FLAGS, f"-O{level}", *options, "-o", out]
        if module == VALUES and not modes["layout"]:
            error = host.run(*args, error="E_LLVM_UNSUPPORTED")
            check("bind_option.ebi:" in error and "private tagged layout disabled for none | {ok, ebi:i32()}" in error,
                  error)
            (out / "legacy.txt").write_text(error)
            report[module] = {"diagnostic_only": error.strip()}
            continue
        core, marker, runtime = host.run(*args).partition("runtime-core entry=")
        check(core and marker and runtime.startswith(module), (out, "missing Core dump"))
        (out / "typed.core").write_text(core)
        (out / "runtime.core").write_text(marker + runtime)
        abi = json.loads((out / f"{module}.abi.json").read_text())
        check(abi["target"] == "x86_64-unknown-linux-gnu" and abi["optimization"] == level
              and abi["compiler"].startswith("LLVM 21.1."), out)
        if not baseline:
            for key, enabled in modes.items():
                check(abi["variant_options"][key] is enabled, (out, modes, abi["variant_options"]))
            snapshots(abi, module, runtime, modes["normalize"])
            stats = abi["variant_costs"]
            check(stats["reachable_instances"] > 0 and stats["specialized_calls"] > 0, stats)
            if name == "native":
                check(not stats["packs"] and not stats["unpacks"], stats)
            if module == VALUES and not modes["inline"] and not modes["normalize"]:
                check(stats["packs"] and stats["unpacks"], stats)
        for path in out.glob("*.abi.json"):
            for row in json.loads(path.read_text())["entries"]:
                check(not re.search(r":(?:map|ap|unused)/2$", row["function"]), row)
        symbols = machine_code(tools, out / f"{module}.o")
        opt = json.loads((out / f"{module}.opt.json").read_text())
        if not baseline:
            check_fusion(out, module, abi, opt, 3 if name == "native" and module == VALUES else None)
        if not modes["inline"]:
            direct_calls(out, module, abi, symbols, opt)
        if name == "native" and module == EVENTS:
            redirect_control(host, tools, out, level)
        results = (exercise_values(host, out, abi, baseline) if module == VALUES
                   else exercise_events(host, out, abi))
        metrics = costs(abi, symbols, opt)
        (out / "costs.json").write_text(json.dumps(metrics, indent=2) + "\n")
        report[module] = {"compiler": abi["compiler"], "target": abi["target"], "results": results,
                          "costs": metrics, "variant_costs": abi.get("variant_costs"),
                          "variant_fusion": abi.get("variant_fusion")}
    print(f"{name} O{level} executed", flush=True)
    return report


if __name__ == "__main__":
    args = sys.argv[1:]
    frozen = "--baseline" in args
    if frozen:
        args.remove("--baseline")
    ebi, cxx, objdump, runtime, sanitize, directory, *link = args
    host = Host([ebi, cxx, runtime, sanitize, directory, *link], strict=True)
    tools = SimpleNamespace(objdump=objdump)
    source = prepare(host, frozen)
    host.compile(SOURCE / "bind_host.cpp", host.out / "driver.o", "-UNDEBUG")
    modes = {"native": (), "ordinary": ("--no-monad-normalization",),
             "legacy": ("--no-variant-layout",), "both": ("--no-monad-normalization", "--no-variant-layout"),
             "direct": ("--no-inline",),
             "private": ("--no-inline", "--no-monad-normalization")}
    if frozen:
        source = frozen_controls(host, source)
        modes = {"baseline": ()}
    else:
        producer_expansion(host, source)
        recursive_calls(host, source)
        fusion_guards(host, source)
    summary = {name: {f"O{level}": execute(host, tools, source, name, level, *options)
                      for level in range(4)} for name, options in modes.items()}
    (host.out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    if not frozen:
        audit(summary)
