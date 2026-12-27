"""RI4. Check length-indexed pairs and their observations with the Rocq kernel."""

from collections import Counter
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from textwrap import dedent

from frontend_cases import require
from rocq_vectors import operations, proof_sites, verify


HERE = Path(__file__).resolve().parent
SOURCES = (HERE.parent / "examples/sigma.ebi", HERE / "rocq/sigma_cases.ebi")
EXPECTED = ("{{3,[2,3,5]},{0,[]},{1,[17]},{4,[5,3,2,2]},"
            "{2,[{4,{7}},{9,{0}}]},{2,[4,7]},{1,[{2,[[3],[9]]}]},{4,4},{1,4}}")
PAIR = "ebi:sigma(ebi:nat(L), ebi:vec(L, ebi:nat()))"

# Check that the second field's length uses the first binder. Both names
# are local to each pair. The nested pair has a separate scope check.
DEPENDENT = re.compile(
    r"\{\s*(\w+)\s*:\s*nat\s*&\s*\{\s*(\w+)\s*:\s*list\s+[^|{}]+\|"
    r"\s*(?:List\.)?length\s+\2\s*=\s*\1\s*\}\s*\}")
# Each integer records a literal vector length that needs its own proof.
GOALS = {
    "sigma:pack/1": ["length"],
    "sigma:main/0": [3, "witness"],
    "sigma_cases:stamp/1": ["length"],
    "sigma_cases:literal/0": [2],
    "sigma_cases:empty/0": [0],
    "sigma_cases:lengths/1": [],
    "sigma_cases:layered/1": [2, 1, "element", "element"],
    "sigma_cases:inspect/0": [1, 4, 2, 0, 3, "witness", "witness", "witness", "witness"],
}


def audit(core, model):
    bodies, sites = proof_sites(core, model)
    require(bodies.keys() == GOALS.keys(), bodies.keys())
    for owner, body in bodies.items():
        header, _, term = body.partition(":=")
        count = {"sigma_cases:empty/0": 0, "sigma_cases:layered/1": 0,
                 "sigma_cases:inspect/0": 6}.get(owner, 1)
        require(len(DEPENDENT.findall(header)) == count, (owner, header))
        if owner in ("sigma_cases:layered/1", "sigma_cases:inspect/0"):
            binders = re.findall(r"\{(\w+) : nat &", header)
            lengths = re.findall(r"List.length \w+ = (\w+)", header)
            require(len(binders) == count + 2, (owner, header))
            outer, inner = binders[-2:]
            require(outer != inner and lengths[-3:] == [outer, inner, outer], (owner, header))
            if owner == "sigma_cases:layered/1":
                require(term.count("existT") == 2, (owner, term))
        if owner in ("sigma:pack/1", "sigma_cases:stamp/1", "sigma_cases:literal/0"):
            require("existT" in term, (owner, "missing dependent constructor"))

    seen = {owner: Counter() for owner in GOALS}
    elements = set()
    for number, loc, owner, text, proposition in sites:
        if "ebi:length" in text:
            # The typed source refers to the same vector in its premise
            # and in the length operation, with its original size index.
            relation = (r"\((v\d+) : (ebi:vec\((\w+), \w+\))\) "
                        r"ebi:length\(ebi:val\(\1, \2\)\) = \3 in definition")
            require(re.search(relation, text), (number, loc, text))
            require(re.search(r"\blength\b.+\s*=\s*\w+", proposition, re.S),
                    (number, loc, proposition))
            seen[owner]["length"] += 1
        elif " in definition " in text:
            literal = re.match(r"(\d+) = \1 in definition", text)
            require(literal, (number, loc, text))
            n = literal[1]
            require(operations(proposition) == [n, "=", n], (number, loc, proposition))
            seen[owner][int(n)] += 1
        elif owner == "sigma_cases:layered/1":
            require(re.fullmatch(r"1 = 1 value=\d+", text), (number, loc, text))
            require(operations(proposition) == ["1", "=", "1"], (number, loc, proposition))
            elements.add(loc)
            seen[owner]["element"] += 1
        else:
            # A forwarded pair opens one witness for both its fields.
            require(re.match(r"\((v\d+) : non_neg_integer\(\)\) \1 = \1 value=", text),
                    (number, loc, text))
            require(re.search(r"\b([A-Za-z_]\w*)\s*=\s*\1\b", proposition),
                    (number, loc, proposition))
            seen[owner]["witness"] += 1
    for owner, expected in GOALS.items():
        require(seen[owner] == Counter(expected), (owner, seen[owner], expected))
    require(len(elements) == 2, elements)


def reject(ebi, root, name, term, marker, reason="E_INDEX_EVIDENCE:", extra="", result=PAIR):
    # These must already fail during check, before any model is requested.
    src = root / f"{name}.ebi"
    source = (f"-module({name}).\n-export([main/0]).\n-total([main/0]).\n"
              f"{extra}-spec main() -> {result}.\nmain() -> {term}.\n")
    src.write_text(source)
    p = subprocess.run([ebi, "check", src.name, "--dump-core"], cwd=root,
                       capture_output=True, text=True, timeout=240)
    offset = source.index(marker)
    line = source.count("\n", 0, offset) + 1
    column = offset - source.rfind("\n", 0, offset)
    loc = f"{src.name}:{line}:{column}"
    require(p.returncode == 1 and f"{loc}: error: {reason}" in p.stderr
            and "Sanitizer" not in p.stderr and "runtime error:" not in p.stderr,
            (source, loc, p.returncode, p.stderr[-1500:]))
    require("rocq verified" not in p.stdout, p.stdout)
    if reason == "E_INDEX_EVIDENCE:":
        require(f" {loc} {name}:" in p.stdout, (loc, p.stdout))


def check_failures(ebi, root):
    reject(ebi, root, "negative_length", "{-1, []}", "1, []", "type mismatch")
    reject(ebi, root, "below_minimum", "{0, []}", "0, []", "type mismatch",
           result="ebi:sigma(ebi:val(L, 1..4), ebi:vec(L, ebi:nat()))")
    reject(ebi, root, "too_short", "{2, [42]}", "42]")
    reject(ebi, root, "too_long", "{0, [42]}", "42]")
    # This concrete call has equal sizes. The generic body must still be
    # checked for independent M and N, even if no client exposes the error.
    reject(ebi, root, "crossed", "mix([9], [4])", "Right}.", extra=dedent("""\
        -total([mix/2]).
        -spec mix(ebi:vec(N, T), ebi:vec(M, T)) -> ebi:sigma(ebi:nat(L), ebi:vec(L, T)).
        mix(Left, Right) -> {length(Left), Right}.
    """))


def main(ebi):
    with TemporaryDirectory(prefix="ebi-rocq-sigma-") as folder:
        root = Path(folder)
        for src in SOURCES:
            (root / src.name).write_bytes(src.read_bytes())
        core = verify(ebi, root, "sigma_cases", "inspect").stdout
        require(core.splitlines()[:1] == [EXPECTED], core[:500])
        audit(core, (root / "sigma_cases.v").read_text())
        check_failures(ebi, root)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
