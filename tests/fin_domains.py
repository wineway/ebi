"""R12 finite unions through aliases, public entries, results and container types."""
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory
import re
import sys
from textwrap import dedent

from frontend_cases import run_scalar
from repair.check import evidence

EBI = Path(sys.argv[1]).resolve()


def invoke(*args, error=None, timeout=90):
    result = run(args, text=True, capture_output=True, cwd=root, timeout=timeout)
    if (result.returncode != int(error is not None) or
            (error and not re.search(rf"[\w.]+\.ebi:\d+:\d+: error: {error}", result.stderr)) or
            re.search(r"internal (compiler )?error|Sanitizer|runtime error:", result.stderr)):
        raise AssertionError(f"{args} expected {error} got {result.returncode}\n"
                             f"{result.stdout[-900:]}\n{result.stderr}")
    return result.stdout


def source(name, text):
    (root / f"{name}.ebi").write_text(f"-module({name}).\n" + dedent(text).strip() + "\n")
    return name + ".ebi"


def check_rejection(text, error="E_INDEX_KIND"):
    previous = {p.name: p.read_bytes() for p in (root / "out").iterdir()}
    invoke(EBI, "build", source("invalid", text), "-o", "out", error=error)
    if previous != {p.name: p.read_bytes() for p in (root / "out").iterdir()}:
        raise AssertionError("invalid domain changed the published batch")


with TemporaryDirectory(prefix="ebi-finite-domains-") as directory:
    root = Path(directory)
    src = source("union_entry", """
        -export([nm/3,mn/3,three/4,main/0]).
        -type either(A,B) :: A | B.
        -type choices(N,M,K) :: either(ebi:fin(N),either(ebi:fin(M),ebi:fin(K))).
        -spec nm(ebi:nat(N), ebi:nat(M), ebi:val(I,either(ebi:fin(N),ebi:fin(M)))) -> integer().
        nm(_,_,I) -> I.
        -spec mn(ebi:nat(N), ebi:nat(M), ebi:val(I,ebi:fin(M) | ebi:fin(N))) -> integer().
        mn(_,_,I) -> I.
        -spec three(ebi:nat(N), ebi:nat(M), ebi:nat(K), ebi:val(I,choices(N,M,K))) -> integer().
        three(_,_,_,I) -> I.
        -proof([sum/4]).
        -spec sum(ebi:nat(N),ebi:nat(M),ebi:nat(K),
                  ebi:val(I,either(either(ebi:fin(N),ebi:fin(M)),ebi:fin(K)))) ->
                  ebi:lt(I,ebi:add(ebi:add(N,M),K)).
        sum(_,_,_,_) -> ebi:auto().
        -spec main() -> integer().
        main() -> sum(0,0,3,2), nm(0,3,2) + mn(2,0,1) + three(0,0,4,3).
    """)
    core = invoke(EBI, "build", src, "-o", "out", "--dump-core", "--emit-rocq", "Entry.v",
                  timeout=300)
    model = (root / "Entry.v").read_text()
    evidence(core, model)
    if ("I < N ∨ I < M ∨ I < K" not in core or
            r"(k_I < k_N \/ k_I < k_M \/ k_I < k_K)" not in model or
            r"(2 < 0 \/ 2 < 0 \/ 2 < 3)" not in model):
        raise AssertionError(core)
    run_scalar(root, [root / "out/union_entry.o"], """
#include <cassert>
#include <cstdint>
using Nat = unsigned __int128;
using Int = __int128;
extern "C" {
uint32_t ebi_11_union_entry_main_0(Int*);
uint32_t ebi_11_union_entry_nm_3(Int*, Nat, Nat, Nat);
uint32_t ebi_11_union_entry_mn_3(Int*, Nat, Nat, Nat);
uint32_t ebi_11_union_entry_three_4(Int*, Nat, Nat, Nat, Nat);
}
template<class F, class... Ns>
void check(F fn, bool member, int i, Ns... bounds) {
    Int slot = -7;
    auto status = fn(&slot, Nat(bounds)..., Nat(i));
    assert(status == (member ? 0 : 2));
    assert(slot == (member ? i : -7));
}
int main() {
    Int sum = -1;
    assert(ebi_11_union_entry_main_0(&sum) == 0 && sum == 6);
    for (int n = 0; n <= 3; ++n)
        for (int m = 0; m <= 3; ++m)
            for (int i = -1; i <= 4; ++i) {
                bool member = i >= 0 && (i < n || i < m);
                check(ebi_11_union_entry_nm_3, member, i, n, m);
                check(ebi_11_union_entry_mn_3, member, i, n, m);
                for (int k = 0; k <= 3; ++k)
                    check(ebi_11_union_entry_three_4, member || (i >= 0 && i < k), i, n, m, k);
            }
}
""")
    # The native signature accepts integers. A float must fail at its Ebi call site.
    check_rejection("""
        -spec mn(ebi:nat(N),ebi:nat(M),ebi:val(I,ebi:fin(M) | ebi:fin(N))) -> integer().
        mn(_,_,I) -> I.
        -spec main() -> integer().
        main() -> mn(1,1,0.0).
    """, "E_INDEX_EVIDENCE")

    aliases = "-type either(A,B) :: A | B.\n"
    bound = "either(ebi:fin(N),ebi:fin(M))"
    # A union result has to inhabit the domain even when both arms are empty.
    check_rejection(aliases + f"""
        -total([f/2]).
        -spec f(ebi:nat(N),ebi:nat(M)) -> {bound}.
        f(_,_) -> 0.
    """, "E_INDEX_EVIDENCE")
    for domain, body in [
        ("{" + bound + "}", "{0}"), ("[" + bound + "]", "[0]"),
        ("ebi:vec(1," + bound + ")", "[0]"), ("#{i := " + bound + "}", "#{i=>0}"),
        ("either(ebi:nat(N),ebi:nat(M))", "0"), ("either(ebi:nat(N),1)", "0"),
        ("either(ebi:index(N),ebi:index(M))", "0"),
    ]:
        for mode in ("", "-total([f/2])."):
            check_rejection(aliases + f"""
                {mode}
                -spec f(ebi:nat(N),ebi:nat(M)) -> {domain}.
                f(_,_) -> {body}.
            """)
    check_rejection("""
        -inductive([box/2]).
        -type box(N,M) :: ebi:ctor({box,ebi:fin(N) | ebi:fin(M)},box(ebi:succ(N),ebi:succ(M))).
        -total([f/2]).
        -spec f(ebi:nat(N),ebi:nat(M)) -> box(ebi:succ(N),ebi:succ(M)).
        f(_,_) -> {box,0}.
    """)
    for op in ("intersect", "except", "difference"):
        check_rejection(aliases + f"""
            -spec f(ebi:nat(N),ebi:nat(M),ebi:{op}({bound},ebi:fin(M))) -> ok.
            f(_,_,_) -> ok.
        """)
        check_rejection(aliases + f"""
            -type narrow(A,B) :: ebi:{op}(A,B).
            -spec f(ebi:nat(N),ebi:nat(M),narrow({bound},ebi:fin(M))) -> ok.
            f(_,_,_) -> ok.
        """)
    plain = source("plain", """
        -spec choose(ebi:intersect(0..9,4..15)) -> ebi:except(0..9,0..3).
        choose(X) -> X.
    """)
    invoke(EBI, "check", plain)
print("R12 nested union aliases, runtime entry checks, results and unsupported domains passed")
