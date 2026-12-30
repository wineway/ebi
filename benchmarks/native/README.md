# Comparing LLVM 21.1 native kernels with C++

This is the [V1.5](../../spec/README.md#stages) Linux x86-64 AOT prototype. The four [Ebi modules](../ebi) and the [independent C++ reference](../README.md) share fixed inputs and expected answers. Each native function is lowered from verified Runtime IR to SSA. The test driver keeps the data alive, calls entry points, checks results, and records timings. The Ebi artifacts implement the sum loop, step-by-step rounding for the dot product, header reads, bounds checks, and failure paths.

## Build and rerun

The compiler requires the LLVM 21.1 CMake configuration and matching shared library. The tests also use Clang 21.1, llvm-objdump, and Python 3.10 or later. For custom installation paths, set `LLVM_DIR`, `EBI_BENCH_CLANG`, and `EBI_OBJDUMP`. The regular `llvm_aot` test requires no Rocq installation. To test just the numeric kernels and entry points that use no resources, run the `llvm` preset from the repository root.

```sh
cmake --preset llvm
cmake --build --preset llvm -j 2
ctest --preset llvm -R '^(backend|backend_order|llvm_aot|benchmark_reference)$'
cat build/llvm/aot-evidence/measurement.txt
```

[`llvm_aot`](../../tests/llvm_aot.py) regenerates the following data under `<build>/aot-evidence/`. The commands above use `build/llvm` for `<build>`. Save any previous artifacts you want to compare before rerunning.

| Path | Contents |
|---|---|
| `results.json` | The 379 fixed rows, batch checksum, native answers at both optimization levels, comparisons with C++, tool versions, and commands |
| `O0/`, `O3/` | Each module's verified Core, erased Runtime IR, LLVM IR before and after optimization, assembly, ELF object, ABI and cost reports, plus the linked `kernels.so` and its disassembly in `linked.asm` |
| `O3-checked/bench_sum/` | The sum kernel and checks, also at `-O3`, with loop versioning disabled |
| `measure`, `measure-checked` | The two timing executables, each with a separate `.asm` file containing the final disassembly |
| `measurement.json`, `measurement.txt` | Samples for each pair, execution order, seed, denominators, artifact hashes, machine information, and a human-readable summary of the medians |

### Separate Rocq and erasure tests

The `llvm_aot_proofs` test runs the same script in `--proofs-only` mode and writes `<build>/aot-proof-evidence/results.json` separately. It requires `EBI_TEST_ROCQ=ON` and matching `rocq` and `rocqchk` executables. Follow the [toolchain instructions](../../docs/rocq.md) to install the tools for pure proofs, then run these commands.

```sh
cmake --preset rocq
cmake --build --preset rocq -j 2
ctest --preset rocq -R '^llvm_aot_proofs$'
cat build/ri-pure/aot-proof-evidence/results.json
```

- `single_proof` records one verification run while building [arithmetic.ebi](../../examples/arithmetic.ebi). The model and audit module compile separately, followed by a `rocqchk` audit. The test checks that `plus_zero` is absent from both the erased Runtime IR and the object symbol table and that the linked `main/0` returns 42. It then rebuilds the same module with an invalid use of reflexivity and with a theorem missing a bound, checking `E_REFL`, `E_PROOF`, and the external diagnostic model. The entire batch of models, interfaces, native objects, and reports must remain unchanged.
- `indexed_entries` uses a native caller to check 1,236 argument sets at each of `-O0` and `-O3`. It also checks unrecoverable indices and nested fields. The report records `cases_per_level`, `levels`, and `native` as `1236`, `[0, 3]`, and `true`, respectively. Both tests run independently of the timings, fixed data, and `aot-evidence/results.json` above.

### Build individual native objects

```sh
build/llvm/ebi build benchmarks/ebi/bench_sum.ebi --backend llvm -O3 \
  --emit-llvm --emit-asm --layout-report --allocation-report --opt-report \
  -o build/sum
build/llvm/ebi build examples/demo.ebi -o build/demo
```

By default, `build` uses LLVM and publishes `.o` and `.abi.json` files directly in `out/` or the directory specified by `-o`. Tests compare the artifacts with and without an explicit `--backend llvm`, then compare all files in the previous output directory when a later module in the same batch fails. The defaults are `-O2` and the baseline CPU for `linux-x86_64`. Use `--cpu native` only for a matching local deployment. Each ELF file is checked for architecture, format, expected exports, and unresolved symbols. The [host optimization guide](../../docs/native-optimization.md) describes the supported CPU dispatch, ThinLTO, full LTO and profile-guided builds. It also covers `native`, `zero_alloc`, `no_alloc` and budgeted `no_gc` for fixed-layout leaf entries. Enabling the native runtime allows supported [`stack` programs](../../docs/native-stack.md) to build. The compiler can verify `zero_alloc` for some closed chains of stack calls and for the direct transfer of checked buffers described below. A direct transfer can also satisfy `no_alloc`.

## Controlled test ABI

The `ebi-test-v1` ABI follows System V x86-64. Each symbol returns a `uint32_t` status and takes a pointer to the caller's result storage as its first argument. Only a successful call writes to the slot. The caller must keep input storage valid and read-only, supply sufficient result storage disjoint from the inputs, round to nearest with ties to even, and preserve subnormals. The controlled driver establishes the actual allocation bounds and lifetimes behind native pointers.

- Status 0 indicates success. Status codes 1 through 6 indicate arithmetic error, invalid input, match failure, integer outside the ABI range, length mismatch, and nonfinite floating-point value, respectively. Tagged errors use numbers starting at 16, registered under `atoms` in the module's `.abi.json`. Test tags leave Ebi source types unchanged.
- Integers use 8, 16, 32, 64, or 128 bits of storage, as needed for the declared range. Dynamic arguments and result slots for unbounded integers use at most 128 bits. Values outside that range return status 4. Arithmetic widens intermediate values first. Boolean parameters accept only 0 or 1. Floating-point values use binary32 or binary64. Strict equality distinguishes signed zeros.
- Records are passed by pointer. The record tag is known at compile time, so native storage contains only the fields. Field offsets and sizes must match both the Ebi layout and LLVM DataLayout. Each field must satisfy its logical refinement. An order has size and stride 24, alignment 8, and offsets 0, 8, 16, 20, and 22. The driver compares the two halves of the returned `u128` separately. For the variable order batch, the external driver calls once per order and checks the sum modulo 2¹²⁸. This does not exercise a batch loop in Ebi.
- Contiguous read-only sequences of machine numbers use a pointer and a 64-bit element count. The entry point checks shared lengths first, then offsets, addresses, and every floating-point element. Empty views may use a null pointer. On success the parser returns the source pointer plus 2 and the payload length. Checked entry points are internal symbols in ordinary object files. The test-only `test_llvm_probe` provides `ebi-checked-probe-v1` only under `BUILD_TESTING` and statically links the parser as a hidden symbol. The regular CLI has no option to expose a checked entry point.

## Indices and erasure at ordinary entry points

The [indexed test program](../../tests/llvm_inputs/indexed_abi.ebi) and [native caller](../../tests/llvm_indices.cpp) cover [V2.1 requirement R12](../../docs/status.md). An entry point first binds indices from evaluated arguments and view lengths, then validates each occurrence. A natural number `I` belongs to `ebi:fin(N) | ebi:fin(M)` if `I < N` or `I < M`. When both bounds are zero, the entry point rejects every input. Addition and multiplication widen intermediate values first. Index subtraction checks for underflow before computing the result.

Ordinary callers pass no proof arguments. Before the function body runs, LLVM reconstructs the numeric `eq`, `ne`, `lt`, and `le` premises from the original signature. Failure returns 2 and leaves the result slot unchanged, even for entry points with zero arguments after erasure. If a required index cannot be recovered from live arguments or requires an unsupported nested dependent field, the build reports `E_EXPORT` at the source location.

The `llvm_aot_proofs` test uses the default prover at `-O0` and explicit `--prover rocq` at `-O3`. Both levels check reversed unions, three candidate bounds, repeated indices, empty domains, and the 128-bit upper bound. Additional checks cover equality constraints on the two surviving arguments of `val(I,nat(N))`, argument order around erased indices, premises recovered through aliases, and constant constraints at zero-argument entry points. The artifacts for the two levels are in `<build>/aot-proof-evidence/indices-O0/` and `indices-O3/`, respectively.

## Loop versioning and cost evidence

At `-O2` and `-O3`, the compiler can generate two paths for an unsigned integer reduction. It follows bindings and recursive edges to establish the same read-only view, an advance of one element per iteration, checked addition, and the positions of the original value and reduction result. If the starting index and accumulator are both zero and the length exceeds neither `floor(maxAccumulator / maxElement)` nor the index bound, the sum after step i is at most `i × maxElement`. The compiler may remove overflow checks proven redundant on that path. Other cases retain the source's checked operations on each element. Both paths use the original Ebi operations.

A sufficient length bound for accumulating `u32` into `u64` is 4294967297. The original path handles longer inputs. To disable this optimization, use `--no-loop-versioning`. Tests with a `u8` accumulator exercise both the fast path and the path that retains the checks. Counterexamples cover overflow, nonzero starting values, and changes in stride. The `loop_versions` report records the conditions, source locations, and transformation sites.

The counts of instructions, branches, calls, reads, writes, and stack slots in `.opt.json` and `.allocation.json` refer to static sites in LLVM IR. Dynamic costs without execution data remain `null`. A view pointing to its original source establishes only the identity of the storage at delivery. Separate runtime tests exercise pinning, relocation, and address lookup after relocation for [registered read-only byte roots](../../src/runtime/views.md). General GC root maps, comprehensive copy tracking, and a stable FFI await later validation.

## Conditional address selection

The [conditional access comparison](conditional_memory/README.md) uses position-based slice reads, a mixed-width update and a fixed-capacity table. It varies the order of identical input rows, compares explicit selection with unmarked code and C++, and checks the final linked accesses.

## CPU dispatch and profile measurements

[The dispatch driver](dispatch.py) builds the same Ebi source five ways. It compares checked loops, ordinary versioned loops and three dispatch ceilings. Run on a permitted CPU, with the first short call and the first eligible call timed separately.

```sh
python3 -B benchmarks/native/dispatch.py --ebi build/native/ebi \
    --cxx clang++-21 --objdump llvm-objdump-21 --output build/dispatch-samples
```

Each paired round uses fresh processes, randomized profile order and identical input hashes and call counts across profiles. Inspect `dispatch.json` and the linked assembly to distinguish generated variants from the selected tier. The short calls always use the baseline path. `--smoke` checks the workload with two rounds. The standard run uses 16 rounds. Keep the input size, object size and first-call cost with the steady-state measurements.

[The PGO driver](pgo/README.md) compares ordinary, ThinLTO and full LTO builds with and without training. Its default workload uses two scalar entries. Add [`--dispatch`](pgo/README.md#cpu-dispatch) to measure a dispatched slice reduction followed by a cross-module call. Both workloads reserve separate inputs for training and evaluation.

## Direct and converted order calls

The [entry benchmark](entries/README.md) measures a complete `order:value/1` with `native` and `zero_alloc`. The direct path starts from a prevalidated record. The dynamic path checks the tag, arity and every field before calling the same generated function. Each path has a matching C++ implementation and its own timing distribution. The host conversion is outside the verified entry.

## Comparison methodology

First compare every answer at `-O0` and `-O3` with C++, then reuse the same `-O3` objects. Compile the C++ kernels from [reference.cpp](../reference.cpp) with Clang 21.1 and `-std=c++20 -O3 -march=x86-64 -fno-fast-math -ffp-contract=off -fno-lto`. The final disassembly must retain direct calls on both sides. For the dot product, check the multiplications and additions individually and confirm that no fusion occurred.

Each test runs ten paired batches pinned to one CPU. Each batch uses a different seed to generate identical data for both implementations. The order of the two executables and the order within each group are randomized. Warmup and answer checks take place outside the timed region. Timing covers the controlled call, entry checks, kernel, and result write. Report the time per order, per element for nonempty sums, per call for empty sums, per element pair for dot products, and per frame for view-only parsing. Effective input bandwidth for a sum is `4N / elapsed_time`.

The `median_time_ratio` is the median of each batch's Ebi time divided by its C++ time. The `versioned_over_checked` ratio compares the two Ebi sum variants. The interval runs from the second through the ninth of the ten sorted ratios. It has about 97.85% coverage only under the assumption of independent, identically distributed samples from a continuous distribution. Use shared-machine results only to investigate costs. Regression decisions on dedicated machines, per-request tail latency, cold starts, and end-to-end service costs still require validation.

## Native resources and fault tests

The [V1.6](../../spec/README.md#stages) buffer and arena paths require `EBI_ENABLE_RUNTIME=ON`. This is the project default. The commands below use the `native` preset. The earlier `llvm` preset disables the runtime and can still compile numeric kernels. In that configuration, programs requiring the native runtime receive `E_LLVM_UNSUPPORTED` before publication.

```sh
cmake --preset native
cmake --build --preset native -j 2
ctest --preset native -R '^(llvm_resources|native_resources|transfers)$'
build/native/ebi build tests/drop_cases/packet.ebi --backend llvm -O3 \
  --emit-llvm --emit-asm --allocation-report -o build/packet
```

Link objects that use `ebi-test-v1+resources-v1` with `build/native/src/runtime/libebi_runtime.a`, the C++ standard library, and the threading library. One option is `clang++-21` with `-pthread`. The caller uses the [V1 header](../../src/runtime/ebi_runtime.h) to create a private `ebi_rt_context`. Each function takes the result pointer, a live context pointer, and the source arguments in that order. A read-only binary input becomes a pointer and a 64-bit byte length. A successful binary result is an independent `ebi_rt_binary`. Its owner must call `ebi_rt_v1_release_binary`. Checked functions represent buffers with opaque 64-bit handles. For direct tests of these functions the hidden test entry point uses `ebi-checked-probe-v1+resources-v1`.

Ebi call status codes 7 through 12 indicate a resource operation exception, owner mismatch, closed resource, ABI mismatch, resource memory exhaustion, and resource system limit, respectively. The runtime's C functions have a separate status table. Matchable `{error, Reason}` values retain the module's `atoms` numbers, which callers can read from the ABI report. Failure leaves the result slot unchanged.

The `llvm_resources` test compiles [packet.ebi](../../tests/drop_cases/packet.ebi), [owned.ebi](../../tests/llvm_inputs/owned.ebi), [arena_checks.ebi](../../tests/llvm_inputs/arena_checks.ebi), and [certified.ebi](../../tests/llvm_inputs/certified.ebi). Each optimization level runs 41 cases against the production runtime, then repeats them with the fault-injection runtime and adds 7 failure cases. Results and dynamic counts must agree for all cases shared by the two builds.

- Inputs of 0, 1, 16, 255, 256, 257, and 4096 bytes exercise preview, copy, free, and freeze. When allocation, publication, reading, writing, or copying fails, the program cleans up resources still in its possession in reverse acquisition order. Freezing consumes the original handle before producing the result.
- A one-byte quota exercises immediate destruction, retained aliases, and 100,000 tail-recursive calls. Ownership transfers only after every argument has been evaluated. The direct transfer in `owned:pass/1` must contain no calls in the IR before or after optimization, the ELF file, or the linked disassembly. At `-O3` the test also checks that the function writes the original handle from the third argument directly into the result slot.
- After an arena allocation exceeds its limit, the program can retry with the remaining capacity. All subblocks are released together. Size mismatches, match failures, and arithmetic exceptions also require checks on the number of arena closures. Before exiting the context, each run checks that live handles, quota usage, active allocations, and live bytes have all returned to zero.

The directories `build/native/aot-resources/O0/` and `O3/` contain `program.core` (including Runtime IR) and layouts for the four modules, together with each module's IR before and after optimization, object file, executable, and `linked.asm`. The report `build/native/aot-resources/costs.json` lists commands and hashes. For each case it records dynamic allocations, releases, implicit drops, explicit frees, freezes, snapshots, bytes zeroed and copied, segments, and arena closures. In `.allocation.json`, `ownership` records events from source checks and `runtime_imports` comes from optimized IR. Dynamic fields that a standalone build did not measure remain `null`.

Resource paths support direct ownership transfer, arena regions in tail position, and a restricted form of `try/catch/after` in tail position. The build rejects cases where cleanup depends on dynamic aliasing, several levels of arguments await transfer, or a function returns a borrowed binary.

## Stack selection and resumption after a wait

Run the [examples](../../docs/native-stack.md) with the `native` preset to see which stack the same program uses under two scheduling guarantees. The tests link actual objects and cover `receive`, `erlang:yield/0`, waits across functions, resumption, and exit. The [paired measurements](stack/README.md) report the main and worker threads separately and compare both stacks in the same nonpreemptive mode.

## Verify direct transfers at build time

The two buffers in `certified:second/2` have the same size. The first is read-only and the function must return the second unchanged. These commands generate `build/certified/certified.abi.json` and `build/certified/certified.allocation.json`. The `llvm_resources` test checks that the `transfers` sections agree on input position, parameters requiring destruction, guarantees, and costs. It also checks that the final native programs linked at `-O0` and `-O3` both read the second buffer's contents, `<<90>>`.

```sh
build/native/ebi build tests/llvm_inputs/certified.ebi \
  -O3 --emit-llvm --allocation-report -o build/certified
```

This verification covers checked or private functions that take buffer parameters, have one unguarded clause, and directly return one input. The checked caller supplies a valid result slot, context, and handles. The compiler retains separate machine code for these functions. Each build checks the origin of the return value and all required drops before and after LLVM optimization. It then uses the LLVM disassembler to track argument registers, fixed stack locations, call-clobbered registers, and result slot writes in the x86-64 ELF file. The only allowed external calls are the `ebi_rt_v1_drop` calls required by the source. Each such call requires checks on its relocation target, order, and handle. Other operations or an unverifiable origin prevent publication.

The `transfer` field counts the extra cost of the transfer itself. When no other arguments need destruction, the GC heap words, native allocations, and payload bytes copied for `whole_function` are also zero. The function can then satisfy `zero_alloc` or `no_alloc`. If drops are required, the corresponding costs for the entire function remain `null` and the compiler rejects mandatory guarantees. This check establishes no guarantees for `no_gc`, scheduling costs, or other functions.

A separate test uses five handles to exercise argument passing on the stack and destruction in reverse order. Negative tests substitute valid object files of the same name with the wrong return origin, reordered or omitted drops, or an extra allocation. The tests only recheck these object files.
