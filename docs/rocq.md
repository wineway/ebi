# Verifying Ebi programs with Rocq

Ebi uses Rocq to verify [source propositions and total function definitions](proofs.md). To verify memory operations, select one Iris contract with `--verify-memory`. LLVM generates native objects and ABI reports. For ordinary programs with no outstanding proof obligations, the compiler skips the proof tools unless you request a model or memory contract. Running a compiled program requires no proof tools.

This page covers [tests you can rerun](#testing) and the [first verification results](#first-results). The RI0–RI9 work packages track the full scope and remaining work. See the [implementation status](status.md) for current coverage.

## Building from a clean directory

Use the [C++ and LLVM build environment](../README.md) and the [pinned RI2 toolchain](../tools/rocq/README.md). The current binary packages target Linux x86-64 and provide Rocq and its standard library at version 9.2.0, plus OCaml 5.5.2. The full installation also includes Iris 4.5.0 and std++ 1.13.0. Choose one of the two configurations and install it under the project's build directory.

For pure propositions, you can omit Iris and std++. Run these commands from the project root.

```sh
python3 -B tools/rocq/toolchain.py install build/rocq-pure --pure
cmake --preset rocq
cmake --build --preset rocq --parallel 4
build/ri-pure/ebi verify examples/arithmetic.ebi --prover rocq --model
ctest --preset rocq
```

Use the full installation for memory contracts. The remaining examples use these paths.

```sh
python3 -B tools/rocq/toolchain.py install build/rocq
cmake --preset iris
cmake --build --preset iris --parallel 4
export EBI_ROCQ="$PWD/build/rocq/bin/rocq"
export EBI_ROCQCHK="$PWD/build/rocq/bin/rocqchk"
EBI="$PWD/build/ri-iris/ebi"
```

For an existing installation, set `-DEBI_ROCQ_ROOT=/absolute/path`. CMake verifies the installation when you enable Rocq tests. When you run the compiler directly, the environment variables take precedence over the CMake paths. Use both tools from the same verified installation. The tools and plugins remain part of the trusted computing base. Each verification run checks the version output of both tools and the dependencies of the newly generated artifacts. To recheck every file in the tools and installed libraries, run `python3 -B tools/rocq/toolchain.py verify build/rocq`.

## Arithmetic and evidence

`check`, `verify`, and `build` all check outstanding proof obligations. The default is `--prover rocq`. Only `verify` accepts `--model`.

```sh
"$EBI" verify tests/verification/cases/plus_r.ebi --prover rocq \
    --model --dump-core --dump-runtime --emit-rocq build/Right.v
"$EBI" verify tests/verification/cases/plus_l.ebi --prover rocq \
    --dump-core --emit-rocq build/Left.v
```

The first command prints `42` on the first line. Each `rocq kernel` entry lists a declaration name, model line number, Ebi source location, and axiom list. The `rocq verified goal #1` entry identifies the definition that carries the first obligation. The second command should fail with `E_REFL` at `plus_l.ebi:6:17`. You can keep both diagnostic models.

| Original proposition | Proof | Expected result |
|---|---|---|
| `N+0=N` | `ebi:refl()` | Pass |
| `0+N=N` | `ebi:refl()` | `E_REFL` |
| `0+N=N` | `ebi:auto()` | Pass |
| `N+1=N` | `ebi:auto()` | `E_PROOF` |

Natural number addition reduces on its second argument. Automatic proofs can use proven lemmas corresponding to the standard library. Reflexivity supplies only a proof of definitional equality. Unions of finite index types retain the full disjunction both in definitions and at call sites. Index subtraction requires a premise establishing a nonnegative result. Signed integer subtraction can produce negative values.

The [pure proof regression tests](../tests/rocq_pure.py) cover arithmetic, explicit proofs, projections from dependent return values, and structural recursion on natural numbers in [properties](../examples/properties.ebi). By default, `--model` evaluates `main/0` in the first source module. Use `--entry NAME` to select another entry point. The entry point must be an exported total function that survives erasure and takes no arguments. Its result must be a natural number or a signed integer. The tests expect `42` from `properties:main/0`, `49` from the composition case, and `-2` from `5001-5003`.

RI4 does not yet cover full dependent pattern matching, vector recursion, general tuples, or callbacks. For example, `append/2` in [vectors](../examples/vectors.ebi) currently triggers `E_ROCQ_UNSUPPORTED`. The compiler issues no evidence of successful verification for these inputs.

## Checking binding versions and conditional matches

The [pure definition example](../tests/heap_updates/version_proof.ebi) includes successive bindings, destructuring of known tuples, numeric patterns, nested match failures, and a final `?=`. The model should evaluate to `42`.

```sh
src=tests/heap_updates/version_proof.ebi
"$EBI" verify "$src" --model --dump-core --emit-rocq build/Versions.v
```

The right side of `:=` uses the previous binding. For a dynamic numeric match, the definition preserves the branches and their corresponding premises. Even if `_` discards a field, the conditions needed to compute it, such as a nonzero divisor, must still hold. The [regression tests](../tests/version_evidence.py) also check diagnostic locations when only one path violates the specification. Initial Rocq support for these pure definitions covers natural number results, a single path through known constructors, and dynamic matches against natural number literals. General dynamic tuple destructuring and arbitrary `case` expressions remain outside this subset.

## Checking return specifications and actual capacity

The [positive example](../tests/rocq/local_size.ebi) computes `C = N + 1`, calls `alloc(C)`, and returns `{ok,C}` on success. The [counterexample](../tests/rocq/local_size_gap.ebi) calls `alloc(N)` and returns the same number. Under the original return type alone, both programs can prove that the returned number equals `N+1`.

```sh
"$EBI" verify tests/rocq/local_size.ebi --prover rocq --dump-core \
    --verify-memory tests/rocq/local_size.memory --emit-rocq build/Reserve.v
"$EBI" verify tests/rocq/local_size_gap.ebi --prover rocq --dump-core \
    --verify-memory tests/rocq/local_size_gap.memory --emit-rocq build/Gap.v
```

The [manifest](../tests/rocq/local_size.memory) contains the single line `reserve-v1 local_size:reserve/1 6:10`. It selects a template, a function, and an allocation site. The compiler reads the actual capacity, returned amount, success and failure branches, resource identity, and release step from the checked program. It rejects a location mismatch, extra instructions, or control flow outside the template. You can also apply this check on its own to an entry point without dependent numeric types.

Search the positive example's output for `memory obligation` to find the following proposition. The arguments to `EbiReserve.valid` are the input, actual allocation size, returned amount, owner, allocation node, cleanup flag, and owner released by cleanup, in that order.

```coq
forall n : nat, let v2 := (ebi_add n 1) in EbiReserve.valid n v2 v2 1 8 true 1
```

The counterexample allocates `n`, so it triggers `E_MEMORY_PROOF` at line 6, column 10. Removing the cleanup edge that actually runs changes the last two generated arguments to `false 0` and the proof fails, even if the effect summary still records the release.

- The [model](../src/rocq/Reserve.v) covers one process, one local allocation, straight-line natural number arithmetic, success and failure branches, and cleanup on scope exit. Its inputs include the quota, other live objects, the size limit, and underlying failures. On success, both the returned amount and the actual capacity must equal `N+1`. The generation and identity must match, and exactly one release must restore the quota. The operation must succeed whenever the controlled conditions permit it. Failure must leave the original state intact and create no new owner.
- The Iris adequacy theorem and a separate termination proof apply to this step model. After erasure, the compiler separately checks the operations, branches, exception edges, and actual cleanup plan in Runtime IR. The [source tests](../tests/rocq_reserve.py) check the contract and publication rollback. The [native host](../tests/rocq/reserve.cpp) exercises quotas, faults, and data preservation. A formal refinement proof for the actual allocator remains open.
- `--verify-memory` accepts one manifest per invocation. Selecting the wrong operation site triggers `E_MEMORY_MANIFEST`. Control flow outside the template triggers `E_MEMORY_UNSUPPORTED`. The existing [v2 and v3 interfaces](interfaces.md) cannot carry this guarantee, so you cannot combine the option with `--emit-interface`.

## Typed objects and buffer writes

The [runnable example](heap-updates.md) includes four more manifests. Each selects one checked entry point. Their source locations point to object allocation, whole-value replacement in an incoming object, a buffer write, and buffer allocation, respectively.

```sh
for proof in swap replace write encode
do
    "$EBI" verify examples/heap/heap_demo.ebi --prover rocq \
        --verify-memory "examples/heap/$proof.memory" --dump-core --dump-runtime
done
```

The [source and erasure checks](../src/rocq_storage.cpp) build a checked plan from the actual operations, bindings, transfers, cleanup, and branches. The [step semantics](../src/rocq/Storage.v) check normal and error results, strong normalization, final state, and events. The locations in the table refer to [heap_demo.ebi](../examples/heap/heap_demo.ebi).

| Contract and manifest | Entry point and operation site | Behavior to check |
|---|---|---|
| [`cell-swap-v1`](../examples/heap/swap.memory) | `swap/2` at `11:20` | Allocate, read, update, and take the object. Check ownership transfers and cleanup on failure. Field widths, offsets, alignment, and size must match. Given an initial value and a new field value within their domains, the updated object must satisfy its declaration and preserve the other fields. |
| [`cell-replace-v1`](../examples/heap/replace.memory) | `replace/2` at `19:10` | Take ownership of the original object and check `ok = ebi_heap:store(C,V), C` using the actual argument order and aliases. Whole-value replacement supports `u8`, `u32`, and naturally aligned flat records made of these fields. Success preserves the original generation and storage. Failure releases the object exactly once with its old value intact. |
| [`write-v1`](../examples/heap/write.memory) | `set/2` at `24:10` | Take ownership of a buffer that may have uninitialized gaps. A successful write preserves the length, prefix, and suffix, including the readability of each byte outside the written range. The written range must be readable and equal to the new data. A failed match on an out-of-bounds result or a write fault releases the original buffer. |
| [`encode-v1`](../examples/heap/encode.memory) | `encode/1` at `30:20` | Allocate a zero-initialized buffer, write from the beginning, and freeze it. On success, any bytes past the data remain zero. Check where the release occurs on a failed bounds match, a write fault, or a freeze failure. |

`write-v1` accepts a nonnegative 64-bit constant offset. The model instantiates a general theorem with binary integers, avoiding expansion of the entire byte sequence at build time. For a simple alias created with `:=`, the checker must trace the new binding back to the same parameter supplying the new value. The logical model distinguishes an unwritten gap from a written zero. It checks the actual number of commits even for an empty write. An out-of-bounds write must never commit. Both `write-v1` and `cell-replace-v1` check release counts on success and failure, snapshots of the old payload, and the amount of new data. See [checked updates](heap-updates.md#checked-update) for how to bind a requested property to an actual object.

Newly allocated storage must be disjoint from other live objects. For `cell-replace-v1` and `write-v1`, which operate on incoming objects, separation on entry is a prerequisite for establishing separation after execution. The report records this premise as `separation=if-disjoint-at-entry`.

The [examples and counterexamples](../tests/rocq/StorageCases.v) cover a witness to success with sufficient quota, the wrong generation, the wrong owner, replacement of storage under the same handle, and missing cleanup on a match failure. The four templates cover one process, one owner, and a restricted sequence of operations. The `memory scope` markers `quota=logical` and `runtime=unbound` limit the proof to source semantics and logical quotas. Fields are represented as logical values. The [native object and shared library link checks](heap-updates.md#linked) run separately. General borrowing, transfers across suspension points, and full exception semantics remain planned for RI6.

<a id="audit"></a>

## Verification and publication

The [verification entry point](../src/verification.cpp) stores the original obligations, definitions, and selected resource plan in `VerificationUnit`. Before running any external command, the [verifier](../src/rocq.cpp) builds the checked model and a separate audit program from the original data in memory. Neither an exported model file nor a tool report can change the expected types.

1. The compiler assigns fresh logical module names to the model and audit program in an isolated temporary directory. It runs `rocq compile` to produce complete `.vo` files. The audit module first reconstructs the arithmetic definitions and checks definitional equality for six arithmetic operations.
2. The verifier reconstructs each transparent declaration from its frozen source in a separate `Frozen_<declaration-name>` scope. If `f` calls `g`, the reconstructed `f` refers to the same `g` in the original model. The verifier checks the body of `g` separately in its own scope. This avoids rebinding earlier functions in a way that changes the order in which `lia` selects hypotheses. Every original declaration must have the expected type. For each transparent declaration, `eq_refl` must also establish equality of the bodies.
3. For opaque memory theorems, the verifier checks the proposition against the concrete arguments and trace. The [allocation contract](../src/rocq/ReserveAudit.v) and [storage contract](../src/rocq/StorageAudit.v) independently restate the observable specification in terms of states and events. A change that preserves the theorem name but drops a capacity or cleanup condition fails the check.
4. The verifier runs `Print Assumptions` for each declaration. Every declaration must report `Closed under the global context`, and the report must be complete and in the correct order. When a model value is requested, the evaluation output follows the end marker of the assumptions report.
5. `rocqchk -silent -o` must fully recheck the audit module and all dependencies. The lists of global axioms and all unsafe items must be empty. The compiler also checks for replacement of the model and audit program sources and objects, and matches each declaration to its source obligation.

`EBI_ROCQ_TIMEOUT_MS` sets the timeout for each subcommand in milliseconds. It defaults to 240000 and accepts values from 1 through 3600000. An incorrect tool version, timeout, failed proof, incomplete report, or changed artifact blocks publication. Rocq checks the generated propositions. Separate regression tests cover source translation, erasure, LLVM artifacts, and execution results.

```sh
"$EBI" build tests/verification/cases/plus_r.ebi -o build/release \
    --emit-rocq build/release/Model.v --emit-interface
```

This command publishes `Model.v`, `plus_r.o`, `plus_r.abi.json`, and `plus_r.ebii` together in a dedicated directory. If verification or a target check fails, the previous batch stays intact. To retain a diagnostic model generated during a failed build, specify a path outside the batch. The compiler keeps `.vo` files out of the publication directory. If you need only a checked interface, use `check --emit-interface -o DIR`. A `build` is still required to confirm target capabilities.

<a id="testing"></a>

## Regression tests and verification records

| CTest label | Coverage |
|---|---|
| `proof` | Source identification, obligation numbering, evidence coverage, and cleanup mutations without external proof tools |
| `rocq` | Toolchain lock, 54 cases with both cache settings, independent mathematical counterexamples, pure definitions, audit failures, proof argument erasure, and publication rollback |
| `iris` | Allocation and storage contracts, weakened contracts, independent semantic counterexamples, incorrect owners, removal of actual cleanup, and native quota tests |

`EBI_TEST_ROCQ` enables pure proof regression tests. `EBI_TEST_IRIS` enables both pure proof and memory contract tests. With `EBI_ENABLE_RUNTIME` disabled, contract tests that depend on the native resource runtime check only the source and erasure and skip host linking. The following commands use the full configuration and both tool environment variables set earlier on this page.

```sh
ctest --preset iris
python3 -B tests/verification/milestone.py "$EBI" --out build/first-evidence
build/ri-iris/test_rocq_memory --kernel build/first-evidence/cleanup
```

`--out` requires a new directory. The [verification script](../tests/verification/milestone.py) runs the actual tools on four arithmetic cases and two capacity cases. It saves the inputs, original obligations, generated Gallina source, artifact hashes, assumptions and recheck reports, diagnostics, timings, and directory digests before and after publication. The last command also saves counterexamples involving the wrong owner and missing cleanup. The [regression guide](../tests/verification/README.md) explains how to rerun all 54 cases and check the saved results offline.

### LLVM objects, linking, and publication

```sh
ctest --preset iris -R '^(iris_llvm_reserve|iris_storage|iris_cell_replace|rocq_erasure|rocq_publication)$' -V
```

- The [capacity and cleanup tests](../tests/rocq_native.py) generate LLVM objects for both the positive example and the counterexample at `-O3`. The positive example requires an Iris contract. The first run of the counterexample checks only the numeric specification. With a quota of 8 bytes and 1 byte already holding `42`, `reserve(7)` in the positive example should return `enomem`. The counterexample allocates only 7 bytes but reports 8. The host links separately against the production and test runtimes to check the number of bytes zeroed, release counts, result slots, live data, and retries after faults. Adding the contract to the counterexample must prevent overwriting any file in the batch. In the pure proof configuration, `reserve_runtime` reruns the host checks using only the numeric specification.
- The [storage operation tests](../tests/rocq_storage.py) compare source evidence, operation sites, objects, and ABI reports from one batch. Configurations that support native linking also check the object, runtime, and shared library hashes and the call sites. Both `encode-v1` cases allocate their own buffers. Native checks for these cases stop at the object and ABI.
- The [proof erasure tests](../tests/rocq_erasure.py) check the order and count of two receives with preemptive scheduling enabled and disabled. The three input sets should produce `1`, `0`, and the timeout value `99`. Another case has LLVM reject a program containing `self/0` after its proof succeeds, confirming that the previous batch's model, object, and ABI report remain intact.
- The [batch publication tests](../tests/rocq_publication.py) cover path conflicts between the model and source files or existing artifacts, tool failures, proof failures, and successful updates of the model, object, ABI report, and checked interface together.

<a id="first-results"></a>

### First verification results

On 2026-12-26, the M01 suite ran all 54 cases on Linux x86-64 with the Ebi and Rocq versions available that day, once with the normalization cache enabled and once with it disabled. Each run accepted 22 cases and rejected 32 as expected. It checked 92 original obligations, 34 diagnostic locations, the declaration corresponding to each successful obligation, and 7 model values. The [offline checker](../tests/verification/recheck.py) can recheck the 108 saved models. Rerun the suite with each new compiler version to obtain results for that version.

The table records a single run on six Ebi source files that day. Total time includes the CLI, proofs, and builds following successful verification at the time. These measurements cannot predict current LLVM build performance. The independent recheck column measures only the `rocqchk` subprocess. When an original proposition failed during model compilation, the run ended before the independent recheck and left the previous publication directory intact.

| Source | Verdict | Total seconds | Independent recheck (seconds) | Peak recheck RSS |
|---|---|---:|---:|---:|
| `plus_r` | Pass | 88.27 | 84.08 | 794 MiB |
| `plus_l` | `E_REFL` at line 6, column 17 | 1.42 | — | — |
| `plus_auto` | Pass | 60.41 | 55.80 | 791 MiB |
| `one` | `E_PROOF` at line 4, column 13 | 0.91 | — | — |
| `local_size` | Pass | 94.61 | 87.68 | 1166 MiB |
| `local_size_gap` | `E_MEMORY_PROOF` at line 6, column 10 | 2.45 | — | — |

Other builds and tests ran on the same machine during measurement. Each batch rechecked all dependencies. Full rechecking accounted for roughly 90% or more of the elapsed time in all three successful cases. RI7 will repeat the measurements with the same concurrency and cache settings to assess the benefits of batch rechecking and set a CI time budget while retaining full dependency checks. Release acceptance and a rollback exercise for the entire batch remain open under RI8 and RI9.
