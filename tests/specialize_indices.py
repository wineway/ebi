"""B13. Check length selection against the original Rocq goals and imported definitions."""

import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import require, runtime_function
from repair.check import evidence


EBI = Path(sys.argv[1]).resolve()
SOURCE = """-module(weights).
-export_ebi([dot/2]).
-total([dot/2]).
-specialize(dot/2, [{N,4}, {N,8}, {N,16}, {N,4}]).
-spec dot(vec(N,integer()),vec(N,integer())) -> integer().
dot([],[]) -> 0;
dot([X|Xs],[Y|Ys]) -> X * Y + dot(Xs,Ys).
"""
LENGTHS = (0, 3, 4, 8, 16, 17)
CLIENT = """-module(aa_user).
-export([main/0,known/2,abstract/2,local_call/0]).
-total([main/0]).
-spec known(vec(4,integer()),vec(4,integer())) -> integer().
known(Xs,Ys) -> weights:dot(Xs,Ys).
-spec abstract(vec(M,integer()),vec(M,integer())) -> integer().
abstract(Xs,Ys) -> weights:dot(Xs,Ys).
-spec main() -> integer().
main() -> weights:dot([1,2,3,4],[5,6,7,8]) + weights:dot([2],[3]).

-specialize(dot/2, [{N,3}]).
-spec dot(vec(N,integer()),vec(N,integer())) -> integer().
dot(_,_) -> 42.
-spec local_call() -> integer().
local_call() -> dot([1,2,3],[1,2,3]) + dot([1,2,3,4],[1,2,3,4]).
"""
for length in LENGTHS:
    items = str(list(range(length)))
    CLIENT += (f"-spec literal{length}() -> integer().\n"
               f"literal{length}() -> weights:dot({items},{items}).\n")

ORDINARY = """-module(metric).
-export([score/2,known/2,main/0]).
-specialize(score/2, [{Size,0},{Size,3},{Size,4}]).
-spec score(vec(Size,integer()),vec(Size,integer())) -> integer().
score([],[]) -> 7;
score([X|Xs],[Y|Ys]) -> X - Y + score(Xs,Ys).
-spec known(vec(ebi:add(2,2),integer()),vec(4,integer())) -> integer().
known(A,B) -> score(A,B).
-spec main() -> integer().
main() -> score([],[]) + score([1,2,3],[4,5,6]) + score([1] ++ [2,3,4],[3,4,5,6]).
"""


def run(root, *args, error=None, **env):
    result = subprocess.run((EBI, *args), cwd=root, env={**os.environ, **env}, timeout=360,
                            capture_output=True, text=True)
    output = result.stdout + result.stderr
    require(result.returncode == int(error is not None) and (not error or error in result.stderr)
            and not re.search("Sanitizer|internal error|terminate called|runtime error:", output),
            (args, error, result.returncode, output[-1800:]))
    return output


def checked(root, *args):
    model = root / "actual.v"
    model.unlink(missing_ok=True)
    output = run(root, "check", *args, "--dump-core", "--dump-runtime", "--emit-rocq", model)
    text = model.read_text()
    core, runtime = output.split("runtime-core entry=")
    require(evidence(core, text), core[-1800:])
    return core, runtime, text


def selected(core, source, variable, requests):
    table = {}
    for declaration in re.split(r"^(?:runtime|total) ", core, flags=re.M)[1:]:
        if f"  instance {source}\n" not in declaration:
            continue
        match = re.search(rf"  specialization full {variable}=(\d+) requests=(\d+)", declaration)
        require(match, declaration[:800])
        size, count = map(int, match.groups())
        key = declaration.split()[0]
        require(size not in table and requests.get(size) == count, (key, size, count, table))
        require(key.startswith(source.split(":")[0] + ":") and key != source, key)
        require(declaration.splitlines()[0].count(f"ebi:vec({size}, integer())") == 2, key)
        table[size] = key
    require(table.keys() == requests.keys(), (source, requests, table))
    return table


def calls(runtime, name, *expected):
    body = runtime_function(runtime, name)
    resolved = re.findall(r"\] call \S+ -> (\S+) ::", body)
    require(resolved == list(expected), (name, expected, resolved))


def producer(core, runtime, model):
    source = "weights:dot/2"
    instances = selected(core, source, "N", {4: 2, 8: 1, 16: 1})
    require("specialization generic length=N " in core, source)
    for key in (source, *instances.values()):
        require(f"  rocq verified total {key} by " in core, key)
        require(core.count(f" {key} coverage ") == 2, key)
        require(runtime_function(runtime, key).count("clause[") == 2, key)
        calls(runtime, key, source)
    require("[N > 0] [N = 0]" in core and "[N = 0] [N > 0]" in core, core[-1000:])
    require(model.count("(Z.mul head_1 head_2)") == 4 and model.count("False_rect _ evidence_") == 8,
            model[-1200:])
    return instances


def client(core, runtime, model):
    instances = producer(core, runtime, model)
    for size in LENGTHS:
        calls(runtime, f"aa_user:literal{size}/0", instances.get(size, "weights:dot/2"))
    calls(runtime, "aa_user:known/2", instances[4])
    calls(runtime, "aa_user:abstract/2", "weights:dot/2")
    calls(runtime, "aa_user:main/0", instances[4], "weights:dot/2")
    local = selected(core, "aa_user:dot/2", "N", {3: 1})
    calls(runtime, "aa_user:local_call/0", local[3], "aa_user:dot/2")
    require("aa_user:abstract/2 (M : non_neg_integer()) M = M" in core, core[-1200:])
    require("(symbolic length)" in core and "(unrequested length)" in core, core[-1200:])


def interfaces(root):
    source, user = root / "weights.ebi", root / "aa_user.ebi"
    source.write_text(SOURCE)
    producer(*checked(root, source.name, "--emit-interface", "-o", "library"))
    archive = root / "library" / "weights.ebii"
    original = archive.read_bytes()
    summary = original.split(b"\nDEFINITIONS\n")[0].decode()
    entries = re.findall(r'^  length instance "weights:dot/2" N=(\d+)$', summary, re.M)
    require(sorted(map(int, entries)) == [4, 8, 16] and "$ebi$inst$" not in summary, summary)
    source.unlink()
    user.write_text(CLIENT)
    imported = (user.name, "-I", "library")
    result = checked(root, *imported, "--no-partial-specialization", "--no-normalization-cache")
    require("interface weights rechecked library/weights.ebii modules=1" in result[0], result[0][:200])
    client(*result)
    run(root, "check", *imported, error="E_ROCQ_TOOL", EBI_ROCQ=str(root / "missing-rocq"))
    require(run(root, "verify", *imported, "--model").strip() == "76", "unexpected dot result")
    user.write_text(CLIENT.replace("[5,6,7,8]", "[5,6,7]"))
    rejected = run(root, "check", *imported, "--dump-core", error="E_INDEX_EVIDENCE")
    require("4 = 3 in definition aa_user:main/0" in rejected, rejected[-1100:])
    user.write_text(CLIENT)
    # Keep byte counts unchanged while corrupting either half of the package.
    for old, new in ((b'"weights:dot/2" N=4', b'"weights:dot/2" N=5'),
                     (b"{N,8}", b"{N,9}")):
        require(original.count(old) == 1, old)
        archive.write_bytes(original.replace(old, new))
        run(root, "check", *imported, error="E_INTERFACE_CONTRACT")
    archive.write_bytes(original)
    # An unrelated private declaration shifts the generated function keys.
    # Requiring the old contract still compares the same source and extents.
    extra = "-spec earlier() -> integer().\nearlier() -> 0.\n"
    source.write_text(SOURCE.replace("-spec dot", extra + "-spec dot"))
    required = (user.name, source.name, "--require-interface", archive)
    client(*checked(root, *required))
    source.write_text(SOURCE.replace("{N,8}", "{N,9}"))
    run(root, "check", *required, error="E_INTERFACE_CONTRACT")
    require(archive.read_bytes() == original, "rechecking a client changed the package")
    print("PASS checked length instances, original proofs, literal and abstract routes, interface replay")


def ordinary(root):
    source = root / "metric.ebi"
    source.write_text(ORDINARY)
    core, runtime, model = checked(root, source.name)
    instances = selected(core, "metric:score/2", "Size", {0: 1, 3: 1, 4: 1})
    calls(runtime, "metric:main/0", instances[0], instances[3], instances[4])
    calls(runtime, "metric:known/2", instances[4])
    for key in instances.values():
        calls(runtime, key, "metric:score/2")
    require("ebi:add(1, 3) = 4" in core and "ebi:add(2, 2) = 4" in core, core[-1200:])
    require(model.count(" : False :=") == 8 and "  rocq verified total " not in core, model[-1400:])
    # All requested lengths are valid individually. Neither membership nor
    # resolving one operand to a constant proves equality with the other.
    for invalid, goal in (
        (ORDINARY.replace("[3,4,5,6]", "[3,4,5]"), "ebi:add(1, 3) = 3"),
        (ORDINARY.replace("vec(ebi:add(2,2)", "vec(Unknown"), "Unknown = 4"),
        (ORDINARY.replace("vec(ebi:add(2,2)", "vec(A")
         .replace("vec(4,integer())", "vec(B,integer())"), "A = B"),
    ):
        source.write_text(invalid)
        output = run(root, "check", source.name, "--dump-core", error="E_INDEX_EVIDENCE")
        require(goal in output and "unverified obligations" in output, output[-1200:])
    unpaired = ORDINARY.replace("-specialize(score/2, [{Size,0},{Size,3},{Size,4}]).", "")
    unpaired = unpaired.replace("vec(Size,integer())", "vec(Other,integer())", 1)
    missing = ORDINARY.replace("score([],[]) -> 7;\nscore([X|Xs],[Y|Ys]) -> X - Y + score(Xs,Ys).",
                               "score([],[]) -> 7.")
    for invalid, goal in ((unpaired, "[Other > 0] [Size = 0]"), (missing, "[Size > 0] unreachable")):
        source.write_text(invalid)
        output = run(root, "check", source.name, "--dump-core", error="E_ROCQ_UNSUPPORTED")
        require(goal in output and "coverage outside a definition" in output, output[-1200:])
    print("PASS ordinary coverage, original branch premises, unequal and unproved length rejection")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-length-requests-") as directory:
        ordinary(Path(directory))
        interfaces(Path(directory))
