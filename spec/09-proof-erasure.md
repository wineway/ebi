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
- The current implementation of `verify --model` selects an exported and verified total function in the first module. It must take no arguments and return a supported numeric, boolean, tuple, vector or dependent pair value. The default is `main/0`. Use `--entry NAME` to select another entry point. Running `ebi verify examples/arithmetic.ebi --model` should produce `42`. See the [arithmetic example](../examples/arithmetic.ebi). The result is a value computed in the proof model. It serves neither as a proof nor as the result of native execution. If verification fails, the compiler must never report a successful model evaluation.
- The [vector model](../examples/vectors.ebi) requires verifying the definitions and obligations of `append/2`, `get/2`, `zip/2`, and `main/0` together. The observable result of `zip([1,2,3], [3,2,1])` must be `[{1,3},{2,2},{3,1}]`. If the current implementation lacks support for the required recursion or result encoding, it must reject the request explicitly.
- The [dependent pair](../examples/sigma.ebi) returns `{3,[2,3,5]}`. Check the length of the second component against the first before displaying a value. The [type function](../examples/payload.ebi) and [indexed family](../examples/families.ebi) examples return `1` and `2` respectively. Verify all branches, including those the selected entry does not use. A family declaration requires separate evidence for its own checked shape. A proof of a numeric result alone cannot establish that declaration. Require the same independent evidence for every [finite family](08-dependent-types.md#universes-induction-and-heterogeneous-fields), including a family used only as the payload of a typed cell. Reject unresolved, unsupported or circular field dependencies before publishing evidence.
- For vector and tuple results, keep the entry's result type and the exact field order when reading the kernel evaluation. A vector is observable as an ordered list. Retain each tuple's braces, including at the top level. Check the shape, arity, and numeric encoding before reporting a value. Verification must account for each original occurrence of a length, index or coverage obligation even when another occurrence has the same formula.
- Each ordinary tuple retains its ordered fields and tuple boundary at every nesting level. The internal product representation must distinguish `{1}`, `1`, `{1,2,3}`, and `{1,{2,3}}`. A dependent pair retains the dependence of the second component on the first. Construction, patterns, projections, `==`, and `=:=` all follow the same [value and shape rules](02-types.md) in translation. Reject any proof that requires a representation the model cannot express faithfully.
- The callback model must treat `fun one/0` as a function value, which can be represented as `fun (_ : unit) => one`. A direct evaluation `one()` is written `one` in the model. A callback that actually reads the mailbox cannot be modeled as a deterministic pure value. See [callback evidence](07-functions-effects.md).
- For a statically selected total callback, retain the original arguments at each application, including the unit argument for a nullary function value. Equality of two applications requires the same verified function and equal inputs. Distinct or effectful evaluations cannot share a proof by syntax alone.
- Tuple comparisons in a total definition must evaluate both operands in their original order. Even for unequal shapes, discharge all obligations introduced while computing each side. Preserve the tuple boundaries and compare the corresponding fields in the model. Boolean model results use `true` and `false`.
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

In pure definitions, `:=` introduces a local term with the checked binding identity. Only the selected result escapes a `maybe` expression. For supported matches with a single path, a statically known constructor pattern, or a natural number literal, check the expressions reached and their premises. On success, verify subsequent terms in the new scope. On an ordinary mismatch, verify that the original value is returned. In a Monad block use the actual checked `bind/2` and any required `fail/1` in their lexical scopes. A generated callback must satisfy the same proof obligations as an explicit one. Neither path may use assumptions from the other. Automated proofs may split cases along the actual branches. The request `ebi:refl()` still requires the two sides of the original proposition to be definitionally equal. The Rocq translation must explicitly reject unsupported patterns.

When the program requires the corresponding memory guarantees, extend the state interpretation to cover [typed objects and updates](11-runtime-interop.md#updates) as specified for TH5 and SU5. Bind the process, generation, storage, type and layout, initialization state, logical value, permissions, and remaining quota to the actual operations. Check the conditions for success with sufficient quota, rollback on failure, snapshots from `load`, the commit point of `store`, and consumption by `take`. Preserve unrelated objects and unwritten ranges. Verify the origin of each version. On an ordinary `?=` mismatch, check the original value and the responsibilities at exit. For a Monad mismatch, check that the callback receives the selected payload before testing the full pattern and that `fail/1` receives only the reason. Check exceptions and cleanup order separately before and after ownership transfer.

For an incoming object declared disjoint from other storage, state as a premise that its logical storage is separate from the objects retained by the caller. The existing write trace must still hold independently. On success, the whole-value replacement `cell-replace-v1` preserves object identity, generation, logical storage, layout, and remaining quota. It commits only the new value. If failure occurs after ownership transfer but before commit, clean up the original value exactly once and refund the logical charge. Separation of logical storage in the source semantics cannot certify physical addresses or a zero-copy guarantee.

When a batch checks both a source theorem and [controlled linking](11-runtime-interop.md#updates), match source evidence to target records by module, function, operation ID, and original location. For supported direct writes, also check the normal return of ownership, cleanup on error, and imported symbols. Keep the scope of each kind of evidence explicit. Without a proof of runtime refinement, the source theorem still carries `runtime=unbound`.

Verification must fail if the implementation uses the wrong object, reorders observable writes, omits cleanup, fabricates capacity, or always fails to evade a success obligation. Evidence for byte buffer allocation cannot justify these new operations. Copies of the old payload, upper bounds on allocation, and target instructions require [independent checks](11-runtime-interop.md#updates). Ordinary use requires no prover installation.

Object update obligations should check the supported field widths, offsets, and payload length. Given range checks on the initial value and incoming fields, prove that every field still fits its width after replacement. Buffer writes should preserve the total length and check the contents before the write, within the overwritten range, and after it separately. Separation of logical storage depends on the modeled allocation rules and does not imply distinct physical addresses.

The [memory manifest](11-runtime-interop.md#proof-interface) selects the first supported subset of obligations. The initial state for a single process retains the caller's other objects, available quota, per-object limit, and generation. Each live object has a unique permission and records its process, slot, generation, storage, capacity, and logical contents. Reads, writes, and consumption all require origin checks. Failure before an allocation, read, or write commits preserves the original state. Subsequent cleanup follows the actual ownership responsibilities. After taking ownership, `take` and `freeze` consume the resource exactly once even if constructing the result raises an exception. For match failures, follow the source program's distinction between raising an exception and returning the original error. Across all modeled initial states, verify freedom from stuck states, termination, final observations, and reachability of success separately. Reject conclusions that hold only because the operation always fails.

For an input-dependent byte offset, the source proof must relate the unsigned input to its natural-number interpretation. Check that the offset fits within the capacity before comparing the input length with the remaining capacity. The proof must preserve every byte and initialization state outside the committed interval, the generation, capacity, and separate objects. A failed bound check cannot commit a write. A failed `ok` match must discharge the unique owner's cleanup. See the [dynamic write manifest](11-runtime-interop.md#proof-interface).

## Interface laws

V2.4 distinguishes callable interfaces from proved properties. `LawfulFunctor` requires `map` to preserve identity and composition. `LawfulApplicative` additionally requires identity, composition, homomorphism, interchange, and consistency with `map`. `LawfulMonad` inherits these obligations. It also requires `map` and `ap` to agree with their definitions derived from `pure` and `bind` and requires the following equations.

| Law | Equation |
|---|---|
| Left identity | `bind(pure(X), F) = F(X)` |
| Right identity | `bind(MX, fun pure/1) = MX` |
| Associativity | `bind(bind(MX, F), G) = bind(MX, fun(X) -> bind(F(X), G) end)` |

Proofs must cover the actual selected implementation and quantify over every applicable element type, value, and pure total function within the model. Matching a callback signature, passing a few tests, or providing a handwritten external declaration is insufficient to establish a law. An implementation of `pure/1` for Option that always returns `none` can satisfy its return type but cannot prove left identity. Recheck the relevant proofs after an implementation changes. Instances involving manual resource operations or destruction cannot reuse these pure laws or use them to reorder callbacks with side effects.

The first `-lawful(monad, [name/1]).` profile accepts a unary type with alternatives `none | {ok,A}` or `{error, atom()} | {ok,A}`. The constructor must be exported. The selected Monad interface must declare both `pure/1` and `bind/2`, even when the implementation exports both names. Translate the checked operations `pure` and `bind` and the actual derived `map` and `ap` with their resolved callees and lexical bindings. This profile permits direct construction, exhaustive unguarded constructor clauses, single-argument callback application, and the calls and lambdas in the derivation. Reject additional statements, unknown calls, manual resource effects and unrepresentable definitions. Model atom reasons by their injective codes and retain the actual success and failure results of every clause.

Check five transparent definitions per instance, including the universe-polymorphic type constructor, and twelve separate universal equations. These consist of two functor laws, five applicative laws, three monad laws and the equations for the two derived operations. Quantify over arbitrary value types and pure total functions. Derive the required declarations and law identities from the source requests independently of the generated inventory. Reject a joint omission or mismatch in the model and report. Check the frozen bodies, statement types, source sites, dependencies and absence of extra assumptions. A failed law rejects the verification unit. These results grant no permission to remove a call, change a callback's effects or alter its order in a runtime program.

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

### Read-only snapshots

The `read-at-v1` contract applies to a read-only buffer argument followed by a `u64()` offset and length. The checked function returns the result of `ebi_mem:read/3` directly. Bind the proof to the input identity, generation, exact operand order and source operation. The model must support splitting and rejoining read permissions for overlapping observations. Both parts refer to the same object and contents. Neither part confers disposal or write authority.

Check bounds before initialization and allocation. An initialized in-range read returns a binary with exactly the selected bytes. An empty range at the end is valid. A gap causes an error even if the physical memory happens to contain zeros. Bounds, initialization failure, snapshot failure and success all preserve the input, its owner, other live objects and the input's logical quota. The snapshot owns independent bytes. The evidence describes the sequential source model and grants no native allocation or copying guarantee.

### Exclusive borrowed writes

`write-mut-v1` binds a single synchronous write to a `borrow_mut(buffer())` argument. The caller keeps disposal authority during the operation. A borrower receives exclusive access to the contents for this call and returns that access on every exit. While this write permission is live, no second writer or positive read share of that object can coexist with it. The borrower cannot manufacture disposal authority.

The function returns the status of `ebi_mem:write/3` directly. A successful write commits the specified bytes once. The remaining bytes and initialization state stay unchanged. Out-of-bounds writes return `{error,bounds}` before attempting storage. An injected write failure raises the modeled exception without committing. Neither path releases the object. Preserve handle identity, backing storage, generation, quota and disjoint objects on all exits. Check the formal and actual operand bindings, the loan event and the absence of transfer and cleanup against the erased program. The proof concerns source semantics.

### Replay of dependent definitions

Reading a checked interface requires re-elaborating its embedded definitions and all their original proof sites. The model and assumptions for a source build and the same sources inside a package must agree. Map diagnostics back to the package member and its original source location. Inference caches, matching signatures and previously emitted objects cannot substitute for rechecking the actual bodies. A failed replay must leave the last published batch intact. The [v4 and v5 interfaces](11-runtime-interop.md#memory-interface) require fresh verification of the selected contracts. No interface version authorizes reuse of previous proof results.

### Multiple memory obligations

Retain all pure obligations alongside the memory requests. In one model, load each required library once. A single memory theorem keeps its original name. For multiple selections append an underscore and the one-based position in canonical selection order to every theorem name. Check the exact statement and source of each declaration and the independent specification of each library. Every selected operation must survive the source-to-runtime comparison. Missing, duplicated, substituted or incomplete evidence rejects the entire batch. A theorem for one entry cannot justify a different entry with the same template.

### Explicit cleanup of a typed cell

The `cell-after-v1` selection covers `{ok,C} = ebi_heap:alloc(X)` followed by `try ebi_heap:load(C) div N after ebi_heap:free(C) end`. Both inputs and the result are `u32()`. Bind allocation, the matched owner, the load loan, both arithmetic operands, the protected expression and the explicit free to the checked source and erased control flow. Reject extra operations or handlers and any path that skips, duplicates or substitutes cleanup.

Rejected allocation fails the match before entering the protected expression. It acquires no owner. A successful allocation establishes a fresh generation with a four-byte cell initialized to `X`. A load fault precedes the division. Otherwise the snapshot yields the unsigned quotient or a division-by-zero error. Hold that value or exception pending until the explicit free consumes the same generation. Resume it once, with the original available quota and other objects intact. Check termination, the bound on a returned quotient, the exact event history and the absence of an extra implicit release. This scope assumes a valid owner and infallible explicit release of that live cell.

### Executable regressions for proof erasure

For a source with an ordinary or total executable entry, compare the linked LLVM result at each optimization level from O0 through O3 with the source expectation and any available verified model. Preserve the public parameters, result slot and execution order of retained computations. Record the disappearance of proof-only definitions and calls separately from the kernel declarations. An input without an exported entry still requires the applicable source and proof checks. A rejected input must not change a previously published batch.

### Reproducible verification and rollback

Reproduce a release with the same compiler, locked proof libraries, tool versions, source closure, selected contracts and target. Record the requested profile, tool invocations, diagnostics, evidence, artifact digests, elapsed time and resource measurements. An ordinary build with no obligations must succeed without either checker. Pure proof replay requires Rocq. A selected memory contract additionally requires Iris. Default and explicit selections must agree. Fresh and reused application cache directories must give the same results. Each fresh proof check still runs the kernel and dependency checker.

An interrupted or failed replacement preserves the preceding batch. Restore matching inputs and outputs only into an isolated directory, validate the recorded dependencies against independently supplied tools and rerun the verification and build. A lower verification profile cannot restore a stronger guarantee. An offline comparison of an archive can detect inconsistencies but cannot issue proof evidence or authorize execution of archived binaries.

<a id="tuple-laws"></a>

## Laws for collecting a tuple of results

The optional `-lawful(tuple_all, [all/1]).` request selects a local checked export by function name and arity. It must be the non-owning [generic tuple operation](03-generics.md#variadic-generics-preserve-fixed-arity) over a known unary Result constructor. Reject a different input binding, unrelated function, an Applicative sequence, ownership transfer, effects or any additional computation. Only an explicit request adds proof obligations.

Use the checked template and expansion rules for the empty tuple, successful head followed by the remainder, and immediate return of the complete failing input. Compare every selected concrete expansion with these rules, including binding identities for equal-typed fields. The pure model uses the existing `Fields` and `ETuple` representation with an ordered finite list of arbitrary field types. Map each field type to a sum of the encoded atom and that type. Keep the outer tuple wrapper even for zero or one field.

Prove that mapping preserves the length, collecting a tuple of successful values returns the original tuple, every successful collection identifies the corresponding tuple of successes, and failure with a given atom is equivalent to that atom being the first failure. The first failure predicate skips only successful fields and places no condition on the tail after a failure. The statements range over all finite lengths. Check each definition and theorem against the frozen model and source inventory with the same kernel and assumption checks as other laws. These pure facts concern already evaluated fields. They cannot change operand order, exception behavior or ownership.

### Exclusive slice writes

The `slice-put-v1` contract selects the call to `ebi_slice:checked_sub_mut(B,O,N)` in a single case expression. Its success branch `{ok,S}` returns `ebi_slice:put(S,I,V)` directly. The other branch matches and returns `{error,bounds}`. The formal inputs are `borrow_mut(buffer())`, three `u64()` values and a `u8()` value in that order. Check both calls, the original bindings of all five operands, the successful view binding, the case alternatives, the exclusive loan, and the absence of local disposal in both the source and the erased program.

Start from a live, exclusively borrowed buffer. First require `O ≤ capacity` and `N ≤ capacity − O`. Establish initialization of the entire selected range before checking `I < N`. For a successful selection and index, prove that `O + I` fits the machine index and points inside the range. Change only that byte to `V`. An out-of-bounds selection or index returns the bounds error, a gap in the selected range raises an initialization error and a failed store raises the storage exception. Each failure leaves the bytes and initialization unchanged. The caller keeps disposal authority. Restore exclusive access, the same live handle generation, storage, other objects and available quota on every exit. Require the independent specification, kernel evidence and rechecked interface selection for this operation.
