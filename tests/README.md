# Ebi regression and native execution tests

Follow the [build instructions](../README.md) to set up Linux x86-64, LLVM 21.1, and the build tools. Run these commands from the repository root. The `native`, `clang`, and `gcc` presets include the native resource runtime by default. Use `llvm` to test computation and rejection paths with the runtime disabled.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
ctest --preset native --parallel 3
```

The standard tests cover the frontend, LLVM, and native execution. They include `proof_evidence`, `memory_lowering`, and `storage_lowering`, which run without an external verifier. The `backend` test compares the object files and reports from the default build with those from a build that explicitly selects LLVM. It also checks interface publication, rollback on failure, and concurrent reads and writes. The `backend_order` test checks the order of capability checks and artifact verification.

## Rocq and Iris tests

Follow the [pinned toolchain instructions](../tools/rocq/README.md) to set up the proof-only or full configuration. Configure and build the corresponding preset, then run `ctest --preset rocq` or `ctest --preset iris`. Both presets select tests by label. To run the full regression suite, including the standard tests, use `ctest --test-dir build/ri-iris --output-on-failure -j4`.

- `rocq` adds [54 cases with the normalization cache both enabled and disabled](verification/README.md), independent counterexamples, source and theorem audits, and tests for models, erasure, interfaces, and native indexing. The `rocq_erasure` test uses native object files to check effectful arguments. The `rocq_publication` test includes cases that must preserve previous models and artifacts after a failure.
- `iris` adds tests for capacity and cleanup, storage and updates, contract inputs, and [comparisons between Iris and native quotas](rocq_native.py). Run this group alone with `ctest --test-dir build/ri-iris -L '^iris$' --no-tests=error -j2`. The proof-only configuration also runs numerical comparisons with `reserve_runtime`.
- Set `EBI_ROCQ` and `EBI_ROCQCHK` to select the command-line tools. CTest uses the `EBI_ROCQ_ROOT` value from configuration time. Configurations with proof tests disabled skip the kernel verification suite.

## Pre-V1.1 regression cases

The suite counts each of the original 24 regression cases once and records both the original expectations and what the compiler can verify today. For valid programs that the compiler cannot yet fully translate, it must report `E_ROCQ_UNSUPPORTED` and preserve previous artifacts. These cases do not count as successful proofs.

| CTest | Checks |
|---|---|
| `frontend` | Core, erasure, arity limits for ordinary modules, and the native `demo` result of `42`. Three other ordinary examples exercise representations that LLVM lowering does not yet support |
| `static` | Source locations, diagnostics, and publication status for 11 counterexamples, including incorrect use of reflexivity and a missing premise for subtraction |
| `dependent` | Of the 13 original positive cases, 2 check ordinary semantics and 3 check arithmetic proofs and native results. The compiler must currently reject 8 cases involving higher-order functions, tuples, or guards with an explicit diagnostic |
| `proofs` | Global assumptions and `rocqchk` results for 14 theorems in the [independent reference model](repair/Model.v) |
| `examples` | The `arithmetic` and `properties` models both return `42`. Five other examples check the current translation limits individually |

`tests/test.py` saves tool versions, inputs, expectations, commands, exit statuses, and output in `Testing/ebi/<suite-name>/report.json` under the working directory. To rerun just `static` and `dependent`, run `python3 -B ../../tests/test.py repair ./ebi` from the build directory. When running the script directly, specify the Rocq tools as described above or add them to `PATH`.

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
- [`heap_updates`](heap_updates.py) checks 159 counterexamples with the normalization cache enabled and disabled. It also checks native object files and ABIs for six modules. The native suites below exercise actual updates and failures.
- [`version_evidence`](version_evidence.py) uses Rocq to compare the original obligations for `:=` with those for explicitly named new bindings. Cases cover successive updates, old aliases, vector lengths, mismatched conditions, and a disabled cache.
- [`update_contracts`](update_contracts.py) rechecks v3 packages and the provenance of imports. It modifies fields, the origin of return values, operations, and ABIs to check diagnostics and batch rollback.
- [`retained_cells`](retained_cells.py) compares rebuilt modules, all header dependencies, and copies within packages. [`target_publication`](target_publication.py) checks optional files, replacements before publication, retained batches, and conflicting model filenames.
- [`linked_updates`](linked_updates.py) calls into a single-module LLVM shared library on native Linux x86-64 builds with sanitizers disabled. It verifies that the compiler refuses to publish test libraries or modified images. The static counterexamples for `test_llvm_probe --verify-link-code` supply only an object file and a shared library. They modify the actual call displacement or the instructions in a function. The tests never execute modified images.
- [`llvm_cells`](llvm_cells.py) runs [branch selection](heap_updates/cell_select.ebi), checked programs, and separately imported providers at all four optimization levels. It also modifies descriptors, operations, and ELF files. [`llvm_updates`](llvm_updates.py) adds independently compiled IR counterexamples and checks error exits, storage serial numbers, and actual copy counts.
- [`storage_lowering`](storage_proof.cpp) modifies checked events, cleanup, and erasure results and rereads the [example manifests](../examples/heap) without invoking a prover. [`iris_storage` and `iris_cell_replace`](rocq_storage.py) run the prover and recheck the proofs with the kernel. [`iris_storage_cases`](rocq/StorageCases.v) checks concrete transitions and impossible observations.

The [production runtime review](runtime_review.py) verifies the reviewed build configuration. The [runtime binding checks](runtime_binding.py) verify the final loaded instance. The [verified update tests](verified_updates.py) check proofs, artifacts, the actual ABI, failure counters, and read-only revalidation in the same batch. By default, the single-module tests run one optimization level for each of four update kinds. Separate cases cover multiple modules. To run the full matrix below, install the full toolchain as described in the [Rocq instructions](../docs/rocq.md) and use a [reviewed configuration](../docs/heap-updates.md#checked-update).

```sh
cmake --preset native -DEBI_TEST_ROCQ=ON -DEBI_TEST_IRIS=ON -DEBI_ROCQ_ROOT="$PWD/build/rocq"
cmake --build --preset native --parallel 4
EBI_TEST_UPDATE_MATRIX=1 ctest --test-dir build/native -R '^verified_update_' --output-on-failure
```

## Native buffers, arenas, and cleanup

The [static initialization tests](initialization.py) check writes in multiple segments, nested projections, branches, exceptions, argument passing, and the precedence of bounds errors. The [memory placement tests](placement_memory.py) and [interface transfer tests](placement_interfaces.py) check zeroing, readable ranges, quotas, faults, older packages, and transfer order at all four optimization levels. Each level also runs the [placement example](../examples/heap/placement.ebi) to verify that `assemble/0` produces `<<"EBI">>` with a 5-byte quota and that the runtime reclaims the arena when the quota is one byte smaller. The `placement_stack`, `placement_slices`, and `placement_gc` tests check stack placement, borrow lifetimes, and movable literals, respectively.

```sh
ctest --preset native -R '^(initialization|placement_.*)$'
ctest --preset no-gc -R '^(placement_gc|native_gc_symbols)$'
ctest --preset llvm -R '^(initialization|placement_gc)$'
```


[`drops`](drops.py) tracks borrows, transfers, and cleanup plans for normal and exceptional exits in checked source. [`transfers`](transfers.py) checks allocation reports and native execution for direct transfers. The [native resource tests](../src/runtime/tests/) cover shared quotas, fault injection, region exit, process destruction, and the ABI. The `llvm_resources` test verifies these operations in actual object files. See the [runtime documentation](../src/runtime/README.md) for quota and error rules.

## Process stacks, native stacks, and waits

Run these commands from the repository root on Linux x86-64. See the [native stack documentation](../docs/native-stack.md) for details.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
ctest --preset native --output-on-failure -R '^(suspension|stack_.*|frame_audit|llvm_(stack.*|slots|layers|views|receive|await|yield|cooperate|reschedule|wait_graph|after|catch)|native_.*)$'
```

| Test | Main checks |
|---|---|
| `suspension`, `stack_plan` | Direct and indirect calls and recursion after erasure, conditions that rule out suspension, origins of local values, and mutually exclusive ways to construct a value in a result slot |
| `native_stack`, `native_stack_bounds`, `frame_audit` | Quotas, alignment, execution on the same worker thread, physical bounds, rejection of alternate stacks, upper bounds on frame sizes in ELF files, and unverified calls |
| `llvm_stack`, `llvm_slots`, `llvm_stack_arrays` | All pairs of byte values, caller slots, mutual tail calls, fixed-capacity arrays and buffers, and rollback on error |
| `llvm_layers` | Sharing a synchronous guarantee through two layers of functions without local slots, independent stack selection in the inner function when the outer function falls back, and cleanup and status codes on exit before the inner allocation |
| `stack_contracts` | `zero_alloc` declarations, control functions without declarations, and rejection of IR and ELF files modified to include extra calls |
| `native_mailbox`, `native_invoke`, `llvm_receive`, `llvm_await` | Selective receive, timeouts, resumption across functions and threads, cancellation, failure to allocate wait records, and preservation of the last successful artifacts |
| `llvm_after`, `llvm_catch` | Pending values and errors, cleanup before rethrowing, construction of a new result within the original quota, and further suspension while handling an error |
| `llvm_cooperate`, `llvm_yield`, `llvm_reschedule` | The same result for [two voluntary yields](../examples/stack/cooperate.ebi), LLVM resumption across threads, self and mutual tail recursion, peak slot usage in bytes, and wait record sizes over 1, 10,000, and 100,000 iterations |
| [`llvm_wait_graph`](llvm_wait_graph.py) | An independent reachability matrix for 218 call graphs involving waits, including self-calls, parallel edges, subcycles that can bypass a yield, and calls outside tail position. The test checks transfer information line by line for accepted cases |
| `native_views`, `llvm_views` | Identical contents in registered read-only slices before and after relocation, root protection while waiting, address lookup after resuming on another thread, and reclamation on exit according to pinning state |
| `stack_measurement` | Quick checks of results, stack usage, and measurement fields with the production runtime. See the [steps to rerun the full comparison](../benchmarks/native/stack/README.md) |

Each LLVM integration test creates its own directory matching `build/native/aot-*/`. Example reports include `aot-receive/receive.json`, `aot-catch/catch.json`, and `aot-slots/slots.json`. Native C ABI logs go to `build/native/src/runtime/tests/`. The `native_stack_bounds` test requires ucontext and skips stack switching under ASan. Enabling ASan and UBSan instruments the compiler, linked runtime, and related drivers. Object files generated by Ebi still use the standard LLVM pipeline.

## Additional tests for dependent propositions

The `field_evidence` test uses [fieldlib.ebi](fieldlib.ebi) to check evidence for container lengths, element bounds, and field forwarding. Models and command output go to `Testing/ebi/field_evidence/` in the build directory. The `fin_domains` test checks finite indices and multiple upper bounds, including definitions and calls with preceding evidence parameters. The `fin_projections` test checks tags, containers, and branch merges. The `indexed_entries` test checks restrictions on ordinary entry points and erased indices.

The suite runs the [54 source propositions](verification/README.md) once with the cache enabled and once with it disabled. It checks Rocq and Core output and exit statuses. The `llvm_aot` and `llvm_aot_proofs` tests write results to `aot-evidence/results.json` and `aot-proof-evidence/results.json`, respectively. See [implementation and verification coverage](../docs/status.md) for a mapping of other topics to CTest names.
