# Ebi regression and native execution tests

Follow the [build instructions](../README.md) to set up Linux x86-64, LLVM 21.1, and the build tools. Run these commands from the repository root. The `native`, `clang`, and `gcc` presets include the native resource runtime by default. Use `llvm` to test computation and rejection paths with the runtime disabled.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
ctest --preset native --parallel 3
```

The standard tests cover the frontend, LLVM, and native execution. They include `proof_evidence`, `memory_lowering`, and `storage_lowering`, which run without an external verifier. The `backend` test compares the object files and reports from the default build with those from a build that explicitly selects LLVM. It also checks interface publication, rollback on failure, and concurrent reads and writes. The `backend_order` test checks the order of capability checks and artifact verification.

## Tuple, list and map boundaries

[Aggregate types](aggregate_types.py) checks the same values at parameters, returns and joins. It swaps branch order and compares direct calls, local bindings, bindings made inside each arm, and projections from the resulting values. Map cases distinguish a missing optional field from a field with an invalid value. They also check overlapping writes, distinct keys with the same type, and new versions of a binding.

[Native tuple tests](llvm_aggregate_types.py) pass pairs through private functions, destructure nested selections and exercise exception paths at O0 through O3. They check the status and every byte of the caller's result slot and its guards. Public list and map identity functions pass verification and produce `E_LLVM_UNSUPPORTED` at build time. A type error must be reported before that target diagnostic. A rejected build must preserve the previous output.

```sh
ctest --preset clang -R '^(aggregate_types|llvm_aggregate_types|numeric_comparisons|heap_updates)$'
```

## Generic substitution

[Generic consistency](generic_consistency.py) swaps corresponding arguments and parameters, checks inferred unions and exercises ownership and usage constraints. It follows requirements through recursive calls, callbacks and private helpers. It repeats calls through source modules and checked packages with explicit requests and with partial specialization enabled and disabled.

[Native numeric unions](llvm_numeric_union.py) pass tagged integers and floating-point values through [local selections and calls](llvm_numeric_union/values.ebi), generic specializations and checked packages. A host checks the ABI report, every byte of each result slot, rejected inputs and the status on failed calls. The suite checks exact patterns, narrowing, signed zeros, disjoint integer ranges, wide intermediate values and tail transfers at O0 through O3.

[Native generic calls](llvm_generic_consistency.py) run the [concrete contract host](llvm_module_contracts.cpp) against specialized functions. The host checks the transferred argument, releases, exceptional result slots and allocation quotas.

```sh
ctest --preset clang -R '^(generic_consistency|llvm_generic_consistency|llvm_numeric_union|generic_resources|specialize)$'
```

## Cross-module contracts

[Module contracts](module_contracts.py) compares a local call with qualified and imported calls using source files and checked packages. It checks alias visibility, argument evaluation, immediate and deferred effects, permissions, and owner positions through several modules. Each pair of provider definitions is checked in both directions against a saved summary, a package with replaced definitions, and a directory with a retained consumer.

[Encoding tests](interface_encoding.py) cover unversioned summaries, unknown versions and a rebuild from source. They include the two cases where the old spelling of a quoted atom or a native record can match a different type.

The [native test](llvm_module_contracts.py) builds all four variants at O0 through O3 with the native runtime. The [host](llvm_module_contracts.cpp) checks signed division, exceptional result slots, mutable borrows, transfers, quota failures and cleanup. The test also rejects a rebuild that would switch the returned owner and checks every previous artifact byte for byte.

```sh
ctest --preset clang -R '^(module_contracts|interface_encoding|llvm_module_contracts|interfaces|effect_interfaces)$'
```

## Ordered selection and match failures

[Coverage tests](pattern_coverage.py) compare guards with boolean truth tables, check repeated names, captured variables, restricted failure values and rejected clauses, and distinguish a warning on ordinary partial code from a totality failure. [Native tests](llvm_patterns.py) inspect the first-column dispatch before optimization and run its generated objects at O0 through O3. The input sets include the full signed byte range and the high bit of a 64-bit unsigned integer.

The [initialization tests](initialization.py) check which handler sees a failed match. The [typed-cell host](heap_updates/cell_select_native.cpp) counts scrutinee loads, selected writes and releases. The [resumption host](llvm_catch/driver.cpp) checks the same failure before and after a message wait, including a second wait in the handler.

## Conditional memory access

[Marker tests](conditional_markers.py) compile otherwise identical [sources](conditional_memory/markers.ebi) with and without `ebi:unpredictable/1`. They compare the full IR before optimization apart from the authorization token, public signatures, ELF symbols and independently computed outputs. A marked Boolean field retains its decision after record expansion. Negative cases cover record patterns, updates, defaults, discarded `maybe` paths, constructor tags, tuple expansion and proof arguments. [Interface tests](interfaces.py) recheck the marked field even when the public signature stays the same. A private dispatcher also has mixed, rebound, public and indirect caller controls. Merged guards exercise partial and whole opt-ins, negation, short-circuit results and inlined arguments. The loop fixture compares the same private writer with and without a marked Boolean argument.

[LLVM tests](conditional_access.cpp) check both the accepted shapes and rejection of unstable inputs, stale evidence, extra effects, invalid joins, partial initialization and incompatible accesses. [Linked tests](llvm_conditional_memory.py) follow actual host addresses and status values, check the profile, LTO and fixed contract paths, then replay submitted objects and reports. The [benchmark](../benchmarks/native/conditional_memory/README.md) separates the correctness smoke test from paired timing.

## Private record updates

The [native record test](llvm_record_reuse.py) links the [C++ reference checks](record_reuse/verify.cpp) against objects built with `-O0`, `-O2`, `-O3` and `-O3 --no-inline`. The host tries all 65,536 pairs of byte inputs. The [six-field record](record_reuse/word.ebi) distinguishes reading only the latest version, keeping both versions and exchanging fields. Follow the [call arguments and stores](../docs/native-optimization.md#reusing-a-local-record) in LLVM IR and the object file with inlining disabled.

The [padded record](record_reuse/lanes.ebi) passes the record as the second argument and changes the middle field. Cases include a saved scalar, an alias after a join, a captured record, repeated arguments, an earlier operand awaiting a call and a pending result during `after`. The host also checks read-only inputs, the first exception when two expressions can fail, and every byte of a prefilled result on failure.

The native test also follows 41 consecutive updates. Keeping the twentieth result live requires a second temporary for the next update. The [evidence test](record_reuse_evidence.cpp) checks the selected calls and the reasons for retaining separate results. Run it with `ctest -V` to inspect each call's source location, logical version, storage origin and live aliases. The [branching example](record_reuse/cascade.ebi) covers mutually exclusive updates, writes from different successful exits and a new storage origin after an unverified call.

The [table test](record_reuse_table.py) calls the [same private helpers](record_reuse/live.ebi) with dynamic keys. An [independent slot-by-slot search](record_reuse/verify_table.cpp) checks all six words, including retained versions, for every byte key. Cases cover matching fingerprints, collisions across groups, deleted slots, overwrites in a full table and missing keys. The [interleaved fields](record_reuse/weave.ebi) test varies the selector, source field and input version independently. Follow [the selected stores](../docs/native-optimization.md#tracing-fields-through-private-calls) with inlining disabled.

On Linux x86-64, `llvm_record_reuse` also runs a [trace host](record_reuse/trace.cpp) that single-steps its own linked fixtures using `SIGTRAP`. The [machine checks](record_reuse_machine.py) match the executed instructions against the generated objects and track the addresses passed to each helper. Run the test with `ctest -V` to see which table words each path writes.

The [loop tests](record_reuse_loops.py) compare [countdowns and permutations](record_reuse/turns.ebi) and [batches of table updates](record_reuse/table_oracle.hpp) with a [C++ host](record_reuse/verify_loops.cpp) at `-O0` through `-O3` and `-O3 --no-inline`. They check overlapping read-only inputs, old versions, simultaneous two-way and three-way exchanges, competing errors and an invalid tail transfer. The [zero-count cases](record_reuse/zero.ebi) check the returned argument, validation of unused inputs and cleanup that overrides a pending error. The [mixed-width panel](record_reuse/meters.ebi) exercises an update that reads both channels and publishes one. The [two-writer fixture](record_reuse/rotations.ebi) tests withdrawal of a whole permutation when one update loses its proof.

[Loop traces](llvm_record_loops.py) follow entry snapshots, transfers, writes, failures and stack peaks with and without inlining. The [machine evidence controls](record_reuse/countdown.cpp) assemble small x86-64 bodies in memory and inspect them without execution. They test missing bounds, register aliases, changed branches, stack growth, the acyclic entry requirement and overflow when one counted loop calls another. The [measurement smoke test](../benchmarks/native/record_reuse/measure.py) checks linked Ebi and C++ builds before any paired timing run.

The [replay test](record_reuse_replay.py) changes a destination field, branch or loop permutation, alters a bound in the optimization report and submits an object from a previous layout. It checks stale objects after inlining or removing the helper and rejects a private callee that restores the wrong register. It also checks [wide division](record_reuse/wide.ebi), where a helper introduced by machine lowering forces the compiler to regenerate the ordinary build.

The [test probe](llvm_probe.cpp) uses `--verify-only` to check object files and `--verify-batch` to include their requested companions. Both modes apply the machine contract checks before comparing submitted bytes with an independent build. In the [stack](stack_contracts.py) and [update](llvm_updates.py) tests, recompiling unchanged IR can satisfy the machine contract and still produce a different object. In that case replay must reject the object. Mutations that violate the contract must fail earlier with the corresponding diagnostic.

```sh
ctest --preset no-gc --output-on-failure -R '^(record_reuse_evidence|llvm_record_reuse|record_reuse_table|llvm_record_loops|record_reuse_loops|record_reuse_measurement|record_reuse_replay|control_flow|suspension|llvm_tail_calls|llvm_exception_values)$'
```

## Record versions, Monad steps and callback permissions

The [two runnable examples](../docs/heap-updates.md#run-the-record-examples) are also part of `standalone`. Rebuild in an empty output directory and replay the same build with `--verify-only` to check the original handoff reports, LLVM artifacts and executables. Run the focused suite with the native runtime enabled.

```sh
ctest --preset native --no-tests=error --output-on-failure --parallel 4 \
    -R '^(record_partial_move|monad_maybe|callback_forwarding|payload_permissions|closure_permissions|llvm_(record_partial_move|record_flow|record_paths|handoffs|cells|monad_maybe|retry_field|captures|payload_permissions|callback_timing)|standalone)$'
```

[Record versions](record_partial_move.py) check the source field, old aliases, disjoint projections, permissions and loan lifetimes. The [native test](llvm_record_partial_move.py) compares direct field operations, explicit reconstruction, `S = R#r{t = f(R#r.t)}` and `R := R#r{t = f(R#r.t)}` at O0–O3. It compares IR before and after optimization, allowing different cell metadata IDs, and requires identical object bytes for these programs. The [host](llvm_record_partial_move.cpp) checks result slots, quota reuse, payload copies and releases, including failures before and after handoff. Run both with `ctest --preset native --output-on-failure -R '^(llvm_)?record_partial_move$'`.

[Monad matching](monad_maybe.py) checks joint selection, lexical versions, field binding, name shadowing, coverage, generic specialization and interface replay. The projection cases trace an unresolved constructor through a tuple, a map key, a callback result or a branch. An unrelated field, an overwritten write and an inner block must retain their own constraints. Even a step skipped by an earlier mismatch contributes its declared constructor. [Native continuations](llvm_monad_maybe.py) compare statement and field syntax with explicit bind and direct implementations that forward, rewrite or retry a failure. The [host](llvm_monad_maybe.cpp) injects allocation faults at each event and checks evaluation order, returned status, untouched output slots and cleanup. When an earlier pattern always misses, even a generic field step reached through a map lookup must execute only the selected failure operation. The [dispatch host](llvm_dispatch.cpp) checks that a shared event follows both arguments and that a guard miss skips it. The [Identity controls](variants/identity_cost.ebi) use the same scalar representation for an effect-free instance and one that can fail at each operation. They cover generic and explicit calls, statements, fields, `map` and `ap`. At O0 through O3 each test compares IR before and after optimization and machine instructions, with and without optional inlining.

[Handoff validation](llvm_handoffs.py) follows a buffer through a separately published interface and checks the order of the last argument, a legacy entry check and the callee. Its [host](llvm_handoffs.cpp) injects failures at all three sites and identifies each released allocation. Negative controls substitute IR or ELF from a build with an extra allocation, a payload copy or the wrong result handle.

[Composed updates](llvm_record_flow.py) compare nested calls, four levels of record updates and two independent cells to explicit reconstruction. The [host](llvm_record_flow.cpp) checks the release order for both allocation orders and failure between two calls.

[Conditional ownership](llvm_record_paths.py) runs [branches and ordinary conditional matches](record_moves/paths.ebi). A result or a named binding can carry an owner out of a branch. A tight quota distinguishes an unused binding from one needed by a later update. The [host](llvm_record_paths.cpp) checks allocation identities, snapshots, quota reuse, exceptions in `after` and cancellation of undelivered results.

[Checked storage templates](heap_updates.py) publish the generic entry and its private helpers without generating an unspecialized body. The [native record cases](record_moves/typed.ebi) pass a tagged payload through a [separately published helper](record_moves/transform.ebi), then check the returned owner and old plain fields. The [host](llvm_record_paths.cpp) tests the exact quota and one byte less.

[Callback forwarding](callback_forwarding.py) checks inferred call counts through generic operations, aliases, returned tuples and deferred calls. It rechecks a packaged generic definition against concrete implementations, including implementations that omit a required `once` annotation.

[Tagged callback slots](payload_permissions.py) check reversed alternatives, incompatible callbacks in the same slot, invocation bounds and forwarded requirements on callbacks read through old record aliases. The [native client](permissions/routes.ebi) imports a [checked router](permissions/router.ebi). Its [host](llvm_payload_permissions.cpp) counts reads, transfers and drops for both outcomes, including a skipped callback and a repeated reader.

[Capture permissions](closure_permissions.py) cover local readers and writers, ownership acquired at creation, discarded callbacks, repeated calls, borrowed aliases, mutually exclusive captures, closure factories and use after a transfer through an intermediate receiver. The [capture host](llvm_captures.cpp) checks physical storage and cleanup for both [local and reimported calls](llvm_captures.py). It checks readers leaving a branch alone or with their owner, reallocation under a one-cell quota in `catch` and reverse cleanup if `after` cancels a pending closure. [Generic requirements](payload_permissions.py) distinguish inputs by field, tag and arity. They include explicit restrictions and inferred modes. The frontend also checks permutations of arguments in recursive and mutually recursive generic calls through a reimported interface. The [native host](llvm_payload_permissions.cpp) checks the [forwarders](permissions/turns.ebi) against both orders of the [caller’s two cells](permissions/passing.ebi), including a guard fallback, a failed call after `take`, and the identities of released cells.

[Callback timing](llvm_callback_timing.py) compares eager and delayed computations, including skipped and repeated execution. One case repeats a job after an immediate first call. Another uses a value paired with the job after both branches rejoin. [Payload tests](llvm_payload_permissions.py) check consuming and borrowing callbacks, pattern mismatches and errors carrying an owner. [Internal retry](llvm_retry_field.py) follows two cells through successful, failed and exceptional paths, including `after`, selected owners and plain field transfers on either side of a Monad step. Compare the [instance-specific costs](monad_costs.py) in `costs.json` in the individual output directories under `build/native/{retry-field,monad-maybe,payload,timing}-evidence`. Counts include each instance's computations and cleanup. Each direct call target has its own count. The reports include ELF symbol sizes, and the comparisons reject any increase in instructions, branches, calls, memory accesses or allocations for the selected pairs.

[Resource payloads and callbacks](record_moves/payload.ebi) exercise distinct error owners, literal `false`, successive transfers and a statically known callback in a separate checked package. The test changes ownership and call-count summaries and checks that consumers reject the altered package. [Cell audits](llvm_cells.py) also replace a specialized call path with another occurrence of precisely the same source operation.

```sh
ctest --preset clang --output-on-failure -R '^(pattern_coverage|llvm_patterns|initialization|llvm_cells|llvm_catch)$'
```

## Bounded tail calls

The [native tail call test](llvm_tail_calls.py) checks self loops, mutual jumps and result delivery without a runtime context. At O0 through O3 it compares LLVM transfers to ELF relocations and runs up to 1,000,001 transfers on a guarded 256 KiB pthread stack. The high-water mark includes thread startup. It also checks calls across modules, known function references, pending handlers, explicit cleanup and parallel tuple updates when a later iteration reuses a native temporary.

The [caller slot test](llvm_slots.py) compares process stack peaks and release counts through one million synchronous transfers in both scheduling modes. [Resource cleanup](llvm_resources.py) runs mutual calls under a one-byte allocation quota and checks failures during argument preparation. [Rescheduling](llvm_reschedule.py) compares suspended frames and result slots across optimization levels.

```sh
ctest --preset clang --output-on-failure -R '^(llvm_tail_calls|llvm_slots|llvm_resources|llvm_reschedule)$'
```

## Core numeric semantics

[`numeric_comparisons`](numeric_comparisons.py) checks type errors, contextual literals, guard refinements, checked interfaces and preservation of existing outputs after rejection. [`llvm_numeric_comparisons`](llvm_numeric_comparisons.py) exercises same-type comparisons, contextual literals, exact equality across types and explicit conversion at O0–O3. Cases include both operand orders, integer limits, adjacent floats, signed zero, nested tuples, guard failure and operand evaluation order. Invalid nonfinite inputs must leave the result slot untouched.

[`numeric_division`](numeric_division.py) checks the type of `/` in ordinary expressions, guards and imported calls. [`llvm_numeric_division`](llvm_numeric_division.py) compares binary32 and binary64 quotients with an independent integer calculation at O0–O3. It checks signed zeros, gradual underflow, overflow, evaluation order, failed guards, exception handlers, cleanup and unchanged output slots on failure.

[`llvm_integer_division`](llvm_integer_division.py) compares `div` and `rem` against unbounded integer arithmetic at O0–O3. It checks both signs, zero divisors, all machine widths from 8 to 128 bits, the minimum signed integer divided by −1, products up to 2048 bits, checked conversions and unchanged output on failure. It also links scalar calls under ThinLTO and full LTO without compiler-rt and compares ordinary object bytes. [Resource tests](llvm_resources.cpp) count releases on success, `badarith` and `integer_limit`. [Proof obligations](obligations.py) require a positive natural divisor for both operations.

[`llvm_guards`](llvm_guards.py) distinguishes normal false results from exceptions in function clauses, `if`, `case`, `of` and `catch`. It also checks strict and short-circuit operators, nested `after` blocks and unchanged output slots at O0–O3. [Control-flow checks](flow.cpp) follow the corresponding exception edges. [Heap tests](heap_updates/cell_select_native.cpp) count writes and releases on both normal and exceptional exits. [Resumption tests](llvm_catch.py) cover exceptions in guards evaluated after message delivery and a second wait inside the handler.

## Exception propagation

[`llvm_exception_values`](llvm_exception_values.py) runs [non-tail `try` and operand failures](llvm_exceptions/values.ebi) at O0–O3. It checks status codes, untouched result storage, scalar and tuple joins, checked numeric domains, cross-module calls and unhandled errors in pure functions. At O2 and O3 it compares the instruction bytes of two protected divisions with their explicit zero-check equivalents.

[`llvm_exception_waits`](llvm_exception_waits.py) runs [resumable expressions](llvm_exceptions/resume.ebi) in both scheduling modes. The driver records message order, distinct result slots, releases under a one-byte quota, cancellation, and process stack counters. The test checks the LLVM frame stores and reloads, zero copied wait bytes, and one static yield per source step for repeated protected divisions with a wait in the body or cleanup.

```sh
ctest --preset clang -R '^(llvm_exception_values|llvm_exception_waits|llvm_error_atoms|llvm_after|llvm_catch)$'
```

## Standalone execution

[Process groups](process_groups.cpp) and [compiled process programs](llvm_processes.py) exercise cooperative scheduling in independent concurrent groups. The host records the creating worker, one-time claim, published PID and local order for each process. Tests check overlapping lifetimes, parent and child messages, selective receive, repeated yields, a failed child, quota limits, stale PIDs, nested spawns, cancellation, owner-only cleanup and failure before publication. An idle group cannot take work from another. The standalone comparison repeats the source cases across optimization levels and verifies the fixed ownership and work stealing fields of the link report.

On a Linux x86-64 native build, run `ctest --preset native -R 'standalone|llvm_cell_waits|process_groups|llvm_processes' --output-on-failure`. [Standalone programs](../docs/standalone.md) are compared with ordinary hosts across all four optimization levels. Tests check entry selection, scalar formats, exceptions, linked dependencies, execution without the toolchain, cancellation, quotas, stack selection, live roots and ownership. Recheck altered, mixed or incomplete publications without running a submitted program. The cell tests also use the IR probe to check that each resumed operation belongs to its original source and to the callback actually registered with the runtime.

## Length specialization, recursive waits and host optimization

- Run `ctest --preset rocq -R 'specialize_indices|llvm_index_specialization' --output-on-failure` for [the integer vector profile](../docs/index-specialization.md). These tests compare proof obligations, ordinary and specialized targets, and native results including overflow.
- Run `ctest --preset native -R 'llvm_recursive_waits|llvm_wait_graph|control_flow' --output-on-failure` for non-tail recursion across a mandatory yield, bounded native stack use, cancellation and receive failure.
- Run `ctest --preset native -R 'llvm_entry_|llvm_cpu_|llvm_lto|llvm_pgo|llvm_dispatch_profile|entry_measurement|cpu_measurement|pgo_measurement|pgo_dispatch_measurement' --output-on-failure` for [host contracts, dispatch and link optimization](../docs/native-optimization.md). LLVM bitcode, object files, linked calls and the independently regenerated batch are checked separately. CMake detects the LLVM 21 profile runtime through Clang. Without that archive `llvm_pgo` and `llvm_dispatch_profile` still check generation and invalid options. Training, use, `pgo_measurement` and `pgo_dispatch_measurement` require the archive. The last test times the same dispatched reduction and cross-module calculation across all three link modes with and without profiling.

### Rebuild the same artifacts with different Ebi binaries

Run [the cross-build check](llvm_reproducible.py) manually from the repository root. Use the same checkout, LLVM 21.1 release, Linux x86-64 target and [pinned Rocq installation](../docs/rocq.md#building-from-a-clean-directory) for every build. The profile tests require `clang++-21`, `llvm-profdata-21` and the matching compiler-rt profile archive. Set `PGO_RT` to the archive path if Clang's resource directory does not contain it.

```sh
for preset in native gcc no-gc llvm asan
do
    cmake --preset "$preset"
    cmake --build --preset "$preset" --target ebi --parallel 2
done
export EBI_ROCQ="$PWD/build/rocq-pure/bin/rocq"
export EBI_ROCQCHK="$PWD/build/rocq-pure/bin/rocqchk"
PGO_RT=${PGO_RT:-"$(clang++-21 -print-resource-dir)/lib/linux/libclang_rt.profile-x86_64.a"}
out=$(mktemp -d build/cross-builds.XXXXXXXX)
python3 -B tests/llvm_reproducible.py --out "$out" --runtime "$PGO_RT" \
    --native build/native/ebi --gcc build/gcc/ebi --no-gc build/no-gc/ebi \
    --llvm build/llvm/ebi --asan build/asan/ebi
```

Use a new or empty `--out` directory for each run. For a two-build comparison, keep `--native` as the reference and supply one other compiler, for example `--gcc`. Only `--llvm` denotes a build without runtime support. It must reject both process examples with the expected diagnostics and leave no partial batch.

The 22 batches cover length specialization, fixed entry contracts with local and cross-module helpers, staged and fused numeric sequences, recursive waits, receive failure, CPU dispatch, dispatch with both LTO modes, and profile generation and use for ordinary objects, ThinLTO and full LTO. The [native host](llvm_pgo/host.cpp) trains one shared profile per link mode and checks the optimized result on separate inputs. Repeat all three training and use pairs with the [dispatch driver](llvm_lto_dispatch/driver.cpp), which checks CPU selection, floating-point rounding and the reduction bounds.

The driver compares every requested file byte for byte. Each compiler also runs `--verify-only` on the 14 LTO or profile batches built by `--native`. The [read-only checks](../spec/11-runtime-interop.md#rebuilding-a-batch-with-another-compiler-build) compare contents, inodes and modification times before and after replay. A second compiler must reject changed options and a copy missing a bitcode member.

Inspect `$out/cross-builds.json` for compiler versions and hashes, source and profile digests, options, output hashes, successful replays and expected rejections. `$out/commands.log` retains commands, elapsed times, host output and diagnostics even if a check fails. The original files remain under `$out/<batch>/<build>/` for inspection.

## Numeric sequences and exceptions

Run `ctest --preset native -R 'sequence_plan|llvm_sequences|llvm_error_atoms' --output-on-failure` to compare [staged and fused loops](../docs/arrays.md#running-a-native-reduction). The planner tests use real erased programs and altered IR. Native tests compare callback order, mailbox traces, checked lookups, empty inputs, ordered floats, signed sums, explicit allocations and resource cleanup. They inspect the loop bodies and temporaries before LLVM optimization and check object imports after code generation. The atom tests distinguish exceptions from returned error tags, including across checked calls, and protect unused result slots against accidental reads.

## Rocq and Iris tests

Follow the [pinned toolchain instructions](../tools/rocq/README.md) to set up the proof-only or full configuration. Configure and build the corresponding preset, then run `ctest --preset rocq` or `ctest --preset iris`. Both presets select tests by label. To run the full regression suite, including the standard tests, use `ctest --test-dir build/ri-iris --output-on-failure -j4`.

- `rocq` adds [54 cases with the normalization cache both enabled and disabled](verification/README.md), independent counterexamples, source and theorem audits, and tests for models, erasure, interfaces, and native indexing. The `rocq_erasure` test uses native object files to check effectful arguments. The `rocq_publication` test includes cases that must preserve previous models and artifacts after a failure.
- `iris` adds tests for capacity and cleanup, storage and updates, contract inputs, and [comparisons between Iris and native quotas](rocq_native.py). Run this group alone with `ctest --test-dir build/ri-iris -L '^iris$' --no-tests=error -j2`. The proof-only configuration also runs numerical comparisons with `reserve_runtime`.
- Set `EBI_ROCQ` and `EBI_ROCQCHK` to select the command-line tools. CTest uses the `EBI_ROCQ_ROOT` value from configuration time. Configurations with proof tests disabled skip the kernel verification suite.

## Pre-V1.1 regression cases

The suite counts each of the 24 original regression cases once. It checks the original source, diagnostics, generated models and supported native entries. Unsupported representations in separate boundary tests must produce a specific diagnostic and leave earlier artifacts intact.

| CTest | Checks |
|---|---|
| `frontend` | Core, erasure, arity limits for ordinary modules, and the native `demo` result of `42`. Three other ordinary examples exercise representations that LLVM lowering does not yet support |
| `static` | Source locations, diagnostics, and publication status for 11 counterexamples, including incorrect use of reflexivity and a missing premise for subtraction |
| `dependent` | 13 original positives. Two ordinary programs, two total callbacks, four tuple comparisons, two guarded indices using the host adapter and three arithmetic definitions. The eight callback, tuple and index cases all require actual proof and native execution |
| `proofs` | Global assumptions and `rocqchk` results for 14 theorems in the [independent reference model](repair/Model.v) |
| `examples` | All six model values in the [model guide](../docs/rocq.md#model-examples), plus rejection of model evaluation for the non-total client |

`tests/test.py` saves tool versions, inputs, expectations, commands, exit statuses, and output in `Testing/ebi/<suite-name>/report.json` under the working directory. To rerun just `static` and `dependent`, run `python3 -B ../../tests/test.py repair ./ebi` from the build directory. When running the script directly, specify the Rocq tools as described above or add them to `PATH`.

The additional `llvm_host_integer` and `guarded_indices` suites check status and slot handling, arbitrary signed 128-bit responses, distinct calls, source evaluation order and object replay. `llvm_self_send` exercises the original two-receive callback under both scheduling policies.

## Variant and verification tests

- [Tuple collection](../docs/tuple-expansion.md#proving-collection-for-arbitrary-lengths) has source and malformed expansion tests (`tuple_law_requests`, `tuple_law_expansion`), induction and package tests (`rocq_tuple_all`, `rocq_tuple_interfaces`) and a linked comparison of `all` and `sequence` (`llvm_tuple_expansion`, `rocq_tuple_native`).

- [Lawful instances](../docs/rocq.md#interface-laws) have separate tests for source requests (`law_requests`), proof statements and rejected instances (`rocq_laws`), package replay (`rocq_law_interfaces`) and linked calls (`rocq_law_native`, `rocq_derived`). `llvm_closures` exercises local captures and derived operations without a law request.
- [Native and release checks](verification/README.md#native-and-release-checks) cover the original runnable programs (`rocq_native_sources`), fresh installation profiles and recovery (`release_plain`, `release_pure`, `release_iris`).

- [Native aggregates](llvm_aggregates.py) check public and private calls, declaration order at 256 and 257 constructors, [instantiated unions](variants/aggregate_domains.ebi), [computed tags and evaluation order](variants/aggregate_heads.ebi), nested tuples, disjoint payloads, record identity, success-only writes, self and mutual tail calls, and interface replay. The [layout tests](layout.cpp) also cover both sides of the 65,536-constructor boundary. Runtime builds also exercise [suspension and resumption](variants/aggregate_wait.cpp) after the host overwrites its inputs.
- [Integer domains](llvm_integer_domains.py) check external membership, signed and unsigned widths through 128 bits, interval gaps, common limits for split unbounded domains, arithmetic errors, and the absence of redundant private checks in LLVM IR and machine code. [Native laws](rocq_law_native.py) also exercise ordered exclusions followed by a private option return.
- [VM01–VM15](../docs/variants.md) cover typed shapes, local selections, private ABI choices, generic bind dispatch, tag fusion, exceptions and waits. `variant_audit` checks malformed IR separately from source tests.
- `rocq_callbacks`, `rocq_tuples`, `rocq_vectors`, `rocq_sigma`, `rocq_payload` and `rocq_families` check the model and original obligations. `rocq_callback_interfaces` and `rocq_dependent_interfaces` repeat these checks using only embedded definitions.
- `memory_replay` runs with both proof tools unavailable. `iris_memory_interfaces` and `iris_memory_batch` check fresh proofs through imports, requirements, re-exports and shared dependencies. `verified_multi_update` binds two independent memory proofs to a single verified load. `iris_read_at`, `iris_write_at`, `iris_write_mut`, `iris_slice_put` and `iris_cell_after` check their source models. `llvm_read_at`, `llvm_write_at`, `llvm_write_mut`, `llvm_slice_put` and `llvm_cell_after` run separate native and fault-injection tests.

## Automatic effect inference

Cases FX01–FX16 extend the original acceptance matrix. See the [examples](../docs/contracts.md#inferred-effects) for individual summaries or run all four suites together.

```sh
ctest --preset clang --no-tests=error --output-on-failure -R '^(effects|effect_resources|effect_purity|effect_interfaces)$'
```

| Test | Checks |
|---|---|
| [effects](effects.py) | FX01–09 cover message order, short-circuit evaluation, exceptions, explicit monads, callback substitution, static fields, convergence for recursive functions, and child processes |
| [effect_resources](effect_resources.py) | FX10–11 cover ownership and cleanup traces, transfers through named and anonymous functions, and preservation of two mailbox reads across erasure |
| [effect_purity](effect_purity.py) | FX12–13 cover purity, termination, suspension, external calls, and nested callbacks. The suite also rechecks the union type in FX08 |
| [effect_interfaces](effect_interfaces.py) | FX14–16 cover immediate and deferred effects, functions passed to callbacks, specialization, version migration, conflicts with retained packages, and rollback of an entire batch |

In the `native` configuration, [`native_library`](native_library.py) compares a separately published v2 interface with the interface included in a native build. It runs resource transfer and quota failure cases at `-O0` and `-O3`.

## Typed heap and updates

The [runnable examples](../docs/heap-updates.md) explain which properties the tests check in the source, checked interfaces, object files, and memory theorems. From the repository root, run the commands that match your configuration.

```sh
ctest --preset native -R '^(heap_updates|maybe_names|update_contracts|storage_lowering|retained_cells|target_publication)$'
ctest --preset native -R '^(llvm_cells|llvm_updates|linked_updates|native_resources|native_abi_mutations)$'
ctest --preset iris -R '^(version_evidence|iris_storage|iris_storage_cases|iris_cell_replace)$'
```

- [`maybe_names`](maybe_names.py) checks records, fields, and qualified functions named after 14 control keywords. It checks how the parser distinguishes ordinary calls from blocks.
- [`heap_updates`](heap_updates.py) checks diagnostic locations with the normalization cache enabled and disabled. Cases include hidden alias arguments, unresolved generics, equal-width payloads, missing permissions, and nested record identity. It also checks native object files and ABIs for six modules.
- [`version_evidence`](version_evidence.py) uses Rocq to compare the original obligations for `:=` with those for explicitly named new bindings. Cases cover successive updates, old aliases, vector lengths, mismatched conditions, and a disabled cache.
- [`update_contracts`](update_contracts.py) rechecks v3 packages and the provenance of imports. It selects concrete instances through both direct calls and callbacks after removing the provider source. It modifies fields, the origin of return values, operations, and ABIs to check diagnostics and batch rollback.
- [`retained_cells`](retained_cells.py) compares rebuilt modules, all header dependencies, and copies within packages. [`target_publication`](target_publication.py) checks optional files, replacements before publication, retained batches, and conflicting model filenames.
- [`linked_updates`](linked_updates.py) calls into a single-module LLVM shared library on native Linux x86-64 builds with sanitizers disabled. It verifies that the compiler refuses to publish test libraries or modified images. The static counterexamples for `test_llvm_probe --verify-link-code` supply only an object file and a shared library. They modify the actual call displacement or the instructions in a function. The tests never execute modified images.
- [`llvm_cells`](llvm_cells.py) runs [branch selection](heap_updates/cell_select.ebi), [generic payloads](heap_updates/cell_payloads.ebi), checked programs, and separately imported providers at all four optimization levels. The [native host](heap_updates/cell_payloads_native.cpp) checks all machine formats, nested records, active alternatives, fixed and empty arrays, simultaneous specialization of array length and element type, copy counts, quota boundaries and cleanup. The suite also modifies descriptors, operations, and ELF files. [`llvm_updates`](llvm_updates.py) adds independently compiled IR counterexamples and checks error exits, storage serial numbers, and actual copy counts.
- [`llvm_cell_waits`](llvm_cell_waits.py) follows owners and independent array snapshots through yields, receives, waiting calls and cancellation in both stack modes. The cases include distinct reads of the same object and overlapping fields of tagged alternatives. The [frame checks](llvm_frames.py) compare reported image offsets with the actual read destinations and resumed field addresses. [`rocq_families`](rocq_families.py) checks the [generic finite declarations](rocq/finite.ebi), including the unused arms, with Rocq and exercises the compiled constructors.
- [`storage_lowering`](storage_proof.cpp) modifies checked events, cleanup, and erasure results and rereads the [example manifests](../examples/heap) without invoking a prover. [`iris_storage` and `iris_cell_replace`](rocq_storage.py) run the prover and recheck the proofs with the kernel. [`iris_storage_cases`](rocq/StorageCases.v) checks concrete transitions and impossible observations.

The [production runtime review](runtime_review.py) verifies the reviewed build configuration. The [runtime binding checks](runtime_binding.py) verify the final loaded instance. The [verified update tests](verified_updates.py) check proofs, artifacts, the actual ABI, failure counters, and read-only revalidation in the same batch. By default, the single-module tests run one optimization level for each of five update kinds. `verified_update_offset` checks `write-at-v1` on a buffer with initialization gaps. The full matrix also requests each guarantee separately. `llvm_updates` changes the offset, length, address checks, owner, and cleanup in IR before and after optimization, then checks the recompiled objects independently. Separate cases cover multiple modules. To run the full matrix below, install the full toolchain as described in the [Rocq instructions](../docs/rocq.md) and use a [reviewed configuration](../docs/heap-updates.md#checked-update).

```sh
cmake --preset native -DEBI_TEST_ROCQ=ON -DEBI_TEST_IRIS=ON -DEBI_ROCQ_ROOT="$PWD/build/rocq"
cmake --build --preset native --parallel 4
EBI_TEST_UPDATE_MATRIX=1 ctest --test-dir build/native -R '^verified_update_' --output-on-failure
```

## Native buffers, arenas, and cleanup

For [exclusive byte slices](../docs/arrays.md#exclusive-byte-views), run `ctest --preset native -R 'mutable_slice|slice_intervals|slice_loans|backend$' --output-on-failure`. The checker tests include 97 source cases and compare 3,120 pairs of byte ranges and accesses against explicit byte sets. The checked interface tests change the declared permission, effect and source body independently and verify publication rollback. The native host observes 12,603 calls per optimization and inlining configuration, including failed writes, quota changes and owner cleanup. Two altered helpers must fail the comparison. The backend test builds a separate module that reads a byte through an exclusive parameter without ever creating a slice of its own.

The [static initialization tests](initialization.py) check writes in multiple segments, nested projections, branches, exceptions, argument passing, and the precedence of bounds errors. The [memory placement tests](placement_memory.py) and [interface transfer tests](placement_interfaces.py) check zeroing, readable ranges, quotas, faults, older packages, and transfer order at all four optimization levels. Each level also runs the [placement example](../examples/heap/placement.ebi) to verify that `assemble/0` produces `<<"EBI">>` with a 5-byte quota and that the runtime reclaims the arena when the quota is one byte smaller. The `placement_stack`, `placement_slices`, and `placement_gc` tests check stack placement, borrow lifetimes, and movable literals, respectively.

```sh
ctest --preset native -R '^(initialization|placement_.*)$'
ctest --preset no-gc -R '^(placement_gc|native_gc_symbols)$'
ctest --preset llvm -R '^(initialization|placement_gc)$'
```


[`drops`](drops.py) tracks borrows, transfers, and cleanup plans for normal and exceptional exits in checked source. [`transfers`](transfers.py) checks allocation reports and native execution for direct transfers. The [native resource tests](../src/runtime/tests/) cover shared quotas, fault injection, region exit, process destruction, and the ABI. The `llvm_resources` test checks these operations in actual object files. The [waiting owner](llvm_inputs/owned_wait.ebi) case checks cleanup of two transferred buffers when the first frame cannot be allocated and after a successful resumption. See the [runtime documentation](../src/runtime/README.md) for quota and error rules.

## Process stacks, native stacks, and waits

Run these commands from the repository root on Linux x86-64. See the [native stack documentation](../docs/native-stack.md) for details.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
ctest --preset native --output-on-failure -R '^(suspension|stack_.*|frame_audit|llvm_(stack.*|resident|slots|layers|views|receive|await|yield|cooperate|reschedule|wait_graph|after|catch|resources)|placement_gc|standalone_runtime|native_.*)$'
```

| Test | Main checks |
|---|---|
| `suspension`, `stack_plan` | Direct and indirect calls and recursion after erasure, conditions that rule out suspension, origins of local values, and mutually exclusive ways to construct a value in a result slot |
| `native_stack`, `native_stack_bounds`, `frame_audit` | Quotas, alignment, execution on the same worker thread, physical bounds, rejection of alternate stacks, upper bounds on frame sizes in ELF files, and unverified calls |
| `llvm_stack`, `llvm_slots`, `llvm_stack_arrays` | All pairs of byte values, caller slots, mutual tail calls, fixed-capacity arrays and buffers, and rollback on error |
| `llvm_layers` | Sharing a synchronous guarantee through two layers of functions without local slots, independent stack selection in the inner function when the outer function falls back, and cleanup and status codes on exit before the inner allocation |
| `stack_contracts` | `zero_alloc` declarations, control functions without declarations, and rejection of IR and ELF files modified to include extra calls |
| `native_mailbox`, `native_invoke`, `llvm_receive`, `llvm_await` | Selective receive, timeouts, resumption across functions on the owning fiber, rejection of remote resumption, cancellation, failure to allocate wait records, and preservation of the last successful artifacts |
| `llvm_after`, `llvm_catch` | Pending values and errors, cleanup before rethrowing, construction of a new result within the original quota, and further suspension while handling an error |
| `llvm_cooperate`, `llvm_yield`, `llvm_reschedule` | The same result for [two voluntary yields](../examples/stack/cooperate.ebi), local LLVM resumption after foreign entry is denied, self and mutual tail recursion, peak slot usage in bytes, and wait record sizes over 1, 10,000, and 100,000 iterations |
| [`llvm_wait_graph`](llvm_wait_graph.py) | An independent reachability matrix for 218 call graphs involving waits, including self-calls, parallel edges, subcycles that can bypass a yield, and calls outside tail position. The test checks transfer information line by line for accepted cases |
| `native_views`, `llvm_views` | Identical contents in registered read-only slices before and after relocation, root protection while waiting, address lookup after resuming on the owning fiber, and reclamation on exit according to pinning state |
| [`llvm_stack_routes`](llvm_stack_routes.py) | Shared helpers, mutual tail recursion, actual spawned children, waiting parents and independently selected synchronous child placement at O0 through O3 |
| `native_resident`, [`llvm_resident`](llvm_resident.py) | Frame identity, mixed host and resident waits, registration without new allocations, a 51-frame chain, reuse, cancellation and segment growth failure |
| [`standalone_runtime`](standalone_runtime.py) | A [cross-module call](standalone_runtime/interval/launch.ebi) on each side of a yield. The outer pair survives in process storage. The [helper](standalone_runtime/interval/worker.ebi) may use native storage for its own result slot. Compare both hosts on success, cancellation and quota failure. |
| [`placement_gc`](placement_gc.py) | Move a rooted object while [the caller](placement_gc/rooted.ebi) retains a pair and a scalar. Switch grants in both directions and check the bytes written after resumption, cleanup and quota failure. |
| `stack_measurement`, `stack_calls` | Linked calls, computed results, stack and frame counts, and timing fields with the production runtime. See the [full measurement instructions](../benchmarks/native/stack/README.md) |

Each LLVM integration test creates its own directory matching `build/native/aot-*/`. Example reports include `aot-receive/receive.json`, `aot-catch/catch.json`, and `aot-slots/slots.json`. Native C ABI logs go to `build/native/src/runtime/tests/`. The `native_stack_bounds` test requires ucontext and skips stack switching under ASan. Enabling ASan and UBSan instruments the compiler, linked runtime, and related drivers. Object files generated by Ebi still use the standard LLVM pipeline.

## Additional tests for dependent propositions

The `field_evidence` test uses [fieldlib.ebi](fieldlib.ebi) to check evidence for container lengths, element bounds, and field forwarding. Models and command output go to `Testing/ebi/field_evidence/` in the build directory. The `fin_domains` test checks finite indices and multiple upper bounds, including definitions and calls with preceding evidence parameters. The `fin_projections` test checks tags, containers, and branch merges. The `indexed_entries` test checks restrictions on ordinary entry points and erased indices.

The suite runs the [54 source propositions](verification/README.md) once with the cache enabled and once with it disabled. It checks Rocq and Core output and exit statuses. The `llvm_aot` and `llvm_aot_proofs` tests write results to `aot-evidence/results.json` and `aot-proof-evidence/results.json`, respectively. See [implementation and verification coverage](../docs/status.md) for a mapping of other topics to CTest names.
