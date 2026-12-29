"""RI4. Check finite and indexed family declarations, recursion and constructor evidence."""

import json
import os
from pathlib import Path
import re
import shlex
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


def finite(ebi, root):
    source = HERE / "rocq" / "finite.ebi"
    (root / source.name).write_bytes(source.read_bytes())
    native = sys.argv[2:]
    action = ["build", "-o", "out", "-O3"] if native else ["check"]
    core = subprocess.check_output([ebi, *action, source.name, "--dump-core", "--emit-rocq",
                                    "finite.v"], cwd=root, text=True, timeout=360)
    model = (root / "finite.v").read_text()
    evidence(core, model)
    families = dict(re.findall(r"^  rocq verified family (\S+) by (\w+)$", core, re.M))
    require(families.keys() == {"finite:packet/2", "finite:color/0", "finite:item/1"}, families)
    packet, item, color = [families["finite:" + n] for n in ("packet/2", "item/1", "color/0")]
    definitions = dict(re.findall(r"^Definition (\w+) (.*)$", model, re.M))
    body = definitions[packet]
    tags = [positive(packet + "\0" + form + tag) for form, tag in
            zip("attttt", ("none", "empty", "both", "one", "wrapped", "raw"))]
    require([body.index(t) for t in tags] == sorted(body.index(t) for t in tags), body)
    for expected in ("(T0 : Type) (T1 : Type)", "(prod T1 (prod T0 unit))", f"({item} T0)",
                     f"({color})", "Z.of_nat (List.length items) = 2%Z",
                     "-32768 <= z <= 32767", "0 <= z <= 4294967295",
                     positive("record6:finite6:sample5:count5:value")):
        require(expected in body, (expected, body))
    for sign, infinity in ((0x80000000, 0x7F800000), (0x8000000000000000, 0x7FF0000000000000)):
        for start in (0, sign):
            require(f"{start} <= bits < {start + infinity}" in body, (start, infinity, body))
    for tag in ("red", "green", "blue"):
        require(positive(color + "\0a" + tag) in definitions[color], tag)
    require(not re.search(r"\b(?:Axiom|Admitted|Parameter|admit)\b", model), "open model")
    if native:
        cxx, runtime, sanitize, *link = native
        cells = json.loads((root / "out/finite.abi.json").read_bytes())["cells"]
        require({(c["shape"], c["logical_bytes"]) for c in cells} ==
                {("{()()(14)({()(4)})({()()()})((4d)[2:2](hf))}", 40)}, cells)
        flags = ["-fsanitize=address,undefined"] if sanitize.lower() in {"1", "true", "on"} else []
        subprocess.run([cxx, "-std=c++20", "-I", HERE.parent / "src/runtime", *flags,
                        source.with_suffix(".cpp"), "out/finite.o", runtime, "-pthread",
                        *shlex.split(" ".join(link)), "-o", "host"], cwd=root, check=True, timeout=90)
        subprocess.run([root / "host"], cwd=root, check=True, timeout=30)
    # A finite declaration still requires its prover. Unsupported fields
    # must be rejected even when no client selects their constructor.
    module = source.read_text()
    declarations = re.sub(r"(?m)^-export\(.*\)\.\n", "", module.split("-layout(color", 1)[0])
    for text, expected in [
        (module, "E_ROCQ_TOOL"),
        (declarations.replace("{i16(),f32()}", "fun(() -> u32())"), "E_ROCQ_UNSUPPORTED"),
        ("-module(finite).\n-inductive([tree/1]).\n"
         "-type tree(A) :: {leaf,A} | {branch,tree(A),tree(A)}.\n", "E_ROCQ_UNSUPPORTED"),
    ]:
        (root / source.name).write_text(text)
        p = subprocess.run([ebi, "check", source.name, "--dump-core"], capture_output=True, text=True,
                           cwd=root, env={**os.environ, "EBI_ROCQ": str(root / "absent")}, timeout=60)
        require(p.returncode == 1 and expected in p.stderr and "verified family" not in p.stdout,
                (expected, p.stderr, p.stdout[-300:]))


def main(ebi):
    with TemporaryDirectory(prefix="ebi-rocq-families-") as folder:
        root = Path(folder)
        for source in (EXAMPLE, CASES):
            (root / source.name).write_bytes(source.read_bytes())
        core = verify(ebi, root, "family_cases", entry="many").stdout
        require(core.splitlines()[:1] == ["4"], core[:500])
        audit(core, (root / "family_cases.v").read_text())
        failures(ebi, root)
        finite(ebi, root)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
