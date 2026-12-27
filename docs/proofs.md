# Checking Rocq evidence and proof erasure

In [arithmetic.ebi](../examples/arithmetic.ebi), `plus_zero/1` proves that `N + 0 = N` for every natural number `N`. The `main/0` function calls it and returns `42`. Follow the [toolchain and build instructions](rocq.md) to set up the `rocq` configuration, then run these commands from the repository root.

```sh
EBI="$PWD/build/ri-pure/ebi"
"$EBI" verify examples/arithmetic.ebi --model --dump-core --dump-runtime \
    --emit-rocq build/Arithmetic.v
"$EBI" build examples/arithmetic.ebi -o build/arithmetic
```

The first command should print `42` on the first line. Rocq computes this value by evaluating the verified definition. Search `build/Arithmetic.v` for `ef_arithmetic__plus_5fzero__1` to see the original proposition `(ebi_add k_N 0) = k_N` and its proof term `eq_refl`. In the `runtime-core` section, `main/0` still returns the number. Erasure has removed the call that served only to supply a proof. The second command uses LLVM to generate `build/arithmetic/arithmetic.o` and `arithmetic.abi.json`. To run the object, link it with a compatible native host.

## Reading the evidence

| Output | What to check |
| --- | --- |
| `goal #` | The original goal, variable types, premises, and IDs of obligations it depends on. For runtime values, `value`, `binding`, and `fact` identify the use site and the source of each fact. |
| `rocq kernel` | `line` identifies the declaration in the model and `source` points back to the Ebi code. Every entry must have `axioms=[]`. |
| `rocq verified goal #` | The standalone declaration or function definition that establishes the original goal with this ID. |
| `rocq verified total` | The checked definition corresponding to `-check({f/1,[total]}).` or `-total([f/1]).` |
| `rocq verified memory` | The selected [Iris contract](rocq.md), source operation, and value and resource IDs. Check `memory obligation` and `memory scope` for the exact proposition and its scope. |
| `runtime-core` | Arity, call targets, types, branches, evaluation order, and closure captures after erasure. The markers `tail`, `throw`, `suspend`, and `full` identify tail calls, possible exceptions, possible suspension, and full expressions, respectively. |

The [evidence checker](../src/verification.cpp) requires consecutive source obligation IDs. An obligation may depend only on earlier obligations. Each checked definition, goal, and requested memory contract must map to the correct declaration. Missing, misplaced, or extra declarations and nonempty axiom lists all block verification. The exported model contains the arithmetic definitions, the checked program, and the selected memory model. The [independent audit module](rocq.md#audit) runs `Print Assumptions` for each declaration.

## Checking unions and original expressions

The third parameter of the [union example](../tests/verification/cases/sum_nm.ebi) has type `ebi:val(I, ebi:fin(N) | ebi:fin(M))`. Its Core `goal #` should have a single membership premise, `I < N ∨ I < M`. The Rocq definition preserves `k_I < k_N \/ k_I < k_M`, which suffices to prove `I < N + M`. At the [call site](../tests/verification/cases/member_nm_total_010.ebi), `member(0,1,0)` must establish `0 < 0 ∨ 0 < 1`. Only the right branch holds. The same inputs show why [using only the first bound](../tests/verification/cases/n_first.ebi) fails.

The [arithmetic definitions](../src/rocq/Arithmetic.v) reduce natural number addition on the second argument. `ebi:refl()` checks definitional equality, so it proves `N + 0 = N`. For `0 + N = N`, reflexivity fails because the definition cannot reduce until it knows whether `N` is zero or a successor. `ebi:auto()` can prove the proposition using an existing addition lemma. The compiler may simplify expressions during type inference. The proposition it sends to Rocq must preserve the original operands and their order.

Use `--no-normalization-cache` to recompute dependent types on each use. The `normalization-cache` section of `--dump-core` shows hit and miss counts. The [54 regression cases](../tests/verification/README.md) check the original propositions, model contents, diagnostic locations, and evidence of successful verification with the cache both enabled and disabled.

### Container fields and the scope of translation

For an ordinary function returning `ebi:vec(1,ebi:fin(N))`, the definition `f(N) -> [N].` generates two obligations, `1 = 1` for the length and `N < N` for the element. The length is correct, but the element is out of bounds. Changing the upper bound to `ebi:add(N,1)` gives the element goal `N < N + 1`. Likewise, `ebi:val(N,T)` requires separate proofs that the value equals `N` and belongs to `T`. When forwarding a dependent pair, the index bound by its first field is in scope only within that pair. A second field satisfying `I < N` also satisfies `I < N + 1`. The converse fails at `I = N`.

The [field tests](../tests/field_evidence.py) check numeric obligations in ordinary functions separately from complete total definitions. [Vector recursion](../examples/vectors.ebi), [dependent pairs](../examples/sigma.ebi) and [linear indexed families](../examples/families.ebi) each have an executable Rocq translation. A total definition requires a representation of every parameter, branch and result. An unsupported dependent type or missing witness still blocks verification. See [the model guide](rocq.md#model-examples).

## Evaluation and entry points after erasure

Ordinary functions can pass `ebi:auto()` or `ebi:refl()` to an explicit proposition parameter of a verifiable function. The compiler constructs evidence by substituting the actual arguments and using the guards in scope. Erasure removes the proof itself. Argument computations that affect execution still run in their original order. For example, `witness(pop()), pop()` must receive two messages. If the sender sends `zero` followed by `one`, the second receive must return `one`. The [native regression test](../tests/rocq_erasure.py) checks both Core and the actual receive order with preemption enabled and disabled. The `pure` property alone still permits exceptions and nontermination.

Ordinary LLVM integer entry points reconstruct indices from the remaining arguments and check the erased conditions. For example, [at_zero/2](../tests/llvm_inputs/indexed_abi.ebi) has source parameters `ebi:nat(N), ebi:val(N,ebi:index(0))`. The second argument must equal both the first argument and zero. Only the first number remains after erasure. Passing `0` succeeds. Passing `1` returns status `2` and leaves the result slot unchanged. The entry point must reject conflicting fixed indices even if erasure removes every numeric argument. The [entry point tests](../tests/indexed_entries.py) and [native host](../tests/llvm_indices.cpp) check argument order, upper bounds, equalities, and failure results.

## Troubleshooting verification failures

| Diagnostic | What to check first |
|---|---|
| `E_REFL` | Do both sides of an explicit reflexivity proof reduce to the same term by definition alone? |
| `E_INDEX_EVIDENCE` | Does the call or return value meet the full index condition, including membership in at least one branch of a union? |
| `E_INDEX_KIND` | Can the model represent the full domain of the index and the dependent union? |
| `E_NAT_SUB` | Do the original assumptions for `ebi:sub(A,B)` prove `B ≤ A`? The generated `ebi_index_sub` carries this evidence explicitly. |
| `E_DIV_ZERO` | Is there proof that the divisor of a natural number `div` or `rem` operation is positive? This check applies even when the result is discarded. |
| `E_PROOF` | Can the supplied evidence or automatic tactic establish the proposition? For `ebi:rewrite(P,Q)`, both the rewrite and the subsequent proof must succeed. |
| `E_PROOF_RUNTIME` | Does the program use a proof subject to erasure to choose a branch or compute a runtime result? |
| `E_ROCQ_UNSUPPORTED` | Does the source definition exceed the scope of the current translation? This diagnostic says nothing about the truth of the proposition. |

If Rocq rejects a generated proposition, use `verify --dump-core --emit-rocq Model.v` to compare the unverified goals with their declarations. If the frontend rejects the input before model generation, there may be no model file. See [Verification and publication](rocq.md#audit) for how to retain failure diagnostics and the last successful objects.

With the build configuration used on this page, you can rerun just the regression tests for original obligations, fields, integer entry points, and erasure.

```sh
ctest --preset rocq -R '^(proof_evidence|obligations|field_evidence|indexed_entries|rocq_erasure)$'
```
