#!/usr/bin/env python3
"""R12. Recover ordinary-entry indices before checking fields and erased premises."""

import argparse
from pathlib import Path

from frontend_cases import Suite, artifacts, executable, require, run_scalar
from repair.check import evidence

ROOT = Path(__file__).resolve().parent

INDEXED = """-module(indexed).
-export([zero/1,two/1,shared/2,before/2,later/2,tagged/1,positive/2,step/2,cell/1,
         spellings/2,alternative/2,vector/2,position/2,scoped/2]).
-total([positive/2]).
-inductive([chain/2, slot/1]).
-type chain(N, A) :: ebi:ctor(nil, chain(0, A))
                   | ebi:ctor({link, A, chain(M, A)}, chain(ebi:succ(M), A)).
-type slot(N) :: ebi:ctor({slot,ebi:nat(M),ebi:fin(M)}, slot(M)).
-spec zero(chain(0,u8())) -> ok.
zero(_) -> ok.
-spec two(chain(2,u8())) -> ok.
two(_) -> ok.
-spec shared(chain(N,u8()),chain(N,atom())) -> ok.
shared(_,_) -> ok.
-spec before(ebi:nat(N),chain(N,u8())) -> ok.
before(_,_) -> ok.
-spec later(chain(N,u8()),ebi:nat(N)) -> ok.
later(_,_) -> ok.
-spec tagged({wrapped,chain(N,u8()),ebi:nat(N)}) -> ok.
tagged(_) -> ok.
-spec positive(chain(N,u8()),ebi:le(1,N)) -> ok.
positive(_,_) -> ok.
-spec step(ebi:nat(N),chain(ebi:succ(N),u8())) -> ok.
step(_,_) -> ok.
-spec cell(slot(2)) -> ok.
cell(_) -> ok.
-spec spellings(chain(1,A),chain(1,'A')) -> ok.
spellings(_,_) -> ok.
-spec alternative(ebi:nat(N),{ok,chain(N,u8())} | {error,missing}) -> ok.
alternative(_,_) -> ok.
-spec vector(ebi:vec(N,atom()),chain(N,u8())) -> ok.
vector(_,_) -> ok.
-spec position(ebi:fin(N),chain(N,u8())) -> ok.
position(_,_) -> ok.
-spec scoped(chain(M,u8()),slot(M)) -> ok.
scoped(_,_) -> ok.
"""

CALLBACKS = """-module(callbacks).
-export([direct/1,bound/1,projection/1,through/1,same/2]).
-inductive([chain/2]).
-type chain(N, A) :: ebi:ctor(nil, chain(0, A))
                   | ebi:ctor({link, A, chain(M, A)}, chain(ebi:succ(M), A)).
-spec direct(fun(() -> chain(1,u8()))) -> chain(1,u8()).
direct(F) -> F().
-spec bound(fun(() -> chain(1,u8()))) -> chain(1,u8()).
bound(F) -> X=F(), X.
-spec projection(fun(() -> {item,chain(1,u8())})) -> chain(1,u8()).
projection(F) -> {item,X}=F(), X.
-spec through(fun(() -> chain(1,u8()))) -> chain(1,u8()).
through(F) -> pass(F()).
-spec pass(chain(1,u8())) -> chain(1,u8()).
pass(X) -> X.
-spec same(chain(N,u8()),fun(() -> chain(N,u8()))) -> chain(N,u8()).
same(_,F) -> F().
"""

LATENT = """-module(latent).
-export([use/1]).
-inductive([phantom/1]).
-type phantom(N) :: ebi:ctor(hidden, phantom(M)).
-spec use(phantom(1)) -> ok.
use(_) -> ok.
"""

BOUNDS = """-module(bounds).
-export([before/3, later/3, forward/2, shared/3, step/2]).
-total([before/3, later/3, forward/2]).
-spec before(ebi:nat(N),ebi:fin(N),ebi:le(1,N)) -> ebi:nat().
before(_,I,_) -> I.
-spec later(ebi:le(1,N),ebi:fin(N),ebi:nat(N)) -> ebi:nat().
later(_,I,_) -> I.
-spec forward(ebi:nat(N),ebi:fin(N)) -> ebi:nat().
forward(N,I) -> later(ebi:auto(),I,N).
-spec shared(ebi:nat(M),ebi:fin(M),ebi:nat(M)) -> ebi:nat().
shared(_,I,_) -> I.
-spec step(ebi:fin(ebi:succ(N)),ebi:nat(N)) -> ebi:nat().
step(I,_) -> I.
"""

HOST = """
#include <cassert>
#include <cstdint>
using Nat = unsigned __int128;
extern "C" {
uint32_t ebi_6_bounds_before_2(Nat*, Nat, Nat);
uint32_t ebi_6_bounds_forward_2(Nat*, Nat, Nat);
uint32_t ebi_6_bounds_later_2(Nat*, Nat, Nat);
uint32_t ebi_6_bounds_shared_3(Nat*, Nat, Nat, Nat);
uint32_t ebi_6_bounds_step_2(Nat*, Nat, Nat);
}
template<class F, class... Args>
void check(F fn, bool member, unsigned i, Args... args) {
    Nat slot = 123;
    assert(fn(&slot, Nat(args)...) == (member ? 0 : 2));
    assert(slot == (member ? i : 123));
}
int main() {
    for (unsigned n = 0; n < 5; ++n)
        for (unsigned i = 0; i < 6; ++i) {
            check(ebi_6_bounds_before_2, i < n, i, n, i);
            check(ebi_6_bounds_forward_2, i < n, i, n, i);
            check(ebi_6_bounds_later_2, i < n, i, i, n);
            check(ebi_6_bounds_step_2, i <= n, i, i, n);
            for (unsigned m = 0; m < 5; ++m)
                check(ebi_6_bounds_shared_3, i < n && n == m, i, n, i, m);
        }
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi", type=executable)
    args = parser.parse_args()
    args.suite = "indexed_entries"
    s = Suite(args)
    with s.case("ordinary", "proof erasure and native bounds", ROOT / "llvm_inputs/indexed_abi.ebi"):
        s.input("bounds.ebi", BOUNDS)
        core = s.run(args.ebi, "build", "bounds.ebi", "indexed_abi.ebi", "--dump-core",
                     "--dump-runtime", "--emit-rocq", "generated.v", "-o", "out")
        model = (s.work / "generated.v").read_text()
        evidence(core, model)
        # The equality witness can occur on either side of its live parameter.
        for name, witness in (("at_5fzero", "p_2"), ("zero_5ffirst", "k_N")):
            require(any("(p_2 = k_N)" in line and f"({witness} = 0)" in line
                        for line in model.splitlines()
                        if line.startswith(f"Definition ef_indexed_5fabi__{name}__2 ")), model)
        for name in ("before", "later"):
            require(f"rocq verified total bounds:{name}/3" in core and
                    f"function bounds:{name}/2 (non_neg_integer(), non_neg_integer())" in core, core)
        require("rocq verified total bounds:forward/2" in core and
                "call later -> bounds:later/2" in core, core)
        for entry in ("at_zero/1", "zero_first/1", "positive/1", "positive_first/1",
                      "fixed_ok/0", "fixed_bad/0"):
            require(f"function indexed_abi:{entry} " in core, core)
        run_scalar(s.work, [s.work / "out/bounds.o"], HOST)

    shadowed = LATENT.replace("use/1", "use/2").replace("use(phantom(1))",
                                                      "use(ebi:nat(M),phantom(M))")
    shadowed = shadowed.replace("use(_) ->", "use(_,_) ->")
    # Keep the original family, callback and unrecoverable-index examples
    # isolated so a failure in one translation cannot mask another.
    for name, module, source, loc, alias in [
        ("indexed", "indexed", INDEXED, "8:7", "slot/1"),
        ("private", "latent", LATENT.replace("-export(", "-export_ebi("), "4:7", "phantom/1"),
        ("unrecoverable", "latent", LATENT, "4:7", "phantom/1"),
        ("constructor_scope", "latent", shadowed, "4:7", "phantom/1"),
    ]:
        with s.case(name, "E_ROCQ_UNSUPPORTED"):
            filename = f"{module}.ebi"
            s.input(filename, source)
            error = s.run(args.ebi, "build", filename, "-o", "out", status=1)
            require(f"{filename}:{loc}: error: E_ROCQ_UNSUPPORTED: "
                    f"expected a linear indexed family {alias}" in error, error)
            require(not artifacts(s.work), "unsupported family published native artifacts")

    # The linear family has kernel evidence. Its dependent fields still
    # cannot be validated at a native entry, including inside a callback.
    for module, source, loc, entry in [
        ("callbacks", CALLBACKS, "8:13", "bound/1"),
        ("families", (ROOT.parent / "examples/families.ebi").read_text(), "9:13", "count/1"),
    ]:
        with s.case(module, "E_EXPORT"):
            filename = f"{module}.ebi"
            s.input(filename, source)
            error = s.run(args.ebi, "build", filename, "--emit-rocq", "generated.v",
                          "--dump-core", "-o", "out", status=1)
            require(f"{filename}:{loc}: error: E_EXPORT: LLVM cannot validate dependent fields" in error
                    and f"at {module}:{entry}" in error, error)
            require("rocq verified family " + module + ":chain/2 by ei_" in error, error)
            require(evidence(error, (s.work / "generated.v").read_text()), error)
            require(not artifacts(s.work), "unsupported ABI published native artifacts")
    return s.save()


if __name__ == "__main__":
    raise SystemExit(main())
