"""RI4/R02. Compare executable Rocq tuple models with LLVM."""

import ctypes as c
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import require
from repair.check import evidence


EBI = Path(sys.argv[1]).resolve()
ROCQ = os.environ.get("EBI_ROCQ", "rocq")
CXX = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("EBI_CXX", "c++")

# These comparisons have identical source operands in the total module and
# its ordinary native control. All integers, including signed ones, are exact.
CASES = {
    "empty": ("{} =:= {}", True),
    "wrapped": ("{{}} =:= {}", False),
    "reordered": ("{1, 2, 3} =:= {1, 3, 2}", False),
    "reverse": ("7 == {7}", False),
    "strict": ("{{9}, 2} =/= {9, {2}}", True),
    "loose": ("{2, {}} /= {1 + 1, {}}", False),
    "signed": ("{-1, 0} == {1 - 2, 0}", True),
    "common": ("{widen(5)} =:= {5}", True),
    "discarded": ("{case 8 div 2 of _ -> 1 end} =:= {1}", True),
    "compare": ("{8 div 2, {0+3, 1*4}} =:= {9 rem 5, {plus(2), 7-3}}", True),
}
PROOFS = """\
-spec keep(ebi:nat(N), ebi:fin(N)) -> ebi:nat().
keep(_, I) -> I.
-spec take(ebi:nat(N), ebi:lt(0,N)) -> ebi:nat().
take(I, _) -> I.
-spec both() -> boolean().
both() -> {take(3, ebi:auto()), keep(3, 2)} =:= {{take(3, ebi:auto()), keep(3, 2)}}.
-spec make() -> {non_neg_integer(), {non_neg_integer(), non_neg_integer()}}.
make() -> {1, {2, 3}}.
-spec forwarded() -> boolean().
forwarded() -> make() =:= {1, {2, 3}}.
"""


def source(total):
    exported = ", ".join(f"{name}/0" for name in CASES)
    text = f"-module(aggregate).\n-export([{exported}]).\n"
    if total:
        text += f"-total([{exported}, plus/1, widen/1, keep/2, take/2, both/0, make/0, forwarded/0]).\n"
        text += PROOFS + "-spec plus(ebi:nat(N)) -> ebi:nat(ebi:add(N,1)).\n"
    else:
        text += "-spec plus(non_neg_integer()) -> non_neg_integer().\n"
    text += """plus(I) -> I + 1.
-spec widen(non_neg_integer()) -> integer().
widen(I) -> I.
"""
    for name, (expr, _) in CASES.items():
        text += f"-spec {name}() -> boolean().\n{name}() -> {expr}.\n"
    return text


def run(root, *args, rejected=False):
    p = subprocess.run(args, cwd=root, text=True, capture_output=True, timeout=300)
    require(p.returncode == int(rejected) and "Sanitizer" not in p.stderr
            and "runtime error:" not in p.stderr, (args, p.returncode, p.stderr))
    return p


def models(root):
    (root / "aggregate.ebi").write_text(source(True))
    core = run(root, EBI, "verify", "aggregate.ebi", "--model", "--entry", "compare",
               "--dump-core", "--emit-rocq", "Model.v").stdout
    require(core.splitlines()[0] == "true", core)
    model = (root / "Model.v").read_text()
    evidence(core, model)
    bodies = dict(re.findall(r"^Definition ef_aggregate__(\w+)__0 : bool :=\n(.*?\.)$",
                             model, re.M | re.S))
    require(bodies.keys() == CASES.keys() | {"both", "forwarded"}, bodies.keys())
    for name, body in bodies.items():
        require(re.search(rf"rocq kernel ef_aggregate__{name}__0 .* axioms=\[\]", core), name)
        for term in ("let tuple_left :", "let tuple_right :", "ebi_tuple_eqb", "projT2", "ebi_tuple_fields"):
            require(term in body, (name, term, body))
    order = ("(0 < 2)", "let tuple_left", "ebi_div 8 2", "ebi_add 0 3", "ebi_mul 1 4",
             "(0 < 5)", "(3 <= 7)", "let tuple_right", "ebi_rem 9 5",
             "proj1_sig (ef_aggregate__plus__1 2)", "ebi_index_sub 7 3")
    positions = [bodies["compare"].find(term) for term in order]
    require(min(positions) >= 0 and positions == sorted(positions), bodies["compare"])
    require("ETuple [Z]" in bodies["common"] and "ETuple [nat]" in bodies["common"], bodies["common"])
    require("ef_aggregate__make__0" in bodies["forwarded"], bodies["forwarded"])
    require("ebi_div 8 2" in bodies["discarded"], bodies["discarded"])

    # Two identical calls on either side still have four independent sites.
    recorded = re.findall(r"^  goal #(\d+) .* in definition aggregate:(\w+)/(\d+) value=(\d+)", core, re.M)
    verified = re.findall(r"verified goal #(\d+) by ef_aggregate__(\w+)__(\d+)", core)
    require([(n, f, a) for n, f, a, _ in recorded] == verified, (recorded, verified))
    require(len({v for _, f, _, v in recorded if f == "both"}) == 4, recorded)
    require(sum(f == "compare" for _, f, _ in verified) == 3, verified)
    for premise, call in (("0 < 3", "take__2 3"), ("2 < 3", "keep__2 3 2")):
        proofs = re.findall(rf"let (v_\d+) : \({premise}\)", bodies["both"])
        uses = re.findall(rf"ef_aggregate__{call} (v_\d+)", bodies["both"])
        require(len(set(proofs)) == 2 and proofs == uses, bodies["both"])

    # Ask Rocq to reduce every definition independently, then change just
    # the right-hand fields in one definition. Its result must change.
    for name, (_, expected) in {**CASES, "both": ("", False), "forwarded": ("", True)}.items():
        model += f"\nGoal ef_aggregate__{name}__0 = {str(expected).lower()}. reflexivity. Qed.\n"
    changed = bodies["reordered"].replace("(1, (3, (2, tt)))", "(1, (2, (3, tt)))")
    require(changed != bodies["reordered"], changed)
    model += "\nDefinition permuted : bool :=\n" + changed + "\nGoal permuted = true. reflexivity. Qed.\n"
    (root / "Observe.v").write_text(model)
    run(root, ROCQ, "compile", "-q", "Observe.v")


def native(root):
    (root / "aggregate.ebi").write_text(source(False))
    for level in range(4):
        out = root / f"O{level}"
        run(root, EBI, "build", "aggregate.ebi", f"-O{level}", "-o", out)
        abi = json.loads((out / "aggregate.abi.json").read_text())
        entries = {e["function"]: e for e in abi["entries"] if e["visibility"] == "external"}
        require(entries.keys() == {f"aggregate:{name}/0" for name in CASES}, entries)
        run(root, CXX, "-shared", "-Wl,-z,defs", out / "aggregate.o", "-o", out / "tuples.so")
        library = c.CDLL(str(out / "tuples.so"))
        for name, (_, expected) in CASES.items():
            entry = entries[f"aggregate:{name}/0"]
            require(entry["payload"]["type"] == "true | false" and entry["payload"]["bytes"] == 1
                    and not entry["tagged"] and not entry["parameters"], entry)
            fn = getattr(library, entry["symbol"])
            fn.argtypes, fn.restype = [c.c_void_p], c.c_int32
            slot = (c.c_uint8 * 3)(17, 42, 29)
            status = fn(c.byref(slot, 1))
            require(not status and slot[:] == [17, expected, 29], (name, level, status, slot[:]))


def reject(root):
    for expr, premise, marker, error in (
        ("{take(0, ebi:auto())} =:= {{1, 2}}", "ebi:lt(0,N)", "ebi:auto()", "E_PROOF"),
        ("{{1, 2}} =:= {take(0, ebi:refl())}", "ebi:eq(1,N)", "ebi:refl()", "E_REFL"),
        ("1 =:= {case 1 rem 0 of _ -> 1 end}", "ebi:lt(0,N)", "rem", "E_DIV_ZERO"),
        ("{1.0} =:= {1}", "ebi:lt(0,N)", "{1.0}", "E_ROCQ_UNSUPPORTED"),
    ):
        body = f"entry() -> {expr}."
        (root / "rejected.ebi").write_text(f"""-module(rejected).
-export([entry/0]).
-total([take/2, entry/0]).
-spec take(ebi:nat(N), {premise}) -> ebi:nat().
take(I, _) -> I.
-spec entry() -> boolean().
{body}
""")
        p = run(root, EBI, "build", "rejected.ebi", "--dump-core", "--emit-rocq", "Rejected.v",
                "-o", "bad", rejected=True)
        require(f"rejected.ebi:7:{body.index(marker) + 1}: error: {error}:" in p.stderr, p.stderr)
        require("rocq verified" not in p.stdout and not (root / "bad").exists(), p.stdout)
        if error != "E_ROCQ_UNSUPPORTED":
            require("unverified obligations" in p.stdout and "ebi_tuple_eqb" in
                    (root / "Rejected.v").read_text().split("Definition ef_rejected__entry__0")[1], p.stdout)


with TemporaryDirectory(prefix="ebi-tuples-") as tmp:
    root = Path(tmp)
    reject(root)
    models(root)
    native(root)
