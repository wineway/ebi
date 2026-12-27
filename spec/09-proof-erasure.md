# 09 Original propositions, proof checking, and erasure

[Specification](README.md) · [Previous — Dependent types](08-dependent-types.md) · [Next — Library interfaces](10-library.md)

This chapter draws on `approved-plan.md`, section 2 (lines 181–210), section 4 (lines 1015–1032, 1064–1071, 1151, 1200–1252, 1324–1327), section 5 (lines 1404–1406), and section 6 (lines 1731–1748). V2.1 checks original propositions and basic erasure. V2.4 adds normalization with proof evidence, interface laws, and more complex induction. V2.5 checks the runtime representation after erasure, LLVM IR, and object files.

<a id="rocq-iris"></a>

## Scope of Rocq verification

Rocq is Ebi's only prover. `check`, `verify`, and `build` use the same verification unit. It contains the definitions to check, the [original obligations](#proof-evidence), program locations, and target parameters. The compiler invokes proof tools only when it must verify a definition or proposition, export or evaluate a model on request, or check a required memory guarantee. Ordinary modules still undergo type, effect, ownership, and region checks.

| Request | What the compiler verifies |
|---|---|
| Pure obligations from `-proof`, `-total`, dependent constraints, and ordinary calls | Rocq checks the definitions, propositions, and their premises without requiring Iris |
| `verify --model` | After verification succeeds, evaluate the model at the selected entry point. See [model requirements](#model) |
| `--verify-memory FILE` | Also use Iris to check [memory operations, resource state, and cleanup](#memory-proof). The contract still requires verification even when there are no pure obligations |
| `--emit-rocq FILE.v` | Save the Gallina model according to the [output and publication rules](11-runtime-interop.md#proof-interface). The file's existence alone supplies no evidence that verification succeeded |

The implementation plan distinguishes the current subset from later verification work on total functions, induction, interfaces, and memory. The current pure model covers arithmetic on natural numbers and integers, some structural recursion, and some matches on known constructors and conditions. When the compiler cannot translate a type, definition, or proof operation faithfully, it must reject it explicitly and retain the original location. Unchecked axioms, default values, and empty reports cannot substitute for evidence. Missing tools, version mismatches, and failed checks invalidate every request that depends on that evidence. See the tests for [original obligations](../tests/obligations.py), [Rocq](../tests/rocq_pure.py), and [Iris](../tests/rocq_storage.py).

## Explicit proofs

```erlang
-proof([plus_zero/1]).
-spec plus_zero(ebi:nat(N)) -> ebi:eq(ebi:add(N, 0), N).
plus_zero(_) -> ebi:refl().
```

This definition requires a proof of **N + 0 = N** for every natural number N. The `-proof` attribute marks a proof function. It requires a `-spec` and excludes the `total` and `native` requirements. The form `ebi:eq` expresses an equality proposition. The request `ebi:refl()` asks the kernel to check only definitional equality under Ebi's rules. The compiler must never silently switch to a stronger tactic. The request `ebi:auto()` asks for an automated proof. The system may use definitional equality, induction, rewriting, and linear integer arithmetic. If automation fails, a valid explicit proof is required.

The corresponding Gallina fragment demonstrates both approaches using `ebi_add` and the proved lemma `ebi_add_eq` from the [arithmetic model](../src/rocq/Arithmetic.v).

```coq
Definition plus_zero (n : nat) : ebi_add n 0 = n := eq_refl.

Lemma zero_plus (n : nat) : ebi_add 0 n = n.
Proof. rewrite ebi_add_eq. reflexivity. Qed.
```

Natural number addition recurses on its second argument. The expression `n + 0` reduces to n by definition. For unknown n, `0 + n` requires an additional lemma. Even if type inference simplifies both expressions to n, the original proposition sent to the kernel must preserve the order of the operands.

In Gallina, the reduction rules for addition are `ebi_add n 0 = n` and `ebi_add n (S k) = S (ebi_add n k)`. The rules for multiplication are `ebi_mul n 0 = 0` and `ebi_mul n (S k) = ebi_add (ebi_mul n k) n`. Consequently, `N * 1` reduces to `0 + N`. For unknown N, definitional reduction cannot take it any further to N. A library definition with a different reduction order cannot be used directly. Reflexivity submits only a term witnessing definitional equality. Automated proofs may use proved lemmas to rewrite expressions in terms of library operations before applying arithmetic reasoning. Transparent definitions, pattern matching, projection, and substitution must also follow the original reduction rules.

| Original proposition | Request | Result |
|---|---|---|
| `N + 0 = N` | `ebi:refl()` | Accept |
| `0 + N = N` | `ebi:refl()` | Reject with `E_REFL` |
| `N * 1 = N` | `ebi:refl()` | Reject with `E_REFL` |
| `0 + N = N` | `ebi:auto()` or a valid lemma | Can succeed |
| `N + 1 = N` | `ebi:auto()`, an invalid rewrite, or an incomplete proof | Reject. A cached simplification cannot justify acceptance |
| Validity of `ebi:sub(0,N)`, given only that N is a natural number | Missing `N ≤ 0` | Reject with `E_NAT_SUB` |

<a id="proof-evidence"></a>

## From original expressions to usable facts

1. **Record the original obligations.** Before the first simplification or early return based on equality, save the original expression, declaration bindings, quantifiers, variable types, scope, source location, path assumptions, and dependencies. Explicit theorems and generated conditions on subscripts, arithmetic, and layout must all be traceable. Record separate obligations for indices, natural number subtraction preconditions, propositions, coverage, reflexivity, and memory. The verification unit must also fix the definition bodies, value and resource identities, cleanup plans, and target parameters.
2. **Compute normal forms separately.** Type inference, comparison, and generic matching may use a cache. The cache distinguishes original expressions, binding environments, types, active assumptions, and any relevant target parameters. Reassess the result after substitution, shadowing, or a change of branch. A cache hit alone proves nothing.
3. **Prove each goal under its original premises.** The Rocq model must show the original goal and assumptions. Check the proof term, the kernel's result, completeness, and axiom dependencies separately. Reject `Admitted`, unfinished proofs, user-supplied axioms, and unapproved computational axioms. Explicit proofs, automated proofs, and rewrites are subject to the same checks.
4. **Check how each fact is used.** Only after establishing the premises may the compiler exclude paths, confirm specializations, remove checks, or determine the corresponding cleanup responsibilities. Retain paths with outstanding proof obligations and unresolved resource conflicts. The compiler must neither delete edges prematurely nor classify unresolved conflicts as unconditional errors. Discharge any new obligations that arise during rechecking. Never put a failed conclusion in a cache of successful results.
5. **Report failures.** Identify the source expression, original goal, and relevant simplification steps. If verification of a dependency fails, refuse to publish the entire batch of artifacts. Treat timeouts, abnormal tool exits, missing required reports, and unparseable reports as verification failures.

The compiler must map each original obligation ID uniquely to a proof location in a theorem or definition, including the relevant parameters, result indices, and branches. One definition can carry several obligations. Reject duplicate registrations, missing evidence, mismatched bindings or programs, added assumptions, and replacement of the goal with `True`. Verify prerequisites in dependency order, then recheck coverage, borrowing, and cleanup. Only verified groups of recursive definitions may have the corresponding recursive dependencies. A result derived after deleting an edge cannot justify the claim that the edge was unreachable.

The compiler also generates a Rocq module that checks named proof terms against the types expected by the verification unit. For executable transparent definitions, it must check the bodies as well. Equal return types alone do not make implementations interchangeable. Generate complete `.vo` files in an isolated directory with fixed versions and library paths. Use `rocqchk` to recheck the audit module and its dependencies. Check `Print Assumptions` and the recheck report item by item. Theorems in the first release must be independent of any additional global axioms. Reject unbound parameters, bypasses of recursion or positivity checks, skipped proofs, and unchecked dependencies. Accept only artifacts verified in this run. The kernel checks the translated proposition. Use [assertions about the original expressions](../tests/obligations.py) and [mutation tests](../tests/proof_evidence.cpp) to check the fidelity of the translation.

In V2.4 the prover may solve a simplified goal first if it can supply kernel-checkable evidence that recovers the original goal. Given `h : P <-> Q` and `hq : Q`, the term `proj2 h hq` proves `P`. Expression rewrites must supply the equalities and their premises. A chain of rewrites must ultimately prove P. If evidence construction fails, retry the original goal and reject it if it remains unproved.

A caller using natural number index subtraction must supply a proof of `m ≤ n` before computing `n - m`. The truncated result cannot prove that precondition.

```coq
Definition ebi_index_sub (n m : nat) (_ : m <= n) : nat := ebi_sub n m.
```

The compiler must also check the model's integer bounds, word size, and physical layout against the actual representation on the LLVM target.

<a id="model"></a>

## The model must preserve the program's behavior

- Total functions preserve guard order, pattern coverage, type arguments, and actual callback targets. Structural and well-founded recursion each require appropriate termination evidence. Arbitrary step limits, default results, and placeholder branches must never change the definition. Explicit proof operations must check the terms actually supplied. A `rewrite` must also check the proof after rewriting.
- The current implementation of `verify --model` selects an exported and verified total function in the first module. It must take no arguments and return a natural number or an integer. The default is `main/0`. Use `--entry NAME` to select another entry point. Running `ebi verify examples/arithmetic.ebi --model` should produce `42`. See the [arithmetic example](../examples/arithmetic.ebi). The result is a value computed in the proof model. It serves neither as a proof nor as the result of native execution. If verification fails, the compiler must never report a successful model evaluation.
- Future acceptance of the [vector model](../examples/vectors.ebi) requires verifying the definitions and obligations of `append/2`, `get/2`, `zip/2`, and `main/0` together. The observable result of `zip([1,2,3], [3,2,1])` must be `[{1,3},{2,2},{3,1}]`. If the current implementation lacks support for the required recursion or result encoding, it must reject the request explicitly.
- Each ordinary tuple retains its ordered fields and tuple boundary at every nesting level. The internal product representation must distinguish `{1}`, `1`, `{1,2,3}`, and `{1,{2,3}}`. A dependent pair retains the dependence of the second component on the first. Construction, patterns, projections, `==`, and `=:=` all follow the same [value and shape rules](02-types.md) in translation. Reject any proof that requires a representation the model cannot express faithfully.
- The callback model must treat `fun one/0` as a function value, which can be represented as `fun (_ : unit) => one`. A direct evaluation `one()` is written `one` in the model. A callback that actually reads the mailbox cannot be modeled as a deterministic pure value. See [callback evidence](07-functions-effects.md).
- Trusted facts must refer to the same evaluation. External declarations, unchecked callbacks, and bounds established for a different resource cannot serve as proofs. Reject proofs that depend on floating-point rounding unless the model represents that rounding faithfully.
- V2.4 may use induction on the sequence of types for the actual `result:all/1` and its checked expansion rules. For every finite length, the proof must show that success preserves the value and type at each position and that the first error after any successful prefix determines the result. Implementations that swap fields or change error priority cannot obtain this proof.
- Pure models can verify round trips through algebraic data type codecs, disjointness of tags, slice bounds, and preservation of data outside a write range. The compiler must still check actual handle liveness, exclusive borrows, GC roots, exception cleanup, and the target ABI.

<a id="memory-proof"></a>

## Scope of memory proofs

An explicitly required memory contract must verify both pure premises and the ordered sequence of operations. Removing a check on the strength of a memory fact also requires evidence. When an optimization is optional and evidence is insufficient, keep the original check. Reject a mandatory guarantee if its proof, tools, or operational model are missing. Neither a purely numerical result nor an [effect summary](07-functions-effects.md#inference) establishes the [actual capacity](08-dependent-types.md#allocation-capacity) of an allocation or the number of cleanups.

Iris is a program logic library for Rocq. The proof must construct Ebi's operational semantics from the actual evaluation steps, branches, [resource transfers, and cleanup](05-ownership.md#memory-contract) in the checked program. Each step must be traceable to its source operation. Proofs must never substitute a different handwritten program or assume that allocation always succeeds. RI5 first checks local allocation in a single process, success and failure, destruction, quota, and exit. RI6 extends this to reads, writes, aliases, borrowing, transfers, exceptions, and `after`.

Instantiate the state interpretation, resource algebra, and invariants with valid initial states. Prove the rules for each step, then use the Iris adequacy theorem to derive a closed result establishing that execution cannot get stuck and every exit reached satisfies its specified conditions. A weakest precondition (WP) alone does not establish termination. A guarantee of return or eventual reclamation requires a separate proof of termination or progress. Reports must distinguish proved source obligations, model assumptions, measured behavior, and operations outside the model. Results from the controlled model do not automatically extend to the actual allocator, runtime, or target code.

<a id="heap-proof"></a>

### Typed objects and update obligations

In pure definitions, `:=` introduces a local term with the checked binding identity. Only the selected result escapes a `maybe` expression. For supported matches with a single path, a statically known constructor pattern, or a natural number literal, check the expressions reached and their premises. On success, verify subsequent terms in the new scope. On mismatch, verify that the original value is returned. Neither path may use assumptions from the other. Automated proofs may split cases along the actual branches. The request `ebi:refl()` still requires the two sides of the original proposition to be definitionally equal. The Rocq translation must explicitly reject unsupported patterns.

When the program requires the corresponding memory guarantees, extend the state interpretation to cover [typed objects and updates](11-runtime-interop.md#updates) as specified for TH5 and SU5. Bind the process, generation, storage, type and layout, initialization state, logical value, permissions, and remaining quota to the actual operations. Check the conditions for success with sufficient quota, rollback on failure, snapshots from `load`, the commit point of `store`, and consumption by `take`. Preserve unrelated objects and unwritten ranges. Verify the origin of each version. On a `?=` mismatch, check the original value and the responsibilities at exit. Check exceptions and cleanup order separately before and after ownership transfer.

For an incoming object declared disjoint from other storage, state as a premise that its logical storage is separate from the objects retained by the caller. The existing write trace must still hold independently. On success, the whole-value replacement `cell-replace-v1` preserves object identity, generation, logical storage, layout, and remaining quota. It commits only the new value. If failure occurs after ownership transfer but before commit, clean up the original value exactly once and refund the logical charge. Separation of logical storage in the source semantics cannot certify physical addresses or a zero-copy guarantee.

When a batch checks both a source theorem and [controlled linking](11-runtime-interop.md#updates), match source evidence to target records by module, function, operation ID, and original location. For supported direct writes, also check the normal return of ownership, cleanup on error, and imported symbols. Keep the scope of each kind of evidence explicit. Without a proof of runtime refinement, the source theorem still carries `runtime=unbound`.

Verification must fail if the implementation uses the wrong object, reorders observable writes, omits cleanup, fabricates capacity, or always fails to evade a success obligation. Evidence for byte buffer allocation cannot justify these new operations. Copies of the old payload, upper bounds on allocation, and target instructions require [independent checks](11-runtime-interop.md#updates). Ordinary use requires no prover installation.

Object update obligations should check the supported field widths, offsets, and payload length. Given range checks on the initial value and incoming fields, prove that every field still fits its width after replacement. Buffer writes should preserve the total length and check the contents before the write, within the overwritten range, and after it separately. Separation of logical storage depends on the modeled allocation rules and does not imply distinct physical addresses.

The [memory manifest](11-runtime-interop.md#proof-interface) selects the first supported subset of obligations. The initial state for a single process retains the caller's other objects, available quota, per-object limit, and generation. Each live object has a unique permission and records its process, slot, generation, storage, capacity, and logical contents. Reads, writes, and consumption all require origin checks. Failure before an allocation, read, or write commits preserves the original state. Subsequent cleanup follows the actual ownership responsibilities. After taking ownership, `take` and `freeze` consume the resource exactly once even if constructing the result raises an exception. For match failures, follow the source program's distinction between raising an exception and returning the original error. Across all modeled initial states, verify freedom from stuck states, termination, final observations, and reachability of success separately. Reject conclusions that hold only because the operation always fails.

## Interface laws

V2.4 distinguishes callable interfaces from proved properties. `LawfulFunctor` requires `map` to preserve identity and composition. `LawfulApplicative` additionally requires identity, composition, homomorphism, interchange, and consistency with `map`. `LawfulMonad` inherits these obligations. It also requires `map` and `ap` to agree with their definitions derived from `pure` and `bind` and requires the following equations.

| Law | Equation |
|---|---|
| Left identity | `bind(pure(X), F) = F(X)` |
| Right identity | `bind(MX, fun pure/1) = MX` |
| Associativity | `bind(bind(MX, F), G) = bind(MX, fun(X) -> bind(F(X), G) end)` |

Proofs must cover the actual selected implementation and quantify over every applicable element type, value, and pure total function within the model. Matching a callback signature, passing a few tests, or providing a handwritten external declaration is insufficient to establish a law. An implementation of `pure/1` for Option that always returns `none` can satisfy its return type but cannot prove left identity. Recheck the relevant proofs after an implementation changes. Instances involving manual resource operations or destruction cannot reuse these pure laws or use them to reorder callbacks with side effects.

## Erasure after verification

[Immediate effects](07-functions-effects.md#inference) must cover arguments that still run after erasure. If `witness/1` is an erasable proof, `witness(pop()), pop()` must still perform both receive operations in order at runtime and return the second result. An empty effect set neither authorizes elimination of computations that may raise exceptions or diverge nor replaces verification of the original proposition.

The compiler may mark a program as verified and erase purely static information during common lowering only after it has checked all required evidence and dependencies and rechecked resources and effects. Preserve the plans for destruction, exceptions, and region cleanup. Use source operation IDs to check evaluation, transfer, and cleanup edges in the runtime representation on each path. LLVM lowering must check the target preconditions. A host can run the delivered native code without a prover.

| Erased or prohibited | Must be retained |
|---|---|
| Proof functions, proof parameters, and proof-only calls whose entire evaluation tree is erasable | Existing side effects, exceptions, and potentially nonterminating evaluations in ordinary expressions |
| Purely static type parameters, constructor parameters, kinds, and indices unnecessary for computation | Indices needed for computation, data in dependent pairs, callbacks, and layout information |
| Static markers of ownership transfer | The same actual handle, capacity, accesses, runtime validation, destruction, and order of transfers |
| Selecting runtime branches or return data based on proof values is prohibited | Actual runtime computation of verified total functions, preserving values and effects across erasure |

The prover kernel checks the translated definitions and propositions it receives. Ebi must also check the correspondence between the source and the model, behavior before and after erasure, and results, exceptions, and cleanup order before and after LLVM optimization and in the native artifacts.
