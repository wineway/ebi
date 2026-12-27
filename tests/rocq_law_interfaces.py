"""B15. Recheck the actual Monad instances in nested source interfaces."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import require, run_scalar
from law_fixtures import FIXTURES, LAWS, OPS, instance
from monad_fixtures import MONAD
from verified_batch import instrument, snapshot


KINDS = ("option", "result")
LIBRARY = "library/law_pair.ebii"
CLIENT = "law_user.ebi"
RELEASE = "law_user.ebii"
PUBLISH = ("--emit-interface", "--emit-llvm", "--emit-rocq", "release/Laws.v",
           "--dump-core", "--dump-runtime", "-o", "release")

PAIR = """-module(law_pair).
-export_ebi([pass/1]).

-spec wrap(i32()) -> bind_result:result(i32()).
wrap(I) -> bind_result:pure(I).

-spec start(i32()) -> bind_result:result(i32()).
start(0) -> {error, missing};
start(I) -> wrap(I).

-spec pass(i32()) -> i32().
pass(I) ->
    {ok, X} = bind_option:pure(I),
    case bind_result:bind(start(X), fun wrap/1) of
        {ok, Y} -> Y;
        {error, missing} -> 17;
        {error, _} -> 3
    end.
"""
USER = """-module(law_user).
-export([apply/1]).
-spec apply(i32()) -> i32().
apply(I) -> law_pair:pass(I).
"""
DRIVER = """#include <cstdint>
extern "C" int32_t ebi_8_law_user_apply_1(int32_t*, int32_t);
int main() {
    const int32_t values[] = {INT32_MIN, -1, 0, 1, INT32_MAX};
    for (int32_t input : values) {
        int32_t result = 99;
        if (ebi_8_law_user_apply_1(&result, input)) return 1;
        if (result != (input == 0 ? 17 : input)) return 2;
    }
}
"""


def members(*requested):
    sources = {"monad.ebi": MONAD, "law_pair.ebi": PAIR}
    for kind in KINDS:
        name = f"bind_{kind}.ebi"
        sources[name] = instance(kind) if kind in requested else (FIXTURES / name).read_text()
    return sources


def encode(entry, summary, sources):
    # Count bytes rather than characters. Inferred effects can contain Unicode.
    def field(text):
        value = text.encode()
        return f"{len(value)}\n".encode() + value + b"\n"

    body = b"".join(field(name) + field(sources[name]) for name in sorted(sources))
    return b"EBI-INTERFACE 2\n" + field(entry) + field(summary) + b"DEFINITIONS\n" + body


def contract(data, entry, sources):
    summary = data.split(b"\n", 4)[4].partition(b"\nDEFINITIONS\n")[0].decode()
    require(data == encode(entry, summary, sources), (entry, sources.keys()))
    return summary


def requested(summary):
    lines = summary.splitlines(keepends=True)
    for kind in KINDS:
        indices = [i for i, line in enumerate(lines) if line.startswith("  implements ")
                   and f" via {kind}/1 " in line]
        require(len(indices) == 3, (kind, indices))
        lines.insert(indices[-1] + 1, f'  laws-v1 "monad" "{kind}/1"\n')
    return "".join(lines)


def transcript(core, model, archive=None):
    prefix = f"{archive}/" if archive else ""
    if archive:
        entry = Path(archive).stem
        count = 4 if archive == LIBRARY else 5
        header = f"interface {entry} rechecked {archive} modules={count}\n"
        require(core.startswith(header), core[:300])
    # The imported declarations must point into this package's definitions.
    # No instance may borrow the other one's theorem for the same equation.
    lines = model.splitlines()
    records = re.findall(r"^  rocq kernel (\w+) line=(\d+) source=(.+\.ebi):(\d+:\d+) axioms=\[\]$",
                         core, re.M)
    claims = re.findall(r"^  rocq verified law (\S+) (\S+) by (el_\w+)$", core, re.M)
    require(len(records) == core.count("  rocq kernel ") == 34, records)
    require(len(claims) == core.count("  rocq verified law ") == 24, claims)
    require(len({name for name, *_ in records}) == 34 and
            len({name for _, _, name in claims}) == 24, claims)
    verified = {}
    for kind in KINDS:
        module = f"bind_{kind}"
        owner = f"{module}:{kind}/1"
        source = prefix + module + ".ebi"
        laws = {law: name for target, law, name in claims if target == owner}
        expected = {f"{group}.{item}": item for group, items in LAWS.items() for item in items}
        require({law: name.rsplit("__", 1)[-1] for law, name in laws.items()} == expected,
                (owner, laws))
        sites = {}
        for name, line, path, loc in records:
            if path != source:
                continue
            declaration = lines[int(line) - 1]
            require(re.search(rf"\bDefinition {name}\b", declaration), (name, declaration))
            sites[name] = loc
        definitions = sites.keys() - set(laws.values())
        require(len(sites) == 17 and len(definitions) == 5 and
                {name.rsplit("__", 1)[-1] for name in definitions} == set(OPS),
                (source, sites, laws))
        verified[owner] = (laws, sites)
    return verified


def main(root, ebi):
    tools = instrument(root)
    calls = root / "calls"
    absent = {key: str(root / "absent" / key) for key in tools}

    def run(folder, *args, error=None, replay=False, **options):
        calls.write_text("")
        p = subprocess.run([ebi, *args], cwd=folder, text=True, capture_output=True, timeout=360,
                           env={**os.environ, **tools, **options})
        require(p.returncode == int(error is not None) and (not error or error in p.stderr)
                and not re.search("Sanitizer|runtime error:|internal error|terminate called", p.stderr),
                (args, error, p.returncode, p.stdout[-500:], p.stderr[-1300:]))
        actions = [json.loads(line)[:2] for line in calls.read_text().splitlines()]
        if replay:
            require(actions.count(["rocqchk", "-silent"]) == 1
                    and ["rocq", "compile"] in actions, (args, actions))
        if error:
            require("rocq verified law" not in p.stdout and "runtime-core entry=" not in p.stdout,
                    p.stdout[-500:])
            if error == "E_LAW_PROOF":
                require(["rocq", "compile"] in actions, (args, actions))
        return p

    # Compute ordinary contracts from the actual bodies with the prover absent.
    # Changing either implementation can also change its inferred effects.
    sources = members(*KINDS)
    broken = {}
    with TemporaryDirectory(dir=root) as source:
        folder = Path(source)

        def write(units):
            for name, text in units.items():
                (folder / name).write_text(text)

        def plain(units, target):
            write(units)
            run(folder, "check", "law_pair.ebi", "--emit-interface", "-o", target, **absent)
            data = (folder / target / "law_pair.ebii").read_bytes()
            return data, contract(data, "law_pair", units)

        old, ordinary = plain(members(), "plain")
        require("laws-v1" not in ordinary, ordinary)
        for kind, before, after in (
            ("option", "pure(X) -> {ok, X}.", "pure(X) -> none."),
            ("result", " -> {error, Why};", " -> {error, bad};"),
        ):
            name = f"bind_{kind}.ebi"
            units, claimed = members(), sources.copy()
            for group in (units, claimed):
                require(group[name].count(before) == 1, name)
                group[name] = group[name].replace(before, after)
            _, summary = plain(units, kind)
            broken[kind] = encode("law_pair", requested(summary), claimed)

        write(sources)
        producer = run(folder, "check", "law_pair.ebi", "--emit-interface", "-o", "package",
                       "--emit-rocq", "package/Laws.v", "--dump-core", replay=True)
        data = (folder / "package/law_pair.ebii").read_bytes()
        summary = contract(data, "law_pair", sources)
        require(summary == requested(ordinary), summary)
        model = (folder / "package/Laws.v").read_text()
        expected = transcript(producer.stdout, model)

    # The only available copy now consists of the summary and four sources.
    package = root / LIBRARY
    package.parent.mkdir()
    package.write_bytes(data)
    (root / CLIENT).write_text(USER)
    published = root / "release"
    built = run(root, "build", CLIENT, "-I", "library", "--prover", "rocq", *PUBLISH, replay=True)
    generated = (published / "Laws.v").read_text()
    require(transcript(built.stdout, generated, LIBRARY) == expected, "changed law bindings")
    require(model == generated, "changed imported definitions")
    downstream = (published / RELEASE).read_bytes()
    transferred = contract(downstream, "law_user", {**sources, CLIENT: USER})
    require(transferred.count("  laws-v1 ") == 2, transferred)
    saved = snapshot(published)
    objects = sorted(published.glob("*.o"))
    run_scalar(root, objects, DRIVER)
    print("PASS B15 both instances checked, imported, linked and executed", flush=True)

    def reject(incoming, reason, *extra, **env):
        package.write_bytes(incoming)
        failure = run(root, "build", CLIENT, LIBRARY, *extra, *PUBLISH, error=reason, **env)
        require(snapshot(published) == saved, f"replaced release after {reason}")
        return failure.stderr

    # A request and its summary must agree in both directions. Requiring a
    # previous contract also checks the requested set, without importing it.
    (root / "old.ebii").write_bytes(old)
    for incoming, extra in (
        (encode("law_pair", ordinary, sources), ()),
        (encode("law_pair", summary, members("result")), ()),
        (data, ("--require-interface", "old.ebii")),
    ):
        reason = reject(incoming, "E_INTERFACE_CONTRACT", *extra)
        require("laws-v1" in reason, reason)
    for key, missing in absent.items():
        reason = reject(data, "E_ROCQ_TOOL", **{key: missing})
        require(missing in reason, reason)
    for kind, replacement in broken.items():
        reason = reject(replacement, "E_LAW_PROOF")
        law = "left_identity" if kind == "option" else "right_identity"
        require(f"{LIBRARY}/bind_{kind}.ebi:" in reason and
                f"bind_{kind}:{kind}/1 LawfulMonad.{law}" in reason, reason)
    run_scalar(root, objects, DRIVER)
    print("PASS B15 stale contracts, unavailable tools and invalid laws preserve the release", flush=True)

    # A downstream user can replay both proofs from the repackaged sources
    # alone, without any of the original interfaces or compiled objects.
    fresh = root / "downstream"
    fresh.mkdir()
    (fresh / RELEASE).write_bytes(downstream)
    (fresh / "final.ebi").write_text("-module(final).\ncall(I) -> law_user:apply(I).\n")
    result = run(fresh, "verify", "final.ebi", RELEASE, "--no-normalization-cache",
                 "--emit-rocq", "Again.v", "--dump-core", replay=True)
    replayed = (fresh / "Again.v").read_text()
    require(transcript(result.stdout, replayed, RELEASE) == expected and model == replayed,
            "a transitive import changed the definitions, source mapping or laws")
    require(snapshot(published) == saved, "verification modified the release")
    print("PASS B15 all five source modules replayed from a single downstream interface")


if __name__ == "__main__":
    os.environ["EBI_CXX"] = sys.argv[2]
    with TemporaryDirectory(prefix="ebi-law-interfaces-") as directory:
        main(Path(directory), Path(sys.argv[1]).resolve())
