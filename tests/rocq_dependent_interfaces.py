"""RI7. Replay a checked library with vectors, Sigma, finite payloads and an indexed family."""

import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import require
from repair.check import evidence


EBI = Path(sys.argv[1]).resolve()
FIXTURES = Path(__file__).resolve().parent / "rocq"
CLIENT = "dep_client.ebi"
LIBRARY = "library/dep_lib.ebii"
PUBLISH = ("--emit-interface", "-o", "release", "--emit-rocq", "release/Library.v")
DUMPS = ("--dump-core", "--dump-runtime")
EXPECTED = "{{3,[7,3,7]},5,2}"
SITES = {
    "dep_ops:chain/2": "5:7", "dep_ops:pack/1": "11:1", "dep_ops:lookup/2": "14:1",
    "dep_ops:kind/1": "18:1", "dep_ops:seed/1": "22:1", "dep_ops:count/1": "26:1",
    "dep_lib:sample/0": "6:1", "dep_lib:size/0": "12:1", "dep_lib:depth/0": "15:1",
}


def run(root, *args, error=None, **env):
    result = subprocess.run([EBI, *args], cwd=root, text=True, capture_output=True, timeout=360,
                            env={**os.environ, **env})
    require(result.returncode == int(error is not None) and
            (not error or error in result.stderr) and
            not re.search(r"Sanitizer|runtime error:|internal error|terminate called", result.stderr),
            (args, error, result.returncode, result.stdout[-500:], result.stderr[-1200:]))
    return result


def snapshot(root):
    batch = root / "release"
    return {p.relative_to(batch).as_posix(): p.read_bytes() for p in batch.rglob("*") if p.is_file()}


def declarations(core, model, *, producer=False, imported=False):
    # Match every declaration, including the private type function and the
    # family itself, to its original source member before comparing paths.
    verified = evidence(core, model)
    sites = SITES if producer else {**SITES, "dep_client:main/0": "6:1"}
    records = re.findall(r"^  rocq verified (?:family|total) (\S+) by (\w+)$", core, re.M)
    names = dict(records)
    require(len(records) == len(sites) and names.keys() == sites.keys(), records)
    for owner, symbol in names.items():
        module = owner.split(":")[0]
        prefix = LIBRARY + "/" if imported and module != "dep_client" else ""
        source = f"{prefix}{module}.ebi:{sites[owner]}"
        require(re.search(rf"^  rocq kernel {symbol} line=\d+ source={re.escape(source)} axioms=\[\]$",
                          core, re.M), (owner, symbol, source))
    require(len(verified) == 19, verified)
    repeated = re.findall(r"^  goal #(\d+) (\S+) dep_lib:sample/0 2 < 3 .* value=(\d+)$", core, re.M)
    require(len(repeated) == 2 and len({v for _, _, v in repeated}) == 2, repeated)
    for number, _, _ in repeated:
        require(verified[number] == names["dep_lib:sample/0"] and
                f"2 evidence_{number})" in model, repeated)
    return names


def transcript(core, *, imported, cache):
    if imported:
        heading = f"interface dep_lib rechecked {LIBRARY} modules=2\n"
        require(core.startswith(heading), core[:300])
        core = core[len(heading):]
        require(not re.search(r"(?<!/)dep_(lib|ops)\.ebi:", core), "unqualified package location")
        core = core.replace(LIBRARY + "/", "")
    mode = r"on hits=[1-9]\d* misses=[1-9]\d*" if cache else "off hits=0 misses=0"
    core, count = re.subn(rf"^normalization-cache {mode}\n", "", core, flags=re.M)
    require(count == 1, mode)
    runtime = core.split("runtime-core entry=dep_client ", 1)[1]
    require("function dep_ops:kind/1" not in runtime and
            "function dep_ops:pack/1 ([A]) -> {non_neg_integer(), [A]}" in runtime, runtime)
    return core


def replace(data, old, new):
    # Keep every byte count and the serialized contract intact.
    header, marker, definitions = data.partition(b"DEFINITIONS\n")
    require(marker and len(old) == len(new) and definitions.count(old) == 1, old)
    return header + marker + definitions.replace(old, new)


def rejected(root, previous):
    package = root / LIBRARY
    data = previous["dep_lib.ebii"]

    def reject(incoming, reason, *other, **env):
        package.write_bytes(incoming)
        result = run(root, "check", CLIENT, LIBRARY, *other, *DUMPS, *PUBLISH, error=reason, **env)
        require("rocq verified" not in result.stdout and "runtime-core" not in result.stdout,
                result.stdout[-600:])
        require(snapshot(root) == previous, f"changed release after {reason}")
        return result

    for key in ("EBI_ROCQ", "EBI_ROCQCHK"):
        path = str(root / "absent" / key)
        failure = reject(data, "E_ROCQ_TOOL", **{key: path})
        require(path in failure.stderr and f"{LIBRARY}/dep_ops.ebi:11:26" in failure.stdout, key)
    for old, new, site, error, formula in (
        (b"lookup(Xs, 0)", b"lookup(Xs, 3)", "dep_lib.ebi:8:61", "E_INDEX_EVIDENCE", "3 < 3"),
        (b"length(Xs)", b"1 + 2 + 10", "dep_ops.ebi:11:26", "E_INDEX_EVIDENCE",
         "ebi:add(ebi:add(1, 2), 10) = N"),
        (b"8 div 2", b"8 div 0", "dep_ops.ebi:22:17", "E_DIV_ZERO", "0 < 0"),
        (b"1 + count(Xs)", b"2 + count(Xs)", "dep_ops.ebi:27:27", "E_INDEX_EVIDENCE",
         "N = ebi:add(2, ebi:app(dep_ops:count,"),
    ):
        location = f"{LIBRARY}/{site}"
        failure = reject(replace(data, old, new), f"{location}: error: {error}:")
        require("Rocq verification failed" in failure.stderr and "unverified obligations" in failure.stdout,
                failure.stderr)
        require(any(location in line and formula in line for line in failure.stdout.splitlines()), site)

    # The private type function must still determine the selected clause's
    # result type, even though only seed/1 has a public contract.
    reversed_types = replace(data, b"kind(bytes) -> ebi:binary();\nkind(size) -> ebi:nat().",
                             b"kind(bytes) -> ebi:nat();\nkind(size) -> ebi:binary().")
    failure = reject(reversed_types, f"{LIBRARY}/dep_ops.ebi:22:17: error: type mismatch in dep_ops:seed/1",
                     "--no-normalization-cache")
    require("expected binary(), got 4" in failure.stderr, failure.stderr)

    # Mutate just the summary, then supply two disagreeing definitions of the
    # transitive dependency under the same public contracts.
    claim = b'proof dependency "dep_ops:pack/1"'
    require(data.count(claim) == 1, claim)
    failure = reject(data.replace(claim, claim.replace(b"pack", b"fake")), "E_INTERFACE_CONTRACT")
    require("dep_ops:fake/1" in failure.stderr and "dep_ops:pack/1" in failure.stderr, failure.stderr)
    failure = reject(replace(data, b"8 div 2", b"6 div 2"), "E_INTERFACE_BINDING", "release/dep_lib.ebii")
    for name in ("dep_ops.ebi", LIBRARY, "release/dep_lib.ebii"):
        require(name in failure.stderr, failure.stderr)


def main(root):
    for name in ("dep_ops.ebi", "dep_lib.ebi", CLIENT):
        (root / name).write_bytes((FIXTURES / name).read_bytes())
    producer = run(root, "check", "dep_lib.ebi", "--dump-core", *PUBLISH)
    previous = snapshot(root)
    require(previous.keys() == {"Library.v", "dep_lib.ebii"}, previous.keys())
    names = declarations(producer.stdout, previous["Library.v"].decode(), producer=True)
    data = previous["dep_lib.ebii"]
    summary, _, sources = data.partition(b"DEFINITIONS\n")
    for name in ("lookup/2", "pack/1", "kind/1", "seed/1", "count/1"):
        require(f'proof dependency "dep_ops:{name}"'.encode() in summary, name)

    def verify(*inputs, expected=EXPECTED, imported=True, cache=True):
        flags = () if cache else ("--no-normalization-cache",)
        (root / "Model.v").unlink(missing_ok=True)
        result = run(root, "verify", CLIENT, *inputs, *flags, "--model", *DUMPS, "--emit-rocq", "Model.v")
        value, core = result.stdout.split("\n", 1)
        require(value == expected, value)
        model = (root / "Model.v").read_text()
        symbols = declarations(core, model, imported=imported)
        require(names.items() <= symbols.items(), symbols)
        return model, transcript(core, imported=imported, cache=cache)

    direct = verify(imported=False)
    for name in ("dep_ops.ebi", "dep_lib.ebi"):
        path = root / name
        require(sources.count(path.read_bytes()) == 1, name)
        path.unlink()
    package = root / LIBRARY
    package.parent.mkdir()
    package.write_bytes(data)
    cold = verify("-I", "library", cache=False)
    require(cold == direct, "package replay changed the model, obligations, declarations or runtime")

    # With cache hits enabled the build must replay the same proof sites
    # before rejecting the unsupported native aggregate at the client.
    result = run(root, "build", CLIENT, LIBRARY, *DUMPS, *PUBLISH,
                 error="dep_client.ebi:6:1: error: E_LLVM_UNSUPPORTED")
    require("ebi:sigma" in result.stderr and
            transcript(result.stdout, imported=True, cache=True) == direct[1], result.stderr)
    require(snapshot(root) == previous, "native rejection replaced the checked library")
    rejected(root, previous)

    # A valid replacement has the same contracts and a different result.
    changed = replace(data, b"3, 5, 7", b"3, 5, 9")
    package.write_bytes(replace(changed, b"8 div 2", b"6 div 2"))
    model, core = verify(LIBRARY, expected="{{3,[9,3,9]},4,2}")
    updated = direct[0].replace("cons 7 (@nil nat)", "cons 9 (@nil nat)").replace("ebi_div 8 2", "ebi_div 6 2")
    require(model == updated and model != direct[0] and core != direct[1], "stale dependent definitions")
    require(snapshot(root) == previous, "verification changed the published batch")
    print("PASS RI7 dependent interfaces, source identity, cache, mutations and rollback")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-dependent-interfaces-") as directory:
        main(Path(directory))
