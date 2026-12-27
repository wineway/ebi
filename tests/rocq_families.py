"""RI4. Check indexed family declarations, recursion and constructor evidence."""

from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import require
from repair.check import evidence


HERE = Path(__file__).resolve().parent
EXAMPLE = HERE.parent / "examples/families.ebi"
CASES = HERE / "rocq/family_cases.ebi"
FAMILIES = {
    "families:chain/2": ("nil", "link", "families.ebi:5:7"),
    "family_cases:strand/2": ("stop", "next", "family_cases.ebi:4:7"),
}
FOLDS = {
    "families:count/1": ("families:chain/2", "ebi_add 1 (proj1_sig answer)"),
    "family_cases:measure/1": ("family_cases:strand/2", "ebi_add (proj1_sig answer) 1"),
}
CLIENTS = {
    "families:main/0": ("families:count/1", [7, 9]),
    "family_cases:cross/0": ("families:count/1", [2]),
    "family_cases:empty/0": ("family_cases:measure/1", []),
    "family_cases:one/0": ("family_cases:measure/1", [-37]),
    "family_cases:many/0": ("family_cases:measure/1", [0, -5, 107, 8]),
    "family_cases:symbols/0": ("family_cases:measure/1", ["orange", "plum"]),
}


def verify(ebi, root, name, *, entry="main", error=False):
    result = subprocess.run(
        [ebi, "verify", f"{name}.ebi", "--entry", entry, "--prover", "rocq",
         "--model", "--dump-core", "--emit-rocq", f"{name}.v"],
        cwd=root, capture_output=True, text=True, timeout=360)
    require(result.returncode == int(error) and not any(
        marker in result.stderr for marker in
        ("Sanitizer", "runtime error:", "internal error", "terminate called")),
        (name, result.returncode, result.stdout[-500:], result.stderr[-1800:]))
    return result


def positive(text):
    return str(int.from_bytes(b"\x01" + text.encode(), "big")) + "%positive"


def audit(core, model):
    verified = evidence(core, model)
    families = dict(re.findall(r"^  rocq verified family (\S+) by (\w+)$", core, re.M))
    totals = dict(re.findall(r"^  rocq verified total (\S+) by (\w+)$", core, re.M))
    require(families.keys() == FAMILIES.keys(), families)
    require(totals.keys() == FOLDS.keys() | CLIENTS.keys(), totals)
    require(not re.search(r"\b(?:Axiom|Admitted|Parameter|admit)\b", model), "open model")
    bodies = dict(re.findall(r"^Definition (\w+) (.*?)(?=^Definition |\Z)", model, re.M | re.S))
    tags = {}
    for family, (empty, step, source) in FAMILIES.items():
        name = families[family]
        require(re.search(rf"^  rocq kernel {name} line=\d+ source=\S*{re.escape(source)} ",
                          core, re.M), (family, source))
        zero, more = tags[family] = [positive(name + "\0" + tag) for tag in (empty, step)]
        body = bodies[name]
        for expected in ("List.length (snd p) = n", "fst p = (match snd p with",
                         f"| nil => {zero}", f"| cons _ _ => {more}"):
            require(expected in body, (family, expected, body))

    for owner, (family, operation) in FOLDS.items():
        body = bodies[totals[owner]]
        for expected in (families[family], "{struct items}", "visit tail (ebi_index_sub k 1",
                         "visit (snd (proj1_sig input))", "(k = 0)", f"(k = ({operation}))"):
            require(expected in body, (owner, expected, body))

    for owner, (fold, payloads) in CLIENTS.items():
        body = bodies[totals[owner]]
        family = FOLDS[fold][0]
        zero, more = tags[family]
        require(body.count(families[family]) == len(payloads) + 1, body)
        require(f"r = {len(payloads)}}} := {totals[fold]} " in body, body)
        require(re.findall(r"exist _ \((\d+%positive), ", body) ==
                [zero] + [more] * len(payloads), body)
        signed = any(isinstance(p, int) and p < 0 for p in payloads)
        actual = re.findall(r"\(cons (\S+) \(snd \(proj1_sig cell_", body)
        values = [positive(p) if isinstance(p, str) else f"({p})%Z" if signed else str(p)
                  for p in reversed(payloads)]
        require(actual == values, (owner, actual, values))

    # A separate closed theorem records every constructor tail, including
    # repeated equalities in different clients. Function results use local proofs.
    tails = {}
    for owner, (fold, values) in CLIENTS.items():
        tails[owner] = {}
        source = term = "0"
        for _ in values:
            tails[owner][f"{source} = {source}"] = f"({term} = {term})"
            if fold == "families:count/1":
                source, term = f"ebi:succ({source})", f"(S {term})"
            else:
                source, term = f"ebi:add({source}, 1)", f"(ebi_add {term} 1)"
    linked = {owner: int(owner != "families:main/0") for owner in CLIENTS}
    linked.update({owner: 2 for owner in FOLDS})
    for number, owner, text in re.findall(r"^  goal #(\d+) \S+ (\S+) (.*)$", core, re.M):
        name = verified[number]
        if " in definition " in text:
            linked[owner] -= 1
            require(name == totals[owner], (owner, name))
            require(f"let evidence_{number} :" in bodies[name] and
                    f"(eq_sym evidence_{number})" in bodies[name], (owner, number))
        else:
            formula, value = text.rsplit(" value=", 1)
            term = tails[owner].pop(formula)
            require(name == f"ebi_goal_{number}" and
                    bodies[name].startswith(f": {term} :=") and
                    f"(proj2_sig cell_{value})" in bodies[totals[owner]], (owner, number))
    require(not any(tails.values()) and not any(linked.values()), (tails, linked))


def failures(ebi, root):
    source = EXAMPLE.read_text()

    def reject(name, body, location, code="E_ROCQ_UNSUPPORTED"):
        body = body.replace("-module(families)", f"-module({name})")
        (root / f"{name}.ebi").write_text(body)
        result = verify(ebi, root, name, error=True)
        require(f"{name}.ebi:{location}: error: {code}:" in result.stderr, result.stderr)
        require(not re.search(r"^(?:-?\d|  rocq verified )", result.stdout, re.M),
                (name, result.stdout[:500]))

    reject("bad_zero", source.replace("-> 0;", "-> 1;"), "10:15", "E_INDEX_EVIDENCE")
    reject("bad_step", source.replace("1 + count", "2 + count"), "11:27", "E_INDEX_EVIDENCE")
    reject("bad_index", source.replace("ebi:nat().", "ebi:nat(3)."), "14:11", "E_INDEX_EVIDENCE")
    reject("bad_tail", source.replace("_, Xs", "X, Xs").replace(
        "count(Xs).", "count({link, X, Xs})."), "11:29")
    reject("bad_tag", source.replace("{link, 9, nil}", "{other, 9, nil}"), "14:27",
           "type mismatch in bad_tag:main/0")
    reject("bad_payload", source.replace("7, {link", "apple, {link"), "14:38")

    # These programs return a constant. They must still establish the entire
    # declaration, even when no total function consumes the family.
    prefix = source.split("-total", 1)[0].replace("count/1, ", "")
    unused = prefix + "-total([main/0]).\n-spec main() -> ebi:nat().\nmain() -> 7.\n"
    reject("bad_origin", unused.replace("nil, chain(0", "nil, chain(1"), "5:31")
    reject("bad_prior", unused.replace("ebi:succ(M)", "ebi:add(M, 2)"), "6:31")
    reject("bad_carrier", unused.replace("link, A, chain", "link, atom(), chain"), "6:31")
    reject("bad_order", unused.replace("A, chain(M, A)", "chain(M, A), A"), "6:31")
    reject("bad_tree", unused.replace("link, A, chain", "link, A, chain(M, A), chain"), "6:31")
    reject("bad_module", unused.replace("link, A, chain", "link, A, families:chain"), "6:31")
    reject("bad_extra", unused.replace("chain(0, A))",
        "chain(0, A)) | ebi:ctor(other, chain(0, A))"), "5:7")


def main(ebi):
    with TemporaryDirectory(prefix="ebi-rocq-families-") as folder:
        root = Path(folder)
        for source in (EXAMPLE, CASES):
            (root / source.name).write_bytes(source.read_bytes())
        core = verify(ebi, root, "family_cases", entry="many").stdout
        require(core.splitlines()[:1] == ["4"], core[:500])
        audit(core, (root / "family_cases.v").read_text())
        failures(ebi, root)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
