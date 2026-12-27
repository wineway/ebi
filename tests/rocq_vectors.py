"""RI4. Replay vector recursion and tuple observations in one kernel audit."""

from collections import Counter, defaultdict
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from textwrap import dedent

from frontend_cases import require
from repair.check import evidence


HERE = Path(__file__).resolve().parent
SOURCES = (HERE.parent / "examples/vectors.ebi", HERE / "rocq/vector_steps.ebi",
           HERE / "rocq/vector_shapes.ebi")
EXPECTED = ("{[{1,3},{2,2},{3,1}],[{11,5},{0,11},{13,5},{5,0}],{5,13},"
            "[],[{7,{4}}],{1},1,{1,2,3},{1,{2,3}}}")


def recursive_goals(append, get, zip_rows, m, n, length, shared):
    """Keep the direction of each source equation and all three tail comparisons."""
    tail = f"ebi:sub({m}, 1)"
    shorter = f"ebi:sub({length}, 1)"
    both = f"ebi:sub({shared}, 1)"
    return {
        append: [f"ebi:add(0, {n}) = {n}", f"{tail} = {tail}", f"{n} = {n}",
                 f"ebi:add({m}, {n}) = ebi:add(ebi:add({tail}, {n}), 1)"],
        get: ["1 <= I", f"{shorter} = {shorter}", f"ebi:sub(I, 1) < {shorter}",
              f"unreachable [{length} = 0]"],
        zip_rows: ["0 = 0", *([f"{both} = {both}"] * 3),
                   f"{shared} = ebi:add({both}, 1)",
                   f"unreachable [{shared} > 0] [{shared} = 0]",
                   f"unreachable [{shared} = 0] [{shared} > 0]"],
    }


def client_goals(left, right, indices):
    size = f"ebi:add({left}, {right})"
    count = left + right
    goals = [f"{left} = {left}", f"{right} = {right}"]
    for i in indices:
        goals.extend([f"{size} = {size}", f"{i} < {size}"])
    # The second input to zip generates two obligations at one use site.
    return goals + [f"{size} = {count}", f"{size} = {size}",
                    f"{size} = {count}", f"{count} = {size}"]


ORIGINAL = {
    **recursive_goals("vectors:append/2", "vectors:get/2", "vectors:zip/2",
                      "M", "N", "N", "N"),
    **recursive_goals("vector_steps:join/2", "vector_steps:fetch/2", "vector_steps:rows/2",
                      "P", "Q", "L", "K"),
    "vectors:main/0": client_goals(2, 1, [2, 1, 0]),
    "vector_shapes:empty/0": ["0 = 0"],
    "vector_shapes:singleton/0": ["1 = 1"],
    "vector_shapes:inspect/0": client_goals(1, 3, [3, 0, 3, 1]) + [
        "ebi:add(1, 3) = ebi:add(1, 3)", "2 < ebi:add(1, 3)", "3 = 3", "0 = 0", "1 = 1"],
}


def source_formula(text):
    if text.startswith("coverage "):
        return "unreachable " + " ".join(re.findall(r"\[[^]]+\]", text.split("unreachable")[0]))
    statement = text.split(" in definition ")[0].split(" value=")[0].rsplit("] ", 1)[-1]
    return re.sub(r"\bv\d+\b", "I", statement)


def operations(term):
    # Preserve the arithmetic operators, constants and comparison direction.
    # Gallina can freely rename binders and choose local witnesses for subtraction.
    term = term.replace("ebi_add", "ebi:add").replace("ebi_index_sub", "ebi:sub")
    return re.findall(r"\b(?:ebi:add|ebi:sub|False|\d+)\b|<=|[=<]", term)


def proof_sites(core, model):
    """Associate each source occurrence with exactly one checked proposition."""
    verified = evidence(core, model)
    totals = dict(re.findall(r"^  rocq verified total (\S+) by (\w+)$", core, re.M))
    require(len(set(totals.values())) == len(totals), totals)
    locations = sorted((int(n) - 1, name) for name, n in re.findall(
        r"^  rocq kernel (\w+) line=(\d+) ", core, re.M))
    lines = model.splitlines()
    bodies = {}
    proofs = {}
    for i, (start, name) in enumerate(locations):
        end = locations[i + 1][0] if i + 1 < len(locations) else len(lines)
        body = bodies[name] = "\n".join(lines[start:end])
        for number, proposition in re.findall(r"\blet\s+evidence_(\d+)\s*:\s*(.*?)\s*:=", body, re.S):
            require(number not in proofs, (number, name, "duplicate local evidence"))
            proofs[number] = (name, proposition)
    sites = []
    goals = re.findall(r"^  goal #(\d+) (\S+\.ebi:\d+:\d+) (\S+) (.+)$", core, re.M)
    require(len(goals) == len(verified), goals)
    for number, loc, owner, text in goals:
        name = verified[number]
        if " in definition " in text:
            require(f" in definition {owner} " in text + " ", (number, text))
            require(number in proofs, (number, loc, "missing local evidence"))
            actual, proposition = proofs.pop(number)
            require(actual == name == totals[owner], (number, actual, name, owner))
        else:
            require(name == f"ebi_goal_{number}", (number, name))
            proposition = bodies[name].partition(":=")[0].partition(":")[2]
        sites.append((number, loc, owner, text, proposition))
    require(not proofs, ("unmatched local evidence", proofs))
    return {owner: bodies[name] for owner, name in totals.items()}, sites


def audit(core, model):
    bodies, sites = proof_sites(core, model)
    require(bodies.keys() == ORIGINAL.keys(), bodies.keys())
    for owner, body in bodies.items():
        if owner.endswith("/2"):
            require(re.search(r"\{\s*struct\s+\w+\s*\}", body), (owner, "missing descent"))
            require(re.search(r"\blength\b", body), (owner, "missing length evidence"))

    seen = defaultdict(Counter)
    lookups = []
    for number, loc, owner, text, proposition in sites:
        formula = source_formula(text)
        seen[owner][formula] += 1
        if formula == "3 < ebi:add(1, 3)":
            lookups.append((loc, re.search(r" value=(\d+)", text).group(1)))
        expected = formula
        if formula.startswith("unreachable "):
            expected = "False"
            # Impossible arms must use the contradiction they establish.
            uses = re.findall(rf"\bevidence_{number}\b", bodies[owner])
            require(len(uses) > 1, (number, loc, "unused contradiction"))
        require(operations(proposition) == operations(expected), (number, loc, formula, proposition))
    require(seen.keys() == ORIGINAL.keys(), seen.keys())
    for owner, expected in ORIGINAL.items():
        require(seen[owner] == Counter(expected), (owner, seen[owner], expected))
    require(len(lookups) == 2 and all(len(set(column)) == 2 for column in zip(*lookups)), lookups)


def verify(ebi, root, module, entry, *, error=False):
    args = [ebi, "verify", f"{module}.ebi", "--prover", "rocq", "--entry", entry,
            "--model", "--dump-core", "--emit-rocq", f"{module}.v"]
    result = subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=240)
    require(result.returncode == int(error) and not any(
        marker in result.stderr for marker in ("Sanitizer", "runtime error:", "internal error",
                                              "terminate called")),
        (module, result.returncode, result.stdout[-500:], result.stderr[-1800:]))
    return result


def reject(ebi, root, module, body, marker, code="E_INDEX_EVIDENCE"):
    source = (f"-module({module}).\n-export([main/0]).\n-total([main/0]).\n"
              + dedent(body).lstrip())
    (root / f"{module}.ebi").write_text(source)
    result = verify(ebi, root, module, "main", error=True)
    offset = source.index(marker)
    line = source.count("\n", 0, offset) + 1
    column = offset - source.rfind("\n", 0, offset)
    require(f"{module}.ebi:{line}:{column}: error: {code}:" in result.stderr,
            (module, line, column, result.stderr))
    # A failed kernel proof can still list pending source goals in the Core dump.
    require(not re.search(r"^(?:\[|\{|-?\d|  rocq verified )", result.stdout, re.M),
            (module, "unexpected value or verification result", result.stdout[:500]))


def check_failures(ebi, root):
    reject(ebi, root, "bad_index", """
        -spec main() -> ebi:nat().
        main() -> vector_steps:fetch([42, 7], 2).
    """, "2).")
    reject(ebi, root, "bad_empty", """
        -total([empty/0]).
        -spec empty() -> ebi:vec(0, ebi:nat()).
        empty() -> [].
        -spec main() -> ebi:nat().
        main() -> vector_steps:fetch(empty(), 0).
    """, "0).")
    reject(ebi, root, "bad_zip", """
        -spec main() -> ebi:vec(2, {ebi:nat(), ebi:nat()}).
        main() -> vector_steps:rows([42, 7], [5]).
    """, "5])")
    reject(ebi, root, "bad_length", """
        -spec main() -> ebi:vec(3, ebi:nat()).
        main() -> vector_steps:join([42], [7]).
    """, "vector_steps:join")
    # Reconstructing the very same vector can preserve all the length
    # equations while failing the structural descent requirement.
    reject(ebi, root, "bad_recursion", """
        -total([join/2]).
        -spec join(ebi:vec(P, T), ebi:vec(Q, T)) -> ebi:vec(ebi:add(P, Q), T).
        join([], Right) -> Right;
        join([First | More], Right) -> join([First | More], Right).
        -spec main() -> ebi:vec(2, ebi:nat()).
        main() -> join([42], [7]).
    """, "join([First | More], Right).", "E_ROCQ_UNSUPPORTED")
    # Here the vector really gets shorter. Its old index can now be out of range.
    reject(ebi, root, "bad_step", """
        -total([fetch/2]).
        -spec fetch(ebi:vec(L, T), ebi:fin(L)) -> T.
        fetch([Item | _], 0) -> Item;
        fetch([_ | More], Position) when Position > 0 -> fetch(More, Position).
        -spec main() -> ebi:nat().
        main() -> fetch([42, 7], 1).
    """, "Position).")


def main(ebi):
    with TemporaryDirectory(prefix="ebi-rocq-vectors-") as folder:
        root = Path(folder)
        for src in SOURCES:
            (root / src.name).write_bytes(src.read_bytes())
        # Share one full rocqchk replay across both libraries and the client.
        core = verify(ebi, root, "vector_shapes", "inspect").stdout
        require(core.splitlines()[:1] == [EXPECTED], core[:500])
        audit(core, (root / "vector_shapes.v").read_text())
        check_failures(ebi, root)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
