# Verifying and optimizing host objects

These examples use the [Linux x86-64 build](../README.md) and start in the repository root. The ordinary build uses the baseline CPU and `-O2`. Compare one change at a time and retain the ABI report for the objects you actually link.

## Fixed-layout host entries

The [order example](../spec/11-runtime-interop.md#a-native-entry-point-with-boundary-checks) uses `-check({value/1, [native, zero_alloc]}).`. A C++ caller supplies a pointer to the validated native record and a separate `__uint128_t` result slot. The public symbol still returns a status code. Read the result only on success. A dynamic adapter must check the tag, arity and range of **all** fields before narrowing them. Its work is outside the verified entry.

```sh
build/native/ebi build tests/llvm_entry_contracts/entries.ebi -O2 \
    --no-gc-budget 4096 --allocation-report --emit-llvm -o build/entries
python3 -c 'import json; print(json.load(open("build/entries/entries.abi.json"))["entry_contracts"])'
```

The compiler accepts scalar arguments and flat native records of machine numbers, including borrowed records and refined fields. An entry can call private scalar helpers in its own module and locally compiled copies of ordinary scalar exports from other modules in the same build. The compiler checks the baseline ABI, LLVM before and after optimization, frame sizes and all branches in the emitted ELF. It rejects recursion, dynamic stack storage, context-dependent builds, calls to other public symbols in the same object and unresolved or replaceable helpers. An operation may satisfy a contract at one optimization level and require an external helper at another.

| Requirement | What to check in `entry_contracts` |
|---|---|
| `native` | The symbol, fixed representation and actual host entry agree. |
| `zero_alloc` | `gc_heap_words` is zero on every path. |
| `no_alloc` | `native_allocations` is zero. This requirement implies `zero_alloc`. |
| `no_gc` | The host supplied an instruction budget at least as large as `instruction_bound`. |

The host reserves the budget for each invocation. A missing or insufficient budget rejects `no_gc`. Supplying an unused budget also fails. Counts do not measure CPU cycles. Neither this rule nor the budget changes the [process-stack checks](native-stack.md) or [resource transfer contracts](interfaces.md#transfer-cost).

To see how the compiler accounts for calls, build [an example with shared helpers](../tests/llvm_entry_helpers/routes.ebi) and inspect `bill/3`.

```sh
build/native/ebi build tests/llvm_entry_helpers/routes.ebi -O3 --no-inline \
    --no-gc-budget 4096 -o build/routes
python3 -c 'import json; rows = json.load(open("build/routes/routes.abi.json"))["entry_contracts"]; print(next(r for r in rows if r["function"] == "routes:bill/3"))'
```

In `machine_bodies`, start at the entry symbol. Add its `instructions` to the bounds for each symbol in `calls`. Repeated calls and tail jumps count at every site. The upper bound includes cold branches and error paths. Each `frame_bytes` describes one emitted function. Run the same example without `--no-inline` to see which calls remain. The compiler counts instructions from inlined helpers as part of their caller.

For a cross-module example, build [invoice](../tests/llvm_entry_helpers/invoice.ebi) with [supplier](../tests/llvm_entry_helpers/supplier.ebi).

```sh
build/native/ebi build tests/llvm_entry_helpers/invoice.ebi \
    tests/llvm_entry_helpers/supplier.ebi -O3 --no-inline \
    --no-gc-budget 4096 --allocation-report -o build/invoice
```

The `bill/3` entry calls a local `unit/2` once and `supplier:unit/2` twice. The two functions divide their arguments in opposite orders. The compiler resolves each by its module and function key. You can link `invoice.o` on its own. A different definition of the public supplier symbol cannot change these calls. The private copy contributes to the caller's instruction bound at both call sites. The independently exported `supplier:unit/2` needs its own contract to receive a guarantee.

For the order example, [measure direct calls and host conversion](../benchmarks/native/entries/README.md) using the same generated function and the same orders. The converted path includes validation of the tag and all five fields.

## Reusing a local record

In [`word.ebi`](../tests/record_reuse/word.ebi), `X = init(A)` constructs a record with six `u64()` fields. The next call, `Y = set_last(X, B)`, changes only the last field. The compiler can select a different implementation of the same private helper at each call site. No source annotation is needed.

| Caller | Later use | What to look for with `-O3 --no-inline` |
|---|---|---|
| `latest/2` | Reads only `Y` | `init/1` and the private update receive the same 48-byte temporary. The update writes one word at byte offset 40. |
| `both/2` | Reads `X` and `Y` | The update receives separate input and result addresses. Both 48-byte temporaries remain distinct. |
| `swapped/2` | Exchanges the first and last fields | The update reads both old fields before writing either new field. |

```sh
build/no-gc/ebi build tests/record_reuse/word.ebi -O3 --no-inline \
    --dump-runtime --emit-llvm --opt-report -o build/word
llvm-objdump-21 -dr --no-show-raw-insn build/word/word.o
llvm-readelf-21 --stack-sizes build/word/word.o
python3 -c 'import json; print(json.load(open("build/word/word.opt.json"))["record_reuse"])'
```

In `build/word/word.before.ll` and `build/word/word.ll`, follow the address passed to each call. Compare the final stores with the disassembly. On Linux x86-64 with LLVM 21.1.8, these commands give fixed frame sizes of 72 bytes for `latest/2`, 136 for `both/2` and 120 for `swapped/2`. These include space for saved registers and other temporaries. With inlining enabled, LLVM can remove a call or keep fields entirely in registers.

The `record_reuse` array in the optimization report lists public entries that reach a selected implementation before inlining. For each entry, `frame_bytes` measures its own fixed frame. The conservative `native_bound_bytes` includes reachable callees, return addresses, stack arguments and possible use of the red zone. The compiler counts instructions on all branches and charges each call site when computing `instruction_bound`. These values describe the final object. They give no timing guarantee.

The [reuse rules](../spec/11-runtime-interop.md#record-reuse) apply to a fully initialized, writable temporary in the caller. A saved scalar can survive the update. A later use through an alias, an earlier argument awaiting a call, a handler or an `after` block can keep the old record live. Every field expression and check runs in the original order. If the private update fails, it leaves the temporary intact. The public entry writes its result only on success.

The compiler checks each update in a sequence. The [41-call test](../tests/llvm_record_reuse.py) needs just one record temporary when only the last result is read. Keeping the twentieth result live makes the twenty-first call write a separate result. The remaining twenty calls reuse that second temporary.

The compiler considers synchronous calls to private helpers in the same module for flat native records with machine integer fields. Use a single module at `-O2` or `-O3` with the default CPU and no runtime context, host adapter, profiling, LTO or fixed-entry contracts. An unproven call keeps its separate result. If the final machine code requires an unverified helper, the compiler rebuilds the module with ordinary calls and omits `record_reuse`. The [ordinary ABI](../spec/11-runtime-interop.md#aggregate-abi), [stack obligations](native-stack.md) and [mandatory update guarantees](heap-updates.md#checked-update) remain in force. Host inputs stay read-only and resource permissions stay unchanged.

### Tracing fields through private calls

The [fixed-capacity table](../tests/record_reuse/live.ebi) holds two groups of eight entries in six `u64()` fields. Each group has a word for control bytes, one for keys and one for values. In `put/3`, a single call to `locate/3` determines whether the key exists and which group to use. The call to `group/2` reads that group. The final call to `replace_group/3` writes the chosen fields back to the same temporary.

On a hit, the control and key words come from the same positions in the same version of the table. The compiler follows their origins through the private calls and uses the evaluated branch condition to omit both stores. Reading from a different version or choosing the destination with an unrelated condition loses that proof. Equal field values alone cannot justify omitting a store.

The compiler recognizes a private reader and a final writer that use the same boolean selector. A second boolean selects between two constructions of the record passed to the writer. That value must have a single flat record type at the join. A union of record types keeps a separate result, even if its alternatives have the same physical layout. The [interleaved example](../tests/record_reuse/weave.ebi) uses different field widths, a different parameter order and reversed clauses.

| Path through a selected update | Writes to the table |
|---|---|
| Replace an existing key, including in a full table | One value word in the selected group |
| Insert a new key | The control, key and value words in the selected group |
| Missing key in a full table | None. The call raises `full` before committing any field. |

```sh
build/no-gc/ebi build tests/record_reuse/live.ebi -O3 --no-inline \
    --emit-llvm --opt-report -o build/record-table
llvm-objdump-21 -dr --no-show-raw-insn build/record-table/live.o
llvm-readelf-21 --stack-sizes build/record-table/live.o
```

Follow the address passed to `empty/0` and both calls to `put/3` in `live.before.ll`, then check `live.ll` and the disassembly. In `latest/2` and `saved/2`, both updates use the original 48-byte temporary. The saved byte in `saved/2` is independent. In `both/2` and `alias_old/2`, the second update uses a separate result so the first table remains readable. Count the helper's group and lookup temporaries separately when measuring stack use.

### Carrying records through a tail loop

In [`turns.ebi`](../tests/record_reuse/turns.ebi), `exchange/3` updates the left record and gives the next iteration the old right record and the updated left record, in that order. For a nonzero count, the compiler initializes two independent working locations from the validated inputs before the loop, even when the host passes the same address twice. The backedge exchanges the two addresses together. Each update writes just the middle field. The host inputs stay read-only and the caller receives a separate result on success.

```sh
build/no-gc/ebi build tests/record_reuse/turns.ebi -O3 --no-inline \
    --emit-llvm --opt-report -o build/record-loop
llvm-objdump-21 -dr --no-show-raw-insn build/record-loop/turns.o
python3 -c 'import json; print(json.load(open("build/record-loop/turns.opt.json"))["record_reuse"])'
```

Follow the `loop.slot` allocations and pointer PHIs in `turns.before.ll`. The backedge of `advance/2` carries one address, `exchange/3` swaps two and `ring/4` rotates three. Inspect the argument to the private `step/2` call in `turns.ll` and the object. With inlining enabled, LLVM may keep some fields in registers.

The current implementation recognizes two clauses with an unconditional zero case and one direct self-tail call that subtracts one from an unsigned 8-, 16- or 32-bit counter. The parameters are machine integers and flat native records of the result type. Each carried record must map to exactly one next position, unchanged or after a verified private update. Each rotation must include an update. If one transfer loses its proof, the entire permutation keeps ordinary storage. Multiple backedges, mutual recursion and a live old version also keep the ordinary lowering.

The initial zero case in `exchange/3` returns the left input directly. The compiler validates all arguments before testing the count. When the entire zero clause simply returns a record argument of the exact result type, the compiler can read the result from that input without initializing the working copies. A [checked expression or cleanup](../tests/record_reuse/zero.ebi) in the zero clause must still run.

Argument order matters. In `earlier/3` the old middle field has already been read when the update begins. In `later/3` the final argument still needs that field. In `checked/4` a later argument can fail after a successful local update. Failure preserves the original status, prevents the next iteration and leaves the caller's result untouched.

In [`meters.ebi`](../tests/record_reuse/meters.ebi), `act/3` alternates between channels in a panel with 16- and 32-bit fields. With inlining enabled, the loop keeps its private `adjust/3` call and LLVM can fold the verified `signal/2` reader into that update. This choice requires one eligible reader call and an update used only by verified loops. Shared updates and competing reader sites keep the ordinary inlining policy. With `--no-inline`, the calls remain separate.

The compiler checks [progress and work](../spec/07-functions-effects.md#no-suspend) separately from [storage and lifetime](../spec/11-runtime-interop.md#record-reuse). It verifies the loop in ordinary and selected IR, checks the optimized loop bound and decodes the actual x86-64 control flow. The machine check must find a guarded decrement that accounts for every cycle. It checks register aliases and stack changes on every path back to the guard. A counter live across a call must use a register preserved by the compiler-generated System V calling convention. Only verified direct calls in the closed graph qualify. [Submitted objects and batches](../spec/11-runtime-interop.md#optimization-binding-and-publication) must match an independent build byte for byte.

For a retained machine loop, `instruction_bound` charges the entire decoded body and all its call sites for each possible turn, including the final check. An 8-bit countdown can require 256 turns. The [stack bound](native-stack.md) counts simultaneously live frames and stays independent of the number of turns. A failed target check or an overflowing work bound withdraws the optimization. Mandatory entries that require acyclic code still require it.

The [fixed-capacity benchmark](../benchmarks/native/record_reuse/README.md) compares Ebi builds with the [C++ implementation](../benchmarks/native/record_reuse/reference.cpp) using one update per call with inlining disabled and eight per batch with optimization enabled. It checks complete tables, including the previous version when requested. The [paired measurements](../benchmarks/native/record_reuse/pairs.py) separate overwrites, mixed insertions, cross-group hits, full-table failures and retained versions.

## Marking a conditional read or write

Use [`ebi:unpredictable/1`](../spec/10-library.md#unpredictable) on the Boolean test whose outcomes are hard to predict. For example, [`sample/2`](../tests/conditional_memory/samples.ebi) checks the length of a slice before it chooses a channel.

```erlang
case ebi:unpredictable(Left) of
    true -> {ok, V} = ebi_slice:at(A, 1), V;
    false -> {ok, V} = ebi_slice:at(A, 4), V
end
```

The marked expression has the same type, value, effects and failure behavior as `Left`. The compiler evaluates it once. You can also mark an `if` test or a clause guard. A false guard may lead to another clause. An exception in the guard still propagates. A marker on a separate use of `Left` does not authorize this choice.

For a combined test, mark the whole expression, as in `if ebi:unpredictable(G andalso F) -> ...`. The guard sequence `if ebi:unpredictable(G), F -> ...` marks only `G`. If LLVM combines the latter two checks into one branch, Ebi leaves the combined choice alone. The compiler checks the surviving predicate independently of the branch annotation, including the actual Boolean used by an inlined private dispatcher.

In [`press.ebi`](../tests/conditional_memory/press.ebi), `commit(Q, ebi:unpredictable(Left), T)` passes an ordinary Boolean to `commit/3`. The caller and callee signatures stay unchanged. The compiler must resolve the same private parameter at every call in the module, and each argument in that position must be explicitly marked. An unmarked call, an escaped reference, a public entry or a new binding can prevent propagation. The marker creates no wrapper, extra argument or runtime call.

```sh
build/no-gc/ebi build tests/conditional_memory/samples.ebi -O3 --emit-llvm -o build/channels
grep -nE 'unpredictable|select i1|load i32,' build/channels/samples{.before,}.ll
```

Compare the two reads in the original LLVM IR with the selected offset and one load in the optimized `sample/2`. A short slice still follows its own path without reading anything. Use `--no-inline` to see which pairs depend on inlining. [`late.ebi`](../tests/conditional_memory/late.ebi) puts the two reads in separate helpers. The marker leaves inlining decisions to the normal pipeline.

At `-O2` or `-O3`, Ebi examines residual branches after ordinary LLVM optimization. A mark opts into [conditional address selection](../spec/11-runtime-interop.md#conditional-memory-access) when the target proves that the two paths match. Ordinary LLVM optimization still runs on unmarked code. The marker makes no promise about the final machine instructions. A roughly even split can still be easy to predict, for instance when the outcomes alternate. Check the [paired measurements](../benchmarks/native/conditional_memory/README.md) on representative inputs before using it.

The target can pair integer reads or two matching sequences of integer stores. For stores, both paths must write the same values in the same order. For reads, the first load on one path pairs with the first on the other path and so on. Each pair needs the same width and alignment, though neighboring pairs can differ. Only the selected address is read. The compiler then rebuilds each joined field from the values on its two incoming edges. A field can use an earlier read twice or return the fields in different orders. In [`tracks.ebi`](../tests/conditional_memory/tracks.ebi), `track/3` reads 32, 16 and 32 bits in sequence. Short inputs still bypass all three reads.

When LLVM keeps several fields in registers, the same marked decision can select between already available integer values at a join. The compiler checks each incoming edge separately, including loop-carried values. It never runs an arm's arithmetic, dereference, call or cleanup on the other path to make the values available. The [retained table example](../benchmarks/native/conditional_memory/fields/README.md) returns both versions after the last successful update. It also illustrates the cost of marking a predictable choice. Any uncertainty about the actual decision after inlining, the incoming values, the lifetime of a borrowed field or intervening effects leaves the branch in place.

Several fields can use one selected byte offset. In `press.ebi` the channel starts at byte 0 or 8. Its 32-bit and 64-bit fields lie 4 and 16 bytes beyond that start in both channels. The compiler can use the selected start plus those distances. If a field accessed later has a lower byte offset, the compiler can subtract the common distance instead. The original accesses still occur in order, with the channel identifier and padding untouched.

This works only when an earlier index is available on the same path and both outcomes prove the same exact displacement on the same base. A converted store can also expose existing LLVM address choices in the reads supplying its value. Each such read must match the checked field. The mark on the store cannot authorize a new branch conversion in the lookup. The [shared offset measurements](../benchmarks/native/conditional_memory/shared/README.md) show when a shorter calculation helped and where execution time increased.

When an address test depends on a choice between opposite zero-or-one integers, keeping both available can consume an extra register. For a verified byte index, Ebi can retain the later value and flip its low bit at the original choice. It checks both values even when one was previously unselected. A profile weight on the marked branch does not override opt-in. An earlier integer choice with its own metadata stays intact. The [slice example and measurements](../benchmarks/native/conditional_memory/schedule/README.md#non-table-and-build-checks) cover predictable and randomized inputs.

A build with this transformation enabled independently regenerates the requested artifacts before publication. The ABI check alone cannot establish which source decision authorized a selected access. Builds already subject to independent replay use that same check. This extra compilation step can be noticeable on small ordinary functions, as the [build measurements](../benchmarks/native/conditional_memory/results.md#build-cost) show.

The current proof covers an ordinary host entry and its supported private calls. Programs requiring a runtime context, including process stacks and mailbox operations, use a different calling convention throughout the program. Those paths retain ordinary lowering. A fixed host contract protects the entry and its checked call closure. Other functions in the same module can still use the optimization. A profile cannot supply the opt-in or veto a matched choice based on its frequency. Training counters, guards, calls and cleanup operations still require their own effects and ordering.

## CPU selection for integer reductions

```sh
build/native/ebi build benchmarks/ebi/bench_sum.ebi -O3 \
    --cpu dispatch --cpu-limit avx2 --emit-asm --opt-report -o build/sum
```

The compiler uses the proof for the unsigned unit-step reduction, including the checked fallback. A batch needs at least one eligible reduction. Leave loop versioning enabled and use `-O2` or `-O3`. The host must expose a stable common CPU feature set to all callers. The baseline path handles lengths below 64 without touching the selector cache. On the first longer call the selector checks CPU and OS register support. Its result is shared across the module. Calling the public query also initializes the cache.

Read `cpu_dispatch` in the ABI report to find the actual symbols. The sample's query is `uint32_t ebi_cpu_v1_9_bench_sum(void)`. It returns 0 for baseline, 1 for AVX2 and 2 for AVX-512. The ceiling can lower this choice. It cannot force an unsupported version. Omit `--cpu-limit` for the AVX-512 ceiling. Strict floating-point functions stay on the baseline path. For [reproducible timing](../benchmarks/native/README.md#cpu-dispatch-and-profile-measurements), separate the first probe from steady-state calls.

## Cross-module linking

```sh
build/native/ebi build tests/llvm_lto/shop.ebi tests/llvm_lto/rates.ebi \
    tests/llvm_lto/audit.ebi -O3 --lto thin --opt-report -o build/shop
```

The `audit` module calls `shop`, which calls `rates`. Each optimized input has a declaration for the actual imported public scalar call. Inspect a bitcode file with `llvm-dis-21 build/shop/audit.lto.bc -o -`. Repeat with `--no-inline` to examine the retained calls. The ordinary object path can have private copies of the same functions.

| Requested mode | Files for one host link |
|---|---|
| Ordinary | The complete set of ordinary `.o` files. |
| `--lto thin` | One `.lto.obj` per module. |
| `--lto full` | The entry module's single combined `.lto.obj`. |

Use `lto.objects` from any member's ABI report for the complete optimized list. These are x86-64 ELF objects. The `.lto.bc` files are LLVM bitcode inputs. Linking the ordinary and optimized sets together would define the same entries twice. All modules in an optimized group must be rebuilt together, including when switching back to ordinary outputs.

## Training and using a profile

This example uses the compiler-rt profile archive for Clang 21.1. The training and evaluation commands deliberately use different inputs. The host checks the Ebi results against a separate reference implementation. Its printed elapsed time includes validation.

```sh
set -eu
runtime=${PROFILE_RT:-$(clang++-21 --print-file-name=libclang_rt.profile-x86_64.a)}
test -f "$runtime"
mkdir -p build/profile
build/native/ebi build tests/llvm_pgo/orders.ebi tests/llvm_pgo/tariff.ebi \
    -O3 --profile-generate -o build/profile/train
clang++-21 -std=c++20 -O3 tests/llvm_pgo/host.cpp build/profile/train/*.o \
    -Wl,-u,__llvm_profile_runtime "$runtime" -o build/profile/train-host
LLVM_PROFILE_FILE=build/profile/orders.profraw build/profile/train-host train
llvm-profdata-21 merge build/profile/orders.profraw -o build/profile/orders.profdata
build/native/ebi build tests/llvm_pgo/orders.ebi tests/llvm_pgo/tariff.ebi \
    -O3 --profile-use build/profile/orders.profdata --opt-report -o build/profile/use
clang++-21 -std=c++20 -O3 tests/llvm_pgo/host.cpp build/profile/use/*.o \
    -o build/profile/eval-host
build/profile/eval-host evaluate
```

To use a separately installed runtime, export `PROFILE_RT` with its archive path before running the example. Set `-DEBI_PROFILE_RUNTIME=/path/to/libclang_rt.profile-x86_64.a` when configuring CMake to enable the training and measurement tests if Clang cannot find the archive.

For LTO, keep the same `--lto` setting in both builds. Substitute the optimized object group for the ordinary objects in **both** host links. The ordinary objects remain a separate comparison build. The training link needs the profile runtime. The final host does not.

Each `profile.functions` row identifies a symbol, record, control-flow hash and counter count. During use, `observed` records whether training reached the function. Cold entries and unobserved errors remain callable. Merge complete profiles. A sparse merge that drops untrained functions is incomplete. The identity includes the source snapshot, target, compiler version, specialization and code generation settings. Training and use can request different diagnostic reports.

Add `--verify-only` to the original LTO or profile build command to check the existing batch in place. The compiler regenerates the artifacts privately and compares all requested bytes, including the reports and bitcode. The check does not load the published objects, update a running host or replace files. An unsuccessful rebuild leaves the previous batch intact. The LTO and profile modes use ordinary entries without a process context, host adapter or additional target requirements. LTO can also [dispatch verified local reductions](../spec/11-runtime-interop.md#cpu-dispatch-in-an-lto-group) while importing scalar computations. To train a dispatched build, add the same `--cpu dispatch` and optional `--cpu-limit` options to both Ebi commands and use a program with an eligible reduction. The [test driver](../tests/llvm_lto_dispatch/driver.cpp) exercises two reductions with different length bounds. Its [integration test](../tests/llvm_dispatch_profile.py) trains ordinary and optimized groups and checks the selected versions. Preserve zero-count records when merging. A CPU that used only one version during training can produce a profile for the full set of generated versions. The program chooses a supported version again on the execution host. `--cpu native` remains incompatible with profiling.

When rebuilding Ebi with a different host C++ compiler, use the [cross-build check](../tests/README.md#rebuild-the-same-artifacts-with-different-ebi-binaries) to compare complete batches and replay the original publications. Keep the LLVM release, inputs, paths, target and code generation options fixed. A difference in the requested IR alone can cause a read-only check to fail.

See the [runtime specification](../spec/11-runtime-interop.md#profile-guided-optimization) for the scope of these guarantees.
