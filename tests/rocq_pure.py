"""RI3 and RI4. Check arithmetic, explicit proofs and natural recursion."""

from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from textwrap import dedent


EBI = Path(sys.argv[1]).resolve()
PROPERTIES = Path(__file__).resolve().parents[1] / "examples" / "properties.ebi"

# Share one checked object between positive cases, including the proof of a
# property of a function declared later and a reversed finite union.
PATHS = """\
-module(paths).
-export([main/0]).
-total([main/0, plus1/1, difference/2, quotient/3, remainder/3, signed/2, keep/3,
        via/3, count/2, observed/0]).
-proof([left/1, mirror/1, both/1, rewritten/1, nested/1, projected/1, member/3, congruent/1]).
-type pred(N) :: ebi:sub(N,1).
-type either(N,M) :: ebi:fin(N) | ebi:fin(M).

-spec left(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
left(_) -> ebi:auto().
-spec mirror(ebi:nat(N)) -> ebi:eq(N,ebi:add(0,N)).
mirror(N) -> ebi:symm(left(N)).
-spec both(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),ebi:add(0,N)).
both(N) -> ebi:trans(left(N),mirror(N)).
-spec rewritten(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
rewritten(N) -> ebi:rewrite(left(N),ebi:refl()).
-spec nested(ebi:nat(N)) -> ebi:eq(pred(pred(ebi:add(N,2))),N).
nested(_) -> ebi:auto().
-spec projected(ebi:nat(N)) -> ebi:eq(ebi:sub(ebi:app(plus1,N),1),N).
projected(_) -> ebi:auto().
-spec plus1(ebi:nat(N)) -> ebi:nat(ebi:add(N,1)).
plus1(N) -> N+1.
-spec congruent(ebi:nat(N)) -> ebi:eq(ebi:app(plus1,ebi:add(0,N)),ebi:app(plus1,N)).
congruent(N) -> ebi:congr(fun plus1/1,left(N)).
-spec count(ebi:nat(),ebi:nat(K)) -> ebi:nat().
count(M,0) -> M;
count(M,K) -> count(M+2,K-1).

-spec signed(ebi:val(I,integer()),ebi:le(0,I)) -> integer().
signed(I,_) -> I.
-spec safe(integer()) -> integer().
safe(I) when I >= 0 -> signed(I,ebi:auto());
safe(_) -> -1.
-spec difference(ebi:nat(),ebi:nat()) -> integer().
difference(A,B) -> A-B.
-spec quotient(ebi:nat(),ebi:nat(Y),ebi:le(1,Y)) -> ebi:nat().
quotient(X,Y,_) -> X div Y.
-spec remainder(ebi:nat(),ebi:nat(Y),ebi:le(1,Y)) -> ebi:nat().
remainder(X,Y,_) -> X rem Y.

-spec keep(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) -> either(M,N).
keep(_,_,I) -> I.
-spec member(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) -> ebi:eq(I,I).
member(_,_,_) -> ebi:refl().
-spec via(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) -> ebi:nat().
via(N,M,I) -> X = keep(N,M,I), member(N,M,X), 42.
-spec ordinary(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) -> ebi:nat().
ordinary(N,M,I) -> member(N,M,keep(N,M,I)),42.
-spec observed() -> ebi:nat(42).
observed() -> properties:main().
-spec main() -> ebi:nat().
main() -> both(1), rewritten(3), nested(2), projected(3), difference(0,1),
          via(1,0,0), congruent(4), observed() + count(0,2) +
          quotient(7,3,ebi:auto()) + remainder(7,3,ebi:auto()).
"""


def verify(root, name, source, error=None, marker=None):
    src = root / (name + ".ebi")
    model = root / (name + ".v")
    src.write_text(source)
    args = [EBI, "verify", src.name, "--prover", "rocq", "--emit-rocq", model.name, "--dump-core"]
    if not error:
        args.append("--model")
    p = subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=240)
    if p.returncode != int(bool(error)) or any(
        tag in p.stderr for tag in ("Sanitizer", "runtime error:", "internal error", "terminate called")
    ):
        raise AssertionError((args, p.returncode, p.stdout[-500:], p.stderr[-1500:]))
    if error:
        offset = source.index(marker)
        line = source.count("\n", 0, offset) + 1
        col = offset - source.rfind("\n", 0, offset)
        expected = f"{src.name}:{line}:{col}: error: {error}:"
        assert expected in p.stderr, (expected, p.stderr)
        assert "verified goal #" not in p.stdout and "verified total " not in p.stdout, p.stdout
        return
    return p.stdout, model.read_text()


def check_paths(root):
    (root / PROPERTIES.name).write_bytes(PROPERTIES.read_bytes())
    core, model = verify(root, "paths", PATHS)
    # The imported example must prove its result is 42. Count descends on
    # its second argument and contributes 4, div and rem contribute 3.
    assert core.splitlines()[0] == "49", core
    for term in (
        "eq_sym (ef_paths__left__1 k_N)",
        "eq_trans (ef_paths__left__1 k_N) (ef_paths__mirror__1 k_N)",
        "rewrite (ef_paths__left__1 k_N); [ exact eq_refl ]",
        "f_equal (fun x => (proj1_sig (ef_paths__plus1__1 x)))",
        "Fixpoint ef_properties__plus__2 (p_1 : nat) (p_2 : nat) {struct p_1}",
        "Fixpoint ef_paths__count__2 (p_1 : nat) (k_K : nat) {struct k_K}",
        "ebi_index_sub (S pred_n) 1",
        "induction k_N",
        "42 = (ef_properties__main__0)",
        "ebi_index_sub (ebi_index_sub (ebi_add k_N 2) 1",
        "ebi_index_sub (proj1_sig (ef_paths__plus1__1 k_N)) 1",
        "Z.sub (Z.of_nat p_1) (Z.of_nat p_2)",
        "ef_paths__signed__2 (k_I : Z)",
        "ebi_div p_1 k_Y",
        "ebi_rem p_1 k_Y",
        r"k_I < k_N \/ k_I < k_M",
        r"r < k_M \/ r < k_N",
        "proj1_sig (ef_paths__keep__3 k_N k_M k_I",
    ):
        assert term in model, (term, model)
    # The same dependent definition can discharge several use sites.
    verified = re.findall(r"verified goal #(\d+) by (\w+)", core)
    recorded = re.findall(r"^  goal #(\d+) ", core, re.MULTILINE)
    assert recorded and [i for i, _ in verified] == recorded, verified
    names = [n for _, n in verified]
    assert names.count("ef_paths__via__3") >= 2, verified
    audited = re.findall(r"rocq kernel (\w+) line=\d+ source=\S+\.ebi:[\d:]+ axioms=\[\]", core)
    for name in set(names):
        assert len(re.findall(rf"^(Definition|Fixpoint) {name} ", model, re.MULTILINE)) == 1, name
        assert audited.count(name) == 1, (name, audited)
    assert "verified total paths:main/0 by ef_paths__main__0" in core, core


def check_signed_model(root):
    source = dedent("""\
        -module(negative).
        -export([main/0]).
        -total([difference/2, main/0, signed/2, embed/1]).
        -spec signed(ebi:val(I,integer()),ebi:le(0,I)) -> integer().
        signed(I,_) -> I.
        -spec embed(ebi:nat(N)) -> integer().
        embed(N) -> signed(N,ebi:auto()).
        -spec difference(ebi:nat(),ebi:nat()) -> integer().
        difference(X,Y) -> embed(X)-signed(Y,ebi:auto()).
        -spec main() -> integer().
        main() -> signed(0,ebi:auto()), difference(5001,5003).
    """)
    core, model = verify(root, "negative", source)
    assert core.splitlines()[0] == "-2", core
    assert "Definition ef_negative__main__0 : Z :=" in model, model
    assert "((Z.of_nat 0) <= (Z.of_nat k_N))%Z" in model, model


def reject(root, name, body, code, marker):
    verify(root, name, f"-module({name}).\n" + dedent(body).strip() + "\n", code, marker)


def check_failures(root):
    # Rewriting yields N=N, yet the explicit second argument must still type-check.
    reject(root, "bad_rewrite", """
        -proof([left/1, bad/1]).
        -spec left(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
        left(_) -> ebi:auto().
        -spec bad(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
        bad(N) -> ebi:rewrite(left(N),0).
    """, "E_PROOF", "ebi:rewrite")
    reject(root, "bad_exact", """
        -proof([bad/1]).
        -spec bad(ebi:nat(N)) -> ebi:eq(N,N).
        bad(_) -> ebi:exact(0).
    """, "E_PROOF", "ebi:exact")
    reject(root, "bad_induction", """
        -proof([bad/1]).
        -spec bad(ebi:nat(N)) -> ebi:eq(ebi:add(N,1),N).
        bad(N) -> ebi:induction(N).
    """, "E_PROOF", "ebi:induction")
    reject(root, "bad_congruence", """
        -total([next/1]).
        -proof([bad/1, left/1]).
        -spec next(ebi:nat()) -> ebi:nat().
        next(N) -> N+1.
        -spec left(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
        left(_) -> ebi:auto().
        -spec bad(ebi:nat(N)) -> ebi:eq(ebi:app(next,ebi:add(0,N)),N).
        bad(N) -> ebi:congr(fun next/1,left(N)).
    """, "E_PROOF", "ebi:congr")
    reject(root, "bad_recursion", """
        -total([loop/1]).
        -spec loop(ebi:nat()) -> ebi:nat().
        loop(0) -> 0;
        loop(N) -> loop(N).
    """, "E_ROCQ_UNSUPPORTED", "loop(N).")
    # Decreasing the wrong parameter or dropping a side condition would
    # change the checked recursive definition.
    reject(root, "wrong_argument", """
        -total([loop/2]).
        -spec loop(ebi:nat(),ebi:nat()) -> ebi:nat().
        loop(0,M) -> M;
        loop(N,M) -> loop(M-1,N).
    """, "E_ROCQ_UNSUPPORTED", "loop(M-1")
    reject(root, "side_condition", """
        -total([down/2]).
        -spec down(ebi:nat(N),ebi:le(1,N)) -> ebi:nat().
        down(0,_) -> 0;
        down(N,H) -> down(N-1,H).
    """, "E_ROCQ_UNSUPPORTED", "down(0")
    reject(root, "signed_no_guard", """
        -total([signed/2]).
        -spec signed(ebi:val(I,integer()),ebi:le(0,I)) -> integer().
        signed(I,_) -> I.
        -spec unsafe(integer()) -> integer().
        unsafe(I) -> signed(I,ebi:auto()).
    """, "E_PROOF", "ebi:auto")
    # A discarded operation still needs its own proof of definedness.
    for name, body, code, site in (
        ("bad_div", "7 div N, 42", "E_DIV_ZERO", "div N"),
        ("bad_rem", "7 rem N, 42", "E_DIV_ZERO", "rem N"),
        ("bad_sub", "0 - N", "E_NAT_SUB", "- N"),
    ):
        reject(root, name, f"""
            -total([bad/1]).
            -spec bad(ebi:nat()) -> ebi:nat().
            bad(N) -> {body}.
        """, code, site)


with TemporaryDirectory(prefix="ebi-rocq-pure-") as tmp:
    check_paths(Path(tmp))
    check_signed_model(Path(tmp))
    check_failures(Path(tmp))
print("PASS RI3/RI4 arithmetic, projected results, explicit proofs and natural recursion")
