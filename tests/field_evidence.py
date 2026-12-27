#!/usr/bin/env python3
"""R12. Check source index obligations on fields and native entry constraints."""

import argparse
from pathlib import Path
import re

from frontend_cases import Suite, artifacts, executable, require, run_scalar
from repair.check import evidence


ROOT = Path(__file__).resolve().parent
# Each marker is the source position of the invalid field, including aliases.
NEGATIVES = {
    "singleton": ("{ebi:fin(N)}", "{@N}"),
    "tagged": ("{ok,ebi:nat(N)}", "{ok,@0}"),
    "alias": ("{ok,ebi:fin(N)}", "P={ok,@N},P"),
    "branch": ("{ok,ebi:fin(N)}", "P=case N of 0->{ok,@N}; _->{ok,N} end,P"),
    "list": ("[ebi:fin(N)]", "[@N]"),
    "list_nat": ("[ebi:nat(N)]", "[@0]"),
    "vector": ("ebi:vec(1,ebi:fin(N))", "[@N]"),
    "val_member": ("ebi:val(N,ebi:fin(N))", "@N"),
    "val_equal": ("ebi:val(N,integer())", "@0"),
    "sigma_member": ("ebi:sigma(ebi:nat(M),ebi:fin(M))", "{N,@N}"),
    "sigma_equal": ("ebi:sigma(ebi:nat(M),ebi:nat(M))", "{N,@0}"),
    "sigma_alias": ("ebi:sigma(ebi:nat(M),ebi:fin(M))", "P={N,@N},P"),
    "tuple_argument": ("integer()", "take(N,{@N})", "{ebi:fin(N)}"),
    "list_argument": ("integer()", "take(N,[@N])", "[ebi:fin(N)]"),
}

FORWARDED = """-module(forwarded).
-export([main/0]).
-total([wrap/1,widen/1,alias_pair/1,bounded/1]).
-spec wrap(ebi:nat(N)) -> ebi:sigma(ebi:nat(K),ebi:fin(K)).
wrap(N) -> {N+1,N}.
-spec widen(ebi:sigma(ebi:nat(L),ebi:fin(L))) -> ebi:sigma(ebi:nat(K),ebi:fin(ebi:add(K,1))).
widen(P) -> P.
-spec alias_pair(ebi:nat(N)) -> ebi:sigma(ebi:nat(K),ebi:fin(ebi:add(K,1))).
alias_pair(N) -> T={N,N},T.
-spec bounded(ebi:sigma(ebi:val(X,ebi:fin(3)),ebi:nat(X))) -> ebi:sigma(ebi:nat(Y),ebi:fin(3)).
bounded(P) -> P.
-spec main() -> term().
main() -> {widen(wrap(4)),alias_pair(6)}.
"""

HOST = """
#include <cassert>
#include <cstdint>
using Nat = unsigned __int128;
using Int = __int128;
extern "C" {
uint32_t ebi_8_fieldlib_same_2(Int*, Nat, Nat);
uint32_t ebi_8_fieldlib_reverse_2(Int*, Nat, Nat);
uint32_t ebi_8_fieldlib_tied_2(Int*, Nat, Nat);
uint32_t ebi_8_fieldlib_only_1(Int*, Nat);
uint32_t ebi_8_fieldlib_chain_1(Int*, Nat);
uint32_t ebi_8_fieldlib_choose_2(Int*, Nat, Nat);
uint32_t ebi_8_fieldlib_conflict_0(Int*);
uint32_t ebi_8_fieldlib_rev_1(Int*, Nat);
}
template<class F, class... Args>
void check(F fn, int expected, Args... args) {
    Int slot = -1;
    assert(fn(&slot, Nat(args)...) == (expected < 0 ? 2 : 0));
    assert(slot == expected);
}
int main() {
    check(ebi_8_fieldlib_conflict_0, -1);
    for (int n = 0; n < 4; ++n) {
        check(ebi_8_fieldlib_only_1, n == 0 ? 0 : -1, n);
        check(ebi_8_fieldlib_chain_1, n >= 1 ? 42 : -1, n);
        check(ebi_8_fieldlib_rev_1, n >= 2 ? 42 : -1, n);
        for (int i = 0; i < 4; ++i) {
            check(ebi_8_fieldlib_choose_2, i < n ? 42 : -1, n, i);
            check(ebi_8_fieldlib_same_2, i == n ? i : -1, n, i);
            check(ebi_8_fieldlib_reverse_2, i == n ? i : -1, n, i);
            check(ebi_8_fieldlib_tied_2, i == n ? i : -1, n, i);
        }
    }
}
"""


def check_model(core, model):
    verified = evidence(core, model)
    require(len(verified) == 14, str(verified))
    seen = []
    for line in core.splitlines():
        goal = re.search(r"^  goal #(\d+) [^ ]+ fieldlib:(\w+)/1 ", line)
        if not goal:
            continue
        number, name = goal.groups()
        theorem = f"ebi_goal_{number}"
        require(verified[number] == theorem, line)
        if "1 = 1" in line:
            require(name == "sized" and f"Definition {theorem} : (1 = 1) :=" in model, line)
            seen.append("length")
        else:
            relation = "k_N = k_N" if "N = N" in line else "k_N < (ebi_add k_N 1)"
            require(f"Definition {theorem} (k_N : nat) : ({relation}) :=" in model, line)
            seen.append(name)
    require(sorted(seen) == ["exact", "exact", "fields", "fields", "length", "lifted", "pair",
                             "sized", "tag", "vialist"], str(seen))
    require(re.search(r"forwarded:widen/1 .*\[(v\d+) < (v\d+)\] \1 < ebi:add\(\2, 1\)", core), core)
    require(re.search(r"forwarded:bounded/1 .*\[(v\d+) < 3\] \1 < 3", core), core)
    require(re.search(r"\(h_\d+ : \((k_v\d+) < (k_v\d+)\)\) : \(\1 < \(ebi_add \2 1\)\)", model),
            model)
    require(re.search(r"\(h_\d+ : \((k_v\d+) < 3\)\) : \(\1 < 3\)", model), model)


def ordinary(source):
    # Keep source locations and field obligations while omitting unsupported
    # total definitions of aggregate values. Scalar totals are retained.
    return re.sub(r"^-total\(\[(?!chain/).*$", "", source, flags=re.M)


def reject(s, name, result, marked, param=None):
    declarations = "-module(rejected).\n"
    if param:
        declarations += (f"-total([take/2]).\n-spec take(ebi:nat(N), {param}) -> integer().\n"
                         "take(_,_) -> 42.\n")
    declarations += f"-total([f/1]).\n-spec f(ebi:nat(N)) -> {result}.\n"
    relation = "N = 0" if "@0" in marked else "N < N"
    reject_at(s, name, declarations, f"f(N) -> {marked}.\n", relation)


def reject_at(s, name, declarations, body, relation):
    site = f"rejected.ebi:{len(declarations.splitlines()) + 1}:{body.index('@') + 1}"
    source = declarations + body.replace("@", "")
    if name not in {"val_member", "val_equal"}:
        with s.case(name + "_total", "E_ROCQ_UNSUPPORTED"):
            s.input("rejected.ebi", source)
            error = s.run(s.args.ebi, "build", "rejected.ebi", "--dump-core", "-o", "out", status=1)
            reason = "expression in a verified definition" if name == "vector" else "value type"
            require("E_ROCQ_UNSUPPORTED: " + reason in error, error)
            require(any(site in line and re.search(relation, line) for line in error.splitlines()
                        if line.startswith("  goal #")), error)
            require(not artifacts(s.work), "unsupported total published artifacts")
        source = ordinary(source)
    with s.case(name, f"{site} E_INDEX_EVIDENCE {relation}"):
        s.input("rejected.ebi", source)
        error = s.run(s.args.ebi, "build", "rejected.ebi", "--dump-core",
                      "--emit-rocq", "generated.v", "-o", "out", status=1)
        require(f"{site}: error: E_INDEX_EVIDENCE" in error, error)
        require(any(site in line and re.search(relation, line) and "in definition" not in line
                    for line in error.splitlines() if line.startswith("  goal #")), error)
        require("unverified obligations" in error and "verified goal #" not in error, error)
        require(not artifacts(s.work), "failed check published artifacts")


def reject_pairs(s):
    for label, inner in (("scalar", "%s"), ("tuple", "{ok,%s}"), ("list", "[%s]"),
                         ("vector", "ebi:vec(1,%s)"), ("call", "%s")):
        given = "ebi:sigma(ebi:nat(A)," + inner % "ebi:fin(ebi:add(A,1))" + ")"
        needed = "ebi:sigma(ebi:nat(B)," + inner % "ebi:fin(B)" + ")"
        declarations = "-module(rejected).\n-total([f/1]).\n"
        if label == "call":
            declarations += f"-total([take/1]).\n-spec take({needed}) -> ok.\ntake(_) -> ok.\n"
            needed = "ok"
        declarations += f"-spec f({given}) -> {needed}.\n"
        body = "f(P) -> take(@P).\n" if label == "call" else "f(P) -> @P.\n"
        reject_at(s, "pair_" + label, declarations, body, r"ebi:add\(v\d+, 1\)")
    reject_at(s, "pair_shadow", """-module(rejected).
-total([f/2]).
-spec f(ebi:nat(N),ebi:sigma(ebi:nat(N),ebi:nat(N))) -> ebi:sigma(ebi:nat(Y),ebi:nat(N)).
""", "f(_,P) -> @P.\n", r"N = v\d+")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi", type=executable)
    args = parser.parse_args()
    args.suite = "field_evidence"
    s = Suite(args)
    fieldlib = (ROOT / "fieldlib.ebi").read_text()
    for name, source, reason in (("fieldlib", fieldlib, "{ebi:fin(N)}"),
                                 ("forwarded", FORWARDED, "ebi:sigma(")):
        with s.case(name + "_total", "E_ROCQ_UNSUPPORTED"):
            s.input(name + ".ebi", source)
            error = s.run(args.ebi, "build", name + ".ebi", "--dump-core", "-o", "out", status=1)
            require("E_ROCQ_UNSUPPORTED: value type " + reason in error, error)
            require(error.count("  goal #") == (10 if name == "fieldlib" else 4), error)
            require(not artifacts(s.work), "unsupported total published artifacts")

    with s.case("fields", "14 verified source goals"):
        s.input("fieldlib.ebi", ordinary(fieldlib))
        s.input("forwarded.ebi", ordinary(FORWARDED))
        common = ["fieldlib.ebi", "forwarded.ebi", "--dump-core", "--emit-rocq", "generated.v"]
        core = s.run(args.ebi, "verify", *common)
        model = (s.work / "generated.v").read_text()
        check_model(core, model)
        other = s.run(args.ebi, "verify", *common, "--no-normalization-cache")
        check_model(other, (s.work / "generated.v").read_text())
        require(model == (s.work / "generated.v").read_text(), "cache changed the model")

    with s.case("native", "live and erased aliases"):
        # Build the scalar export group independently of aggregate results.
        source = ordinary(fieldlib).replace("main/0,", "")
        source = source[:source.index("-spec fields(")] + source[source.index("-spec same("):]
        s.input("fieldlib.ebi", source[:source.index("-spec main(")])
        core = s.run(args.ebi, "build", "fieldlib.ebi", "--dump-core", "--dump-runtime",
                     "--emit-rocq", "generated.v", "-o", "out")
        evidence(core, (s.work / "generated.v").read_text())
        for name in ("chain/1", "choose/2", "conflict/0", "rev/1"):
            require("function fieldlib:" + name + " " in core, core)
        run_scalar(s.work, [s.work / "out/fieldlib.o"], HOST)

    for name, parts in NEGATIVES.items():
        reject(s, name, *parts)
    reject_pairs(s)

    with s.case("unrecoverable", "E_EXPORT"):
        s.input("hidden.ebi", """-module(hidden).
-export([pick/2]).
-total([pick/2]).
-spec pick(ebi:val(I,ebi:index(N)),ebi:fin(N)) -> non_neg_integer().
pick(_, I) -> I.
""")
        error = s.run(args.ebi, "build", "hidden.ebi", "-o", "out", status=1)
        require("hidden.ebi:4:" in error and "E_EXPORT" in error, error)
        require(not artifacts(s.work), "unrecoverable index published artifacts")
    return s.save()


if __name__ == "__main__":
    raise SystemExit(main())
