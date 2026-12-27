# Implementation and verification status

Development started with the pre-V1.1 regressions and the common compiler pipeline for V1.1. Later features progress in parallel as their dependencies become available. The tables below map reproducible tests to acceptance criteria. An individual criterion can span several releases. A passing suite establishes only the coverage listed here.

## Progress by version

| Stage | Behavior you can verify today | Remaining work |
|---|---|---|
| Before V1.1 | All 24 original cases are preserved. Acceptance checks cover 11 negative cases, two ordinary positive cases, and three positive arithmetic cases. Separate Rocq theorems are also available | Eight positive cases require broader translation support for higher-order functions, tuples, and guards. The compiler must explicitly reject them for now |
| V1.1, V1.2 | LLVM AOT builds, public contracts, numbers, resource permissions, and direct transfers. Ordinary programs without proof obligations need no verification tools | Target evidence for each additional allocation and effect requirement |
| V1.3–V1.5 | Checks for exception cleanup, branches and borrows, generic specialization, checked packages, arrays, and read-only slices. Native tests cover the supported layouts and control flow | Checked packages must still include source for revalidation. Mutable slices and general resource callbacks have limited support |
| V1.6 | Linux x86-64 native resources, moving read-only bytes with registered roots, host-driven resumption after mailbox waits and voluntary yields, and limited exception handling | General GC root graphs, general exceptions, a complete scheduler, FFI, and a native standard library |
| V1.7–V1.8 | LLVM process data stacks, synchronous use of the native stack, caller-provided result slots, resumption across waits, and some `zero_alloc` artifact checks | General recursive suspension, broader verification of final linking and loading, and formal performance acceptance |
| V2.1 | Original propositions, Rocq evidence, erasure, and source tracking. A dedicated suite checks 54 cases under both cache settings | The compiler explicitly rejects dependent domains it cannot fully represent. Further proof capabilities have separate acceptance criteria in each chapter |
| V2.2–V2.5 and V3 | Individual tests for some indices, inductive families, and heterogeneous tuples. Later V2 stages specify how to preserve original expressions and test for regressions | General proof rewriting, laws for arbitrary lengths, and a standalone concurrent runtime |

## Typed heap objects and updates

[Run the examples and read the reports](heap-updates.md) · [Implementation stages](../spec/README.md#stages) · [Heap checks H01–H20 and update checks U01–U25](../tests/README.md)

| Scope | Implemented | Remaining work |
|---|---|---|
| TH1–TH4, TH6 | Checked `cell(T)`, two machine integer types, native records, shared quotas, snapshots, transfers, and cleanup. Tests execute Linux x86-64 LLVM object files | General payloads, permissions across suspension, and verification in arbitrary loading environments |
| SU1–SU3, SU7 | Nonfinal `:=` statements, `maybe` without `else`, preserving the value on mismatch, repeated variables, inference for required map keys, and tracking origins and write status across calls | More general resource selection and branch reasoning |
| SU4, SU6 | IR, ELF, and failure cleanup checks for buffers, scalars, and flat records. [Linking a batch of modules and read-only revalidation](heap-updates.md#linked). Separate `in_place` and `no_copy` guarantees for one update in a [verified load instance](heap-updates.md#checked-update) | Multiple updates, general control flow, other configurations, and subsequent loads |
| TH5, SU5 | Four Rocq and Iris source contracts covering fields, replacement of an incoming object, transfers, writes, and conditional mismatches. Checks for partial initialization, generations, committed amounts, snapshots, and cleanup counts | General RI6 borrowing, additional costs, and a formal refinement proof for the machine code |
| PH01–PH11 | [Stack placement and heap and arena allocation](heap-updates.md#placement), static diagnostics for unwritten bytes, initialized ranges per generation, readable slices, and transfers through older interfaces | More fixed-size and dynamic value layouts |
| PH12, PH12a | Optional moving byte heap and local read-only literals with `gc:hint`. Roots survive waits. The runtime pins the payload again on resumption and handles exceptions and exit | General GC values, escape, and sharing |

## Reproducible baseline

| Feature | Implementation and test coverage | CTest names |
|---|---|---|
| A01 and R01, R02, R03, R12, R15 | 24 original regression cases and 14 standalone theorems. The 11 examples comprise four ordinary modules, two executable models, and five modules outside the proof subset | `frontend`, `static`, `dependent`, `proofs`, `examples` |
| A02–A05 | LLVM target capability checks, front-end and lowering order, comparison of default and explicit target artifacts, publication of models and target artifacts as a batch, and rollback on failure | `backend_order`, `backend`, `rocq_publication`, `llvm_aot` |
| A06–A09 | Combining attributes, type shorthand and shadowing, public contracts, ordinary entry points, checked exports, [interface packaging and revalidation](interfaces.md) | `frontend`, `frontend_contracts`, `contracts`, `interfaces` |
| B01–B10, B12 | [Type constructors and static dispatch](generics.md), [generic resource requirements](contracts.md), instantiation and partial specialization, [expansion of tuples with known shapes](tuple-expansion.md), [built-in derivation](derive.md) | `generics`, `generic_resources`, `specialize`, `tuple_expansion`, `derive` |
| C01–C04, C12–C15 | Records, finite layouts and layout queries, [contiguous data and read-only slices](arrays.md), [machine integers, floating-point numbers, and ranges](numbers.md) | `records`, `layout_abi`, `arrays`, `slice_loans`, `array_abi`, `numbers`, `number_ranges` |
| C07, C11 | [Shared inputs and reference results for four benchmarks](../benchmarks/README.md), [LLVM object and machine instruction comparisons](../benchmarks/native/README.md), verified entry points and indices | `benchmark_reference`, `llvm_aot`, `llvm_aot_proofs` |
| C16 | [Native resource C ABI](../src/runtime/README.md), quotas, arenas, identity checks across runtime contexts, fault injection, and execution of the generated objects | `native_resources`, `native_abi`, `native_llvm_O0`, `native_llvm_O3`, `llvm_resources`, `native_library` |
| Parts of C06–C11 and D14–D16 | [Read-only byte roots and slices](../src/runtime/views.md), [mailboxes and cross-thread resumption](../src/runtime/mailbox.md), pending values and exceptions | `native_views`, `llvm_views`, `native_mailbox`, `native_invoke`, `llvm_receive`, `llvm_await`, `llvm_yield`, `llvm_cooperate`, `llvm_reschedule`, `llvm_wait_graph`, `llvm_after`, `llvm_catch` |
| Parts of D17–D22 | [Both stack types and caller-provided result slots](native-stack.md), temporary objects, tail calls, work estimates and final machine frames, restricted verification of zero heap allocation | `suspension`, `stack_plan`, `native_stack`, `native_stack_bounds`, `frame_audit`, `llvm_stack`, `llvm_slots`, `llvm_layers`, `llvm_stack_arrays`, `stack_contracts`, `stack_measurement` |
| D01–D16, D22 | Permissions and aliases, transfer origins, borrows, branches, exceptions, cleanup, quotas, process exit, arenas, and tail recursion. Direct transfers are checked against LLVM reports and native execution | `contracts`, `transfers`, `drops`, `native_resources`, `callbacks` |
| E01–E09 | Callback effects, tuple boundaries, weakening of external evidence, [original propositions, Rocq checks, caching, and erasure](proofs.md), [rechecking 54 source propositions](../tests/verification/README.md), union field projections, evidence for container elements, and indices at ordinary entry points | `callbacks`, `tuples`, `origins`, `obligations`, `proofs`, `fin_domains`, `fin_projections`, `indexed_entries`, `field_evidence`, `rocq_sources` |
| RI0–RI3 and parts of RI4 | [Rocq and original obligations](rocq.md), arithmetic, disjunction, assumptions, and artifact checks | `proof_evidence`, `rocq_sources`, `rocq_pure`, `rocq_audit`, `rocq_counterexamples`, `rocq_tools`, `rocq_publication` |
| RI5 | A single local allocation, actual capacity and exits, quotas, cleanup edges, and independent native observations | `memory_lowering`, `iris_semantics`, `iris_contract`, `rocq_reserve`, `rocq_missing_cleanup`, `reserve_runtime`, `iris_llvm_reserve` |
| Parts of M07 and M08 | Retaining effectful proof arguments, checking the order and count of message receives, preserving the previous batch of files on proof or artifact failure | `rocq_erasure`, `rocq_publication`, `iris_llvm_reserve` |
| FX01–FX09 | [Evaluation and latent effects](contracts.md#inferred-effects), generics, callback substitution, recursion, child processes, and unknown targets | `effects` |
| FX10–FX13 | Cleanup and transfer, argument evaluation retained through erasure, purity promises, external evidence, nested callbacks, and diagnostic traces | `effect_resources`, `effect_purity` |
| FX14–FX16 | [Checked v2 packages](interfaces.md), public specializations, changes to callbacks and effects, conflicts with retained packages in the same directory, and rollback on failure | `effect_interfaces` |
| Common Runtime IR | Normal and exceptional edges, guards, branch joins, closure captures, tail calls, and live values at suspension points | `control_flow` |

Follow the [README](../README.md) to build from the project root. Run `ctest --preset native -N` to list the default tests. The `rocq` preset adds pure proofs, and `iris` adds full memory checks. The pure proof configuration uses `reserve_runtime` as its numeric reference. The full configuration uses `iris_llvm_reserve`. See the [test guide](../tests/README.md) for reports on the original cases.

## Common pipeline

1. Ebi's parser collects declarations. The front end resolves types and calls by module, name, and arity. It checks function attributes, patterns, types, effects, permissions, return origins, and original proof obligations.
2. Callback analysis records actual calls separately from paths examined only for escape checking. After ownership and slice checks, the compiler combines effect and cleanup information by instance and calling context, then checks purity and interfaces. `checkProgram` verifies Rocq and Iris evidence when required. Only programs that pass every required check obtain a `Verified` value. Ordinary modules without proof obligations need no prover installation.
3. `lower` erases proof-only items and preserves arguments with runtime effects. Each function has its own operation tree, control flow, and resource plan. Use `--dump-core` and `--dump-runtime` to inspect the representations before and after lowering.
4. LLVM checks capabilities before generating and inspecting temporary artifacts. Once verification succeeds, the compiler publishes objects, ABI descriptions, and the selected reports together. `check --emit-interface` can publish checked source independently. The build must still confirm target capabilities.

## Current limitations

- Native objects require a host that implements the corresponding ABI. `verify --model` is limited to public, zero-argument total functions that Rocq can evaluate.
- Verification of `no_gc`, `no_alloc`, and `zero_alloc` across arbitrary paths remains incomplete. [Direct transfer costs](interfaces.md#transfer-cost) describes the subset LLVM can verify and the JSON report fields. Unknown costs remain `null`.
- Both v2 and v3 `.ebii` files include complete source for recompilation by the consumer. Version 1 lacks effect contracts and requires a source rebuild with dependent modules. Checked packages cannot identify clients represented only by native objects in the output directory. General version checks across directories and at load time remain V1.8 work. Ordinary entry points require data that the runtime can validate. The compiler rejects dynamic calls when it cannot enforce the restrictions of a checked entry point.
- The LLVM backend is currently an AOT prototype for Linux x86-64. The [native guide](../benchmarks/native/README.md) lists supported functions, data representations, and reports. Evaluate execution results, evidence for individual optimizations, and formal performance acceptance separately.
- Control-flow liveness describes logical values. The native runtime can preserve supported wait states, and the read-only byte heap can relocate objects referenced by registered roots. GC for arbitrary language values, general resumption after indirect calls, full LTO and PGO, and general load verification remain open.
- Rocq support does not yet cover full dependent pattern matching, callbacks, or general recursion. Iris supports [`reserve-v1` and four storage templates](rocq.md). General borrowing and the actual allocator remain outside the scope of formal verification.
- V2 dependent types and proofs cover the subset described by the current documentation and tests. General permission polymorphism, interface law proofs for arbitrary lengths, and the V3 standalone concurrent runtime remain incomplete.
