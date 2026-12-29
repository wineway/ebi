# Verifying Ebi programs with Rocq

Ebi uses Rocq to verify [source propositions and total function definitions](proofs.md). To verify memory operations, pass `--verify-memory FILE` for each Iris contract. LLVM generates native objects and ABI reports. For ordinary programs with no outstanding proof obligations, the compiler skips the proof tools unless you request a model or memory contract. Running a compiled program requires no proof tools.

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

The [pure proof regression tests](../tests/rocq_pure.py) cover arithmetic, explicit proofs, projections from dependent return values, and structural recursion on natural numbers in [properties](../examples/properties.ebi). By default, `--model` evaluates `main/0` in the first source module. Use `--entry NAME` to select another entry point. The entry point must be an exported total function that survives erasure and takes no arguments. The model decoder checks the structure of each supported result, including tuple arity and dependent lengths. The tests expect `42` from `properties:main/0`, `49` from the composition case, and `-2` from `5001-5003`.

<a id="model-examples"></a>

### Model examples

Run `"$EBI" verify examples/vectors.ebi --model` and change the filename to try these examples.

| Source | Value | What the proof checks |
|---|---|---|
| [arithmetic](../examples/arithmetic.ebi) | `42` | Natural arithmetic and erasure |
| [properties](../examples/properties.ebi) | `42` | Definitions and structural recursion |
| [vectors](../examples/vectors.ebi) | `[{1,3},{2,2},{3,1}]` | Append, finite indices, equal-length zip and pair boundaries |
| [sigma](../examples/sigma.ebi) | `{3,[2,3,5]}` | The length in the first field constrains the second field |
| [payload](../examples/payload.ebi) | `1` | A finite atom determines the payload type |
| [families](../examples/families.ebi) | `2` | A two-constructor indexed chain and its structurally recursive count |

The [finite family example](../tests/rocq/finite.ebi) stores a concrete `packet(u32(),u8())` in a cell. For each nonrecursive, non-indexed `-inductive` declaration, the generator checks the constructor results and emits a Rocq type parameterized by the declared types. An ordered sum distinguishes the alternatives. Each alternative pairs a singleton tag with its product of fields. The model preserves nested declarations, integer bounds, finite floating-point bit patterns and fixed array lengths. It includes the arms the example never selects. The [family regression](../tests/rocq_families.py) checks the declarations with the kernel and runs the native implementation when the runtime is available. These checks establish the declaration model. Layout checks and the [Iris storage contracts](#typed-objects-buffer-writes-and-snapshots) have separate obligations.

[Total callback applications](../tests/rocq/callback_model.ebi) evaluate to `19`. The translation accepts named natural-valued callbacks of arity zero or one and retains the application at each source site. Tuple equality distinguishes a singleton tuple from its element and preserves nested field boundaries. The [checked package tests](../tests/rocq_dependent_interfaces.py) repeat translation and kernel checking with only the packaged definitions available.

Model evaluation requires a supported total entry. General dependent pattern matching and arbitrary recursive families remain outside this subset. A successful model can still lack a native representation. For example, LLVM rejects a general dependent-pair result at the ABI boundary.

<a id="interface-laws"></a>

## Verifying Option and Result laws

The [Choice](../examples/laws/choice.ebi) and [Outcome](../examples/laws/outcome.ebi) modules implement [the same Monad interface](../examples/laws/monad.ebi). Each opts in with a declaration such as `-lawful(monad, [option/1]).`. A plain behavior declaration alone does not request a proof.

```sh
out=build/checked-laws
"$EBI" build examples/laws/use_laws.ebi -O2 -o "$out" \
    --dump-core --dump-runtime --emit-llvm --emit-interface --emit-rocq "$out/Laws.v"
c++ -std=c++20 examples/laws/main.cpp "$out"/*.o -o "$out/demo"
"$out/demo"
```

For each instance, the model defines the type constructor, `pure`, `bind`, and the derived `map` and `ap`. It proves two functor laws, five applicative laws, three monad laws and two equations for the derived operations. This build checks 34 declarations in total. Inspect `Laws.v` to see how the two distinct failure branches are translated. Changing `pure(Value) -> {ok, Value}` to `pure(_) -> none` in Choice violates the left identity law and blocks publication.

The [client](../examples/laws/use_laws.ebi) maps a named predicate and applies a [captured predicate](variants.md#local-callbacks-with-captures). The host checks 30 results. The [proofs](../spec/09-proof-erasure.md#interface-laws) quantify over pure total callbacks. They grant no permission to reorder or drop effects. Checked interfaces record the request and consumers repeat verification from source.

## Verifying collection over any finite tuple

The [worked example](tuple-expansion.md#proving-collection-for-arbitrary-lengths) uses `-lawful(tuple_all, [all/1]).` to check an actual generic function. The four laws quantify over values and heterogeneous type sequences. They cover field count, both directions of success and the exact first error. A single module may request this proof and the Monad laws together.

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
- Each `--verify-memory FILE` reads a single selection. Repeat the option to verify several entries in the same model. Selecting the wrong operation site triggers `E_MEMORY_MANIFEST`. Control flow outside the template triggers `E_MEMORY_UNSUPPORTED`. Combining the option with `--emit-interface` selects a [v4 or v5 package](interfaces.md#memory-replay). Each consumer checks all the requirements again.

## Typed objects, buffer writes and snapshots

The [runnable example](heap-updates.md) includes four more manifests. Each selects one checked entry point. Their source locations point to object allocation, whole-value replacement in an incoming object, a buffer write, and buffer allocation, respectively.

```sh
"$EBI" verify examples/heap/heap_demo.ebi --prover rocq \
    --verify-memory examples/heap/swap.memory --verify-memory examples/heap/replace.memory \
    --verify-memory examples/heap/write.memory --verify-memory examples/heap/encode.memory \
    --dump-core --dump-runtime
```

The [source and erasure checks](../src/rocq_storage.cpp) build a checked plan from the actual operations, bindings, transfers, cleanup, and branches. The [step semantics](../src/rocq/Storage.v) check normal and error results, strong normalization, final state, and events. The locations in the table refer to [heap_demo.ebi](../examples/heap/heap_demo.ebi).

| Contract and manifest | Entry point and operation site | Behavior to check |
|---|---|---|
| [`cell-swap-v1`](../examples/heap/swap.memory) | `swap/2` at `11:20` | Allocate, read, update, and take the object. Check ownership transfers and cleanup on failure. Field widths, offsets, alignment, and size must match. Given an initial value and a new field value within their domains, the updated object must satisfy its declaration and preserve the other fields. |
| [`cell-replace-v1`](../examples/heap/replace.memory) | `replace/2` at `19:10` | Take ownership of the original object and check `ok = ebi_heap:store(C,V), C` using the actual argument order and aliases. Whole-value replacement supports `u8`, `u32`, and naturally aligned flat records made of these fields. Success preserves the original generation and storage. Failure releases the object exactly once with its old value intact. |
| [`write-v1`](../examples/heap/write.memory) | `set/2` at `24:10` | Take ownership of a buffer that may have uninitialized gaps. A successful write preserves the length, prefix, and suffix, including the readability of each byte outside the written range. The written range must be readable and equal to the new data. A failed match on an out-of-bounds result or a write fault releases the original buffer. |
| [`encode-v1`](../examples/heap/encode.memory) | `encode/1` at `30:20` | Allocate a zero-initialized buffer, write from the beginning, and freeze it. On success, any bytes past the data remain zero. Check where the release occurs on a failed bounds match, a write fault, or a freeze failure. |

`write-v1` accepts a nonnegative 64-bit constant offset. The model instantiates a general theorem with binary integers, avoiding expansion of the entire byte sequence at build time. For a simple alias created with `:=`, the checker must trace the new binding back to the same parameter supplying the new value. The logical model distinguishes an unwritten gap from a written zero. It checks the actual number of commits even for an empty write. An out-of-bounds write must never commit. Both `write-v1` and `cell-replace-v1` check release counts on success and failure, snapshots of the old payload, and the amount of new data. See [checked updates](heap-updates.md#checked-update) for how to bind a requested property to an actual object.

Newly allocated storage must be disjoint from other live objects. For `cell-replace-v1`, `write-v1` and `write-at-v1`, which operate on incoming objects, separation on entry is a prerequisite for establishing separation after execution. The report records this premise as `separation=if-disjoint-at-entry`.

The [examples and counterexamples](../tests/rocq/StorageCases.v) cover a witness to success with sufficient quota, the wrong generation, the wrong owner, replacement of storage under the same handle, and missing cleanup on a match failure. The storage templates cover one process, one owner and a restricted sequence of operations. The `memory scope` markers `quota=logical` and `runtime=unbound` limit the proof to source semantics and logical quotas. Fields are represented as logical values. The [native object and shared library link checks](heap-updates.md#linked) run separately. General borrowing, transfers across suspension points, and full exception semantics remain planned for RI6.

<a id="audit"></a>

<a id="dynamic-ranges"></a>

### Dynamic writes and independent snapshots

```sh
for name in write_at read_at write_mut slice_put
do
    "$EBI" verify "tests/rocq/$name.ebi" --verify-memory "tests/rocq/$name.memory" \
        --dump-core --dump-runtime --emit-rocq "build/$name.v"
done
```

[`write-at-v1`](../tests/rocq/write_at.ebi) binds the owner, unsigned 64-bit offset and data to three distinct arguments. Success commits the requested bytes and returns the same owner. The failure path drops the incoming owner once. The proof covers the full offset domain, including an empty write at the end of the buffer.

[`read-at-v1`](../tests/rocq/read_at.ebi) borrows a buffer and takes an unsigned offset and length. The [permission model](../src/rocq/ReadPermissions.v) allows readers to split and rejoin shares while agreeing on the owner, generation and data. Reuniting all the read shares does not grant write or release authority. The operation checks bounds before initialization and initialization before obtaining a snapshot. Every exit preserves the borrowed owner. A successful snapshot remains independent of later writes and release.

[`write-mut-v1`](../tests/rocq/write_mut.ebi) lends a `borrow_mut(buffer())` to a writer. The caller keeps the sole right to release the object. No read share or second writer can coexist with an active writer. A successful write returns `ok`, commits once and initializes exactly the written range. Bounds errors return `{error,bounds}` before the store. Store faults propagate as exceptions. Both failures return the unchanged permissions and contents. The [composed proof](../tests/rocq/StorageCases.v) uses the returned permissions to borrow the updated buffer for a read.

[`slice-put-v1`](../tests/rocq/slice_put.ebi) selects `checked_sub_mut(B,O,N)` at `6:10`. On success, `put(S,I,V)` at `7:19` writes a byte. The proof checks the whole window before the relative index. For a five-byte input, selecting `O=1,N=3` and writing at `I=2` changes byte 3. Index 3 fails even though byte 4 exists. A missing byte inside the window fails before either store. All other bytes, the initialization mask, and the caller's disposal right stay unchanged. The [source and package tests](../tests/rocq_slice_contract.py) recover both operation sites and all six bindings after importing the module.

The native suites for [owned writes](../tests/rocq_write_at.py), [snapshots](../tests/rocq_read_at.py), [borrowed writes](../tests/rocq_write_mut.py) and [exclusive views](../tests/rocq_slice_put.py) exercise ordinary and checked entries at O0–O3. The source proofs retain `runtime=unbound`. An owned `write-at-v1` entry may also request [`in_place` and `no_copy` at link time](heap-updates.md#dynamic-offsets). Both checks bind the original offset argument and data to the selected write in IR and machine code. Borrowed entries have no such release guarantee.

### Checking `try/after` cleanup

```sh
"$EBI" verify tests/rocq/cell_after.ebi --verify-memory tests/rocq/cell_after.memory \
    --dump-core --dump-runtime --emit-rocq build/cell_after.v
```

[`cell-after-v1`](../tests/rocq/cell_after.ebi) allocates a four-byte cell containing `X` and evaluates `try ebi_heap:load(C) div N after ebi_heap:free(C) end`. Allocation failure never enters the protected expression. Once the cell exists, a load fault takes precedence over division by zero. The result or error waits for the explicit free, which restores the available quota. The [proof](../src/rocq/Storage.v) checks the intermediate steps, the unsigned quotient bound, the identity of the released object and the caller's remaining objects. This contract assumes that freeing a valid owned cell succeeds. Additional handlers and cleanup across suspension points are outside this template.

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
- The [proof erasure tests](../tests/rocq_erasure.py) check two receives in order, with preemption enabled and disabled. They produce `1`, `0` and the timeout result `99`. An unsupported indirect recipient causes rollback after a successful proof. The [direct send test](../tests/llvm_self_send.py) executes `self() ! Atom` and the two calls in the original effectful callback.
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
