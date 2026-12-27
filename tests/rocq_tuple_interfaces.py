"""B11. Replay tuple laws, concrete expansions and combined Monad contracts."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import call_targets, require, runtime_function
from law_fixtures import LAWS, OPS, instance
from monad_fixtures import MONAD
from rocq_law_interfaces import contract, encode
from verified_batch import instrument, snapshot


ENTRY = "bind_result"
LIBRARY = "library/bind_result.ebii"
CLIENT = "collect.ebi"
PUBLISH = ("--emit-interface", "-o", "release", "--emit-rocq", "release/Laws.v",
           "--dump-core", "--dump-runtime")
TUPLE = '  laws-v1 "tuple_all" "all/1"\n'
MONAD_REQUEST = '  laws-v1 "monad" "result/1"\n'
EQUATIONS = ("length", "round_trip", "success_iff", "first_error")
OPERATIONS = ("mapped", "promote", "first", "collect", "all", "cases")

# Both exports have the same signature and behavior. A requirement for one
# still cannot be satisfied by a proof about the other.
TEMPLATES = """
-spec all(ebi:tuple_map(result, Ts)) -> result(Ts).
all(Xs) -> ebi:tuple_all(Xs).

-spec gather(ebi:tuple_map(result, Ts)) -> result(Ts).
gather(Items) -> ebi:tuple_all(Items).
"""
CONSUMER = """-module(collect).
-export_ebi([empty/0, trio/2, failures/0]).

-spec empty() -> bind_result:result({}).
empty() -> bind_result:all({}).

-spec trio(i32(), i32()) -> bind_result:result({i32(), i32(), atom()}).
trio(First, Last) -> bind_result:all({{ok,First}, {ok,Last}, {ok,ready}}).

-spec failures() -> bind_result:result({i32(), i32(), atom()}).
failures() -> bind_result:all({{ok,12}, {error,missing}, {error,denied}}).
"""


def members(target="all", *, monad=True):
    text = instance("result").replace("pure/1, bind/2", "pure/1, bind/2, all/1, gather/1")
    if not monad:
        text = text.replace("-lawful(monad, [result/1]).", "")
    request = f"-lawful(tuple_all, [{target}/1]).\n" if target else ""
    text = text.replace("-export_type", request + "-export_type")
    return {"monad.ebi": MONAD, "bind_result.ebi": text + TEMPLATES}


def changed_body(summary, units, replacement):
    text = units["bind_result.ebi"]
    require(text.count("ebi:tuple_all(Xs)") == 1, text)
    units["bind_result.ebi"] = text.replace("ebi:tuple_all(Xs)", replacement)
    return encode(ENTRY, summary, units)


def declarations(core, model, *, monad, imported=False):
    source = (LIBRARY + "/" if imported else "") + "bind_result.ebi"
    if imported:
        require(core.startswith(f"interface {ENTRY} rechecked {LIBRARY} modules=2\n"), core[:300])
    prefix = "et_bind_5fresult__all__1__"
    expected = {prefix + key for key in OPERATIONS}
    laws = {f"{ENTRY}:all/1 TupleAll.{key}": prefix + key for key in EQUATIONS}
    if monad:
        other = "el_bind_5fresult__result__1__"
        expected.update(other + key for key in OPS)
        laws.update({f"{ENTRY}:result/1 {group}.{key}": other + key
                     for group, keys in LAWS.items() for key in keys})
    expected.update(laws.values())
    claims = re.findall(r"^  rocq verified law (\S+ \S+) by (\w+)$", core, re.M)
    require(len(claims) == core.count("  rocq verified law ") == len(laws)
            and dict(claims) == laws, claims)
    kernels = re.findall(r"^  rocq kernel (\w+) line=(\d+) source=(.+\.ebi):(\d+:\d+) axioms=\[\]$",
                         core, re.M)
    require(len(kernels) == core.count("  rocq kernel ") == len(expected)
            and {entry[0] for entry in kernels} == expected, kernels)
    sites = {}
    lines = model.splitlines()
    for symbol, line, path, location in kernels:
        require(path == source and lines[int(line) - 1].startswith(f"Polymorphic Definition {symbol}@"),
                (symbol, path, line))
        sites[symbol] = location
    return sites


def expansions(core):
    # The first two fields have equal types. Verify the identities as well as
    # the positions of the bound fields, success payloads and complete errors.
    def target(function):
        key = f"collect:{function}"
        require(call_targets(core, key) == [f"{ENTRY}:all/1"], key)
        [name] = re.findall(r"\] call \S+ -> (\S+)", runtime_function(core, key))
        return name

    empty, trio, failure = map(target, ("empty/0", "trio/2", "failures/0"))
    require(empty != trio == failure and "$Field" not in runtime_function(core, empty), empty)
    body = runtime_function(core, trio)
    require(body.count("] case ::") == 3, body)
    for label, order in (("Field", "012012"), ("Value", "012012"), ("Error", "221100")):
        bindings = re.findall(rf"\${label}(\d+) :: .*?binding=(\d+)", body)
        require("".join(index for index, _ in bindings) == order and len(set(bindings)) == 3
                and len(set(dict(bindings).values())) == 3, bindings)
    errors = re.findall(r"atom (missing|denied) ::", runtime_function(core, "collect:failures/0"))
    require(errors == ["missing", "denied"], errors)


def main(root, ebi):
    tools = instrument(root)
    calls = root / "calls"
    missing = {key: str(root / "unavailable" / key) for key in tools}

    def check(folder, *args, replay=False, error=None):
        calls.write_text("")
        result = subprocess.run([ebi, "check", *args], cwd=folder, text=True, capture_output=True,
                                timeout=420, env={**os.environ, **(tools if replay else missing)})
        unexpected = r"Sanitizer|internal error|runtime error:|terminate called"
        require(result.returncode == int(bool(error)) and (not error or error in result.stderr)
                and not re.search(unexpected, result.stderr),
                (args, error, result.returncode, result.stdout[-500:], result.stderr[-1200:]))
        if replay:
            actions = [json.loads(line)[:2] for line in calls.read_text().splitlines()]
            require(["rocq", "compile"] in actions and actions.count(["rocqchk", "-silent"]) == 1,
                    actions)
        if error:
            require(not re.search(r"rocq (verified|kernel)|runtime-core entry=", result.stdout),
                    result.stdout[-500:])
        return result

    with TemporaryDirectory(dir=root) as temp:
        source = Path(temp)

        def produce(out, sources, *, replay=False):
            for name, body in sources.items():
                (source / name).write_text(body)
            flags = ("--emit-rocq", f"{out}/Laws.v", "--dump-core") if replay else ()
            result = check(source, "bind_result.ebi", "--emit-interface", "-o", out, *flags,
                           replay=replay)
            packet = (source / out / "bind_result.ebii").read_bytes()
            return packet, contract(packet, ENTRY, sources), result.stdout

        _, ordinary, _ = produce("plain", members(None, monad=False))
        require("laws-v1" not in ordinary, ordinary)
        single, one, core = produce("tuple", members(monad=False), replay=True)
        require(one.count(TUPLE) == 1 and one.replace(TUPLE, "") == ordinary, one)
        sites = declarations(core, (source / "tuple/Laws.v").read_text(), monad=False)
        original, summary, core = produce("both", members(), replay=True)
        require(summary.count(MONAD_REQUEST) == 1 and summary.replace(MONAD_REQUEST, "") == one,
                summary)
        model = (source / "both/Laws.v").read_text()
        combined = declarations(core, model, monad=True)
        require(sites.items() <= combined.items(), "the Monad request moved tuple law sites")

    # Nothing from the producer's directory is available to the client.
    library = root / LIBRARY
    library.parent.mkdir()
    (root / CLIENT).write_text(CONSUMER)
    (root / "required.ebii").write_bytes(original)
    library.write_bytes(original)
    consumer = check(root, CLIENT, "-I", "library", "--require-interface", "required.ebii",
                     "--prover", "rocq", *PUBLISH, replay=True)
    release = root / "release"
    require((release / "Laws.v").read_text() == model, "the imported model changed")
    require(declarations(consumer.stdout, model, monad=True, imported=True) == combined,
            "the imported proofs changed their source bindings")
    expansions(consumer.stdout)
    packet = (release / "collect.ebii").read_bytes()
    forwarded = contract(packet, "collect", {**members(), CLIENT: CONSUMER})
    require(forwarded.count(TUPLE) == forwarded.count(MONAD_REQUEST) == 1, forwarded)
    saved = snapshot(release)
    print("PASS B11 tuple and Monad declarations, import, concrete expansion and re-export", flush=True)

    def reject(incoming, error, *extra):
        library.write_bytes(incoming)
        result = check(root, CLIENT, LIBRARY, *extra, *PUBLISH, error=error)
        require(snapshot(release) == saved, f"release changed after {error}")
        return result.stderr

    # Supply internally consistent packages with a missing or redirected
    # request. Only the previous contract identifies the required target.
    for target in (None, "gather"):
        replacement = TUPLE.replace("all/1", "gather/1") if target else ""
        changed = encode(ENTRY, summary.replace(TUPLE, replacement), members(target))
        reason = reject(changed, "E_INTERFACE_CONTRACT", "--require-interface", "required.ebii")
        require("required.ebii" in reason and TUPLE.strip() in reason, reason)
    for changed in (encode(ENTRY, summary.replace(TUPLE, ""), members()),
                    encode(ENTRY, summary, members("gather"))):
        reason = reject(changed, "E_INTERFACE_CONTRACT")
        require(TUPLE.strip() in reason, reason)

    # A sequence has the same public type and is callable without a law
    # request. The tuple proof must check the selected intrinsic itself.
    sequence = "ebi:tuple_sequence(Xs)"
    library.write_bytes(changed_body(ordinary, members(None, monad=False), sequence))
    check(root, CLIENT, LIBRARY)
    for changed, code in ((sequence, "E_LAW_INSTANCE"),
                          ("ebi:tuple_all(Other)", "E_TUPLE_MAP"),
                          ("ok, ebi:tuple_all(Xs)", "E_TUPLE_MAP")):
        reason = reject(changed_body(summary, members(), changed), code)
        require(f"{LIBRARY}/bind_result.ebi:" in reason, reason)
    reject(single, "E_ROCQ_TOOL")
    print("PASS B11 changed requirements, wrong definitions and missing tools preserve the batch")

    # Import the re-export in isolation. Stage a diagnostic model outside
    # the release and require a fresh check even with no tools available.
    fresh = root / "downstream"
    fresh.mkdir()
    (fresh / "collect.ebii").write_bytes(packet)
    (fresh / "user.ebi").write_text("-module(user).\nread() -> collect:trio(4,9).\n")
    check(fresh, "user.ebi", "collect.ebii", "--emit-interface", "-o", "new",
          "--emit-rocq", "Replay.v", error="E_ROCQ_TOOL")
    require((fresh / "Replay.v").read_text() == model and not (fresh / "new/user.ebii").exists(),
            "the downstream package lost a request or reused previous evidence")
    require(snapshot(release) == saved, "downstream failure changed the producer's release")
    print("PASS B11 downstream verification reconstructs both models from embedded sources")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-tuple-interfaces-") as directory:
        main(Path(directory), Path(sys.argv[1]).resolve())
