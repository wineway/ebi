"""C08. Keep synchronous atom exceptions distinct from returned errors."""

import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check


FIXTURES = Path(__file__).resolve().parent / "placement"
MODULES = ("error_atoms", "error_atoms_peer")
REASONS = ("after_failed", "atom-seven", "closed", "filter_first", "map_second",
           "rethrown", "unseen", "waiting")
EXTRA = {reason: -index for index, reason in enumerate(REASONS, 1)}
BUILTINS = {"badarith": 1, "badarg": 2, "system_limit": 12}


def inspect(out, module, level, inline):
    abi = json.loads((out / f"{module}.abi.json").read_bytes())
    check(abi["module"] == module and abi["optimization"] == level and abi["resource_context"]
          and abi["variant_options"]["inline"] == inline, (module, level, inline))
    check(abi["error_atoms"] == EXTRA, (module, abi["error_atoms"]))
    status = abi["status"]
    check(status["ok"] == 0 and status["closed"] == 9 and status["waiting"] == 13
          and status["badarith"] == 1 and status["badarg"] == 2
          and status["resource_system_limit"] == 12, status)

    # Each object exports only its own entries, with its own ordinary atom IDs.
    public = {e["function"]: e for e in abi["entries"] if e["visibility"] == "external"}
    names = ["tagged/1", "command/1"]
    if module == "error_atoms":
        names += ["dispatch/1", "known/0", "miss/0", "again/1", "replace/1", "cleaned/1",
                  "joined/1", "empty/1", "anonymous/1"]
        relay, = [e for e in abi["entries"] if e["function"] == "error_atoms:relay/1"]
        check(relay["visibility"] == "internal" and relay["tagged"], relay)
        before = (out / "error_atoms.before.ll").read_text()
        for entry in (relay, public["error_atoms:tagged/1"], public["error_atoms:command/1"]):
            symbol = re.escape(entry["symbol"])
            body, = re.findall(rf"^define [^\n]+@{symbol}\(.*?^\}}", before, re.M | re.S)
            # Only an active catch has to distinguish an exception from
            # a returned error. The relay must preserve the status verbatim.
            if entry is relay:
                check(re.search(r"(%[-\w.]+) = musttail call i32 @ebi_16_error_atoms_peer_tagged_1"
                                r"\(ptr %out, ptr %context, i8 [^\n]+\)\n\s*ret i32 \1\b", body),
                      entry["symbol"])
            else:
                check("musttail" not in body and re.search(r"icmp sge i32 %[-\w.]+, 16\b", body),
                      entry["symbol"])
    else:
        names += ["signal/1"]
    check(public.keys() == {module + ":" + name for name in names}, public)
    for name in names:
        entry = public[module + ":" + name]
        wide = name in ("command/1", "anonymous/1", "empty/1")
        check(entry["tagged"] == (name in ("tagged/1", "command/1"))
              and entry["payload"]["bytes"] == (4 if wide else 1)
              and [p["bytes"] for p in entry["parameters"]] == [1] * int(name[-1]), entry)

    codes = {**EXTRA, **BUILTINS}
    operations = abi["operations"]
    raised = [op for op in operations if op["operation"] == "erlang:error"]
    for op in raised:
        check(op["status"] == codes[op["reason"]] and op["type"] == "none()"
              and op["value_id"] > 0 and op["source"], op)
    reasons = {op["reason"] for op in raised}
    if module == "error_atoms":
        check({"after_failed", "map_second", "filter_first", "rethrown"} <= reasons, reasons)
        catches = [op["reasons"] for op in operations if op["operation"] == "try/catch"]
        check(["filter_first", "map_second", "badarg", "badarith", "system_limit"] in catches
              and ["unseen"] in catches, catches)
        check(any(not op["tail"] for op in raised), raised)
    else:
        check(reasons == codes.keys() - {"unseen", "after_failed"}, reasons)
        check(any(op["tail"] for op in raised), raised)
    atoms = [abi["atoms"][name] for name in ("map_second", "ok")]
    check(len(set(atoms)) == 2 and min(atoms) >= 16, atoms)
    return atoms


def reject(host):
    # These are well-typed source programs outside the literal, terminal subset.
    for name, body in {
        "computed": "error(X)",
        "dynamic_atom": "erlang:error(case X of 0 -> foo; _ -> bar end)",
        "aliased": "Atom = map_second, erlang:error(Atom)",
        "structured": "erlang:error({bad,X})",
        "nonterminal": "error(map_second), X",
        "thrown": "throw(map_second)",
        "exitcall": "exit(map_second)",
        "wildcard": "try X catch error:_ -> 7 end",
        "wrongclass": "try X catch throw:map_second -> 7 end",
        "trace": "try X catch error:map_second:T -> 7 end",
        "bound_payload": "try X catch error:{case_clause,V} -> 7 end",
        "match_trace": "try X catch error:{try_clause,_}:T -> 7 end",
        "wrong_reason": "try X catch error:{other,_} -> 7 end",
        "guarded_trace": "try X catch error:map_second:T when X > 0 -> 7 end",
    }.items():
        source = host.out / f"{name}.ebi"
        source.write_text(f"-module({name}).\n-export([go/1]).\n-spec go(u8()) -> u8().\n"
                          f"go(X) -> {body}.\n")
        host.run(host.ebi, "check", source)
        out = host.out / name
        diagnostic = host.run(host.ebi, "build", source, "-o", out, error="E_LLVM_UNSUPPORTED")
        expected = "catch requires a literal" if "catch" in body else "cannot lower"
        check(expected in diagnostic and not list(out.glob("*.o")), diagnostic)


def exercise(host, level, inline):
    out = host.out / f"release-{level}-{inline}"
    # A name defined only by a handler still needs the same code in both
    # reports. Rotate the entry module independently of the inline option.
    order = MODULES if (level % 2 == 0) == inline else MODULES[::-1]
    sources = [FIXTURES / f"{name}.ebi" for name in order]
    flags = [] if inline else ["--no-inline"]
    host.run(host.ebi, "build", *sources, "--emit-llvm", f"-O{level}", *flags, "-o", out)
    atoms = [atom for module in MODULES for atom in inspect(out, module, level, inline)]
    objects = [out / f"{name}.o" for name in MODULES]
    host.link(out / "probe", host.out / "host.o", *objects)
    host.run(out / "probe", *map(str, atoms))


def run(work, args):
    host = Host([*args[:4], work, *args[4:]], strict=True)
    host.compile(FIXTURES / "error_atoms.cpp", work / "host.o")
    reject(host)
    for level in range(4):
        for inline in (True, False):
            exercise(host, level, inline)
            print("PASS", f"O{level}", "inline" if inline else "--no-inline",
                  "3074 checked calls and 6 protected result slots", flush=True)


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-error-atoms-") as directory:
        run(Path(directory), sys.argv[1:])
