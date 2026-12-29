# Typed heap objects, binding versions, and conditional matching

[Runnable example](../examples/heap/heap_demo.ebi) · [Syntax](../spec/01-syntax.md#versions) · [Storage and quotas](../spec/10-library.md#heap) · [Implementation stages](../spec/README.md#stages)

## Run an LLVM AOT object from a C++ host

Follow the [build instructions](../README.md) to set up LLVM 21.1 and Clang 21 on Linux x86-64. From the repository root, build the compiler and the [native runtime](../src/runtime/README.md), then link the [C++ host](../examples/heap/main.cpp) with the object file that Ebi generates. A normal build of this example requires no prover.

```sh
cmake --preset native
cmake --build --preset native --target ebi ebi_runtime --parallel 4

src=examples/heap/heap_demo.ebi
build/native/ebi check "$src" --dump-core --dump-runtime
build/native/ebi build "$src" -O2 -o build/heap-demo
clang++-21 -std=c++20 -Isrc/runtime examples/heap/main.cpp \
    build/heap-demo/heap_demo.o build/native/src/runtime/libebi_runtime.a \
    -pthread -o build/heap-host
build/heap-host
```

The last command prints `{ok,{41,42}}`. The host prepares a result slot with two `uint32_t` fields for `heap_demo:main/0` and passes a dedicated resource environment. See `entries` in `build/heap-demo/heap_demo.abi.json` for the entry symbol, field offsets, and alignment. The host reads the result only when the entry point returns status code 0. Before destroying the environment it checks that quota usage, the number of live handles, and the number of storage blocks in use have all returned to zero.

By default, the host sets both the quota and the per-allocation limit to 4 bytes. Running `build/heap-host 3` lowers only the quota to 3 bytes. It should print `Ebi status 16` to standard error and exit with code 1. In this module, `atoms.enomem` is 16, corresponding to `{error,enomem}`. Consult the ABI report for the specific build when interpreting tagged errors. The runtime's C functions use a separate `ebi_rt_status` code.

In the example, `swap/2` reads a snapshot, then calls `replace/2` to change the value to `42`. Finally, `take/1` consumes the object and returns 4 bytes to the quota. `Old` still holds `41`.

```erlang
-spec swap(u32(), u32()) -> {ok, {u32(), u32()}} | {error, atom()}.
swap(Initial, Next) ->
    maybe
        {ok, C} ?= heap:new(Initial),
        Old = ebi_heap:load(C),
        C := replace(C, Next),
        {ok, {Old, ebi_heap:take(C)}}
    end.

-spec replace(unique(ebi_heap:cell(u32())), u32()) -> ebi_heap:cell(u32()).
replace(C, Next) ->
    ok = ebi_heap:store(C, Next),
    C.
```

<a id="placement"></a>

## Choose where to store a value

If `V :: u32()` holds 8, `heap:new(V)` creates a four-byte object and `ebi_heap:take(C)` retrieves 8. With the same input, `heap:alloc(V)` allocates eight bytes of storage, none of which are readable yet.

| Use case | Syntax | Storage and reclamation |
|---|---|---|
| Pure number or record | `X := X + 1` | Success creates a new binding. Existing aliases and closures retain the original value |
| Fixed type with a unique owner | `heap:new(V)` | Fully initializes a `cell(T)`. `load` takes a snapshot, `store` requires exclusive write access, and `free` and `take` consume ownership |
| Independent byte buffer | `heap:alloc(N)`, `heap:zalloc(N)` | The first leaves the buffer uninitialized. The second makes N zero bytes immediately readable. Each buffer can be freed individually. Once the entire buffer is readable, it can be frozen with `freeze` |
| Buffers with a shared lifetime | `arena:alloc(A,N)`, `arena:zalloc(A,N)` | Allocations count against the specified region's quota and are reclaimed together on region exit. Requires `-ebi([arena]).` |
| Bounded local construction | `stack:hint({X,Y})` | Requires stack placement at the construction site. [Scheduling and suspension conditions](native-stack.md) determine whether the native stack or the process stack is used |
| Process-private read-only bytes | `B = gc:hint(<<7,9>>)` | Currently limited to fixed byte literals bound directly in a function clause. Use `byte_size(B)` to get the length or lend the bytes to `ebi_mem:write/3`. The runtime keeps a root for the movable object across waits |

The older `ebi_heap:alloc(V)` still initializes an object with the given value. `ebi_mem:alloc(N)` and `ebi_mem:alloc(A,N)` still zero the storage. For stack placement, remove the old `-ebi([stack]).` switch and use `stack:hint(Constructor)` at the construction site. The hint cannot move an existing object onto the stack. Disabling `EBI_ENABLE_GC` retains stacks, independent heap allocations, and arenas. In that configuration, the compiler reports `E_TARGET_CAPABILITY` at each use of `gc:hint`.

In the [placement example](../examples/heap/placement.ebi), `assemble/0` copies `EB` from an arena, appends `I`, and returns `{ok, <<"EBI">>}`. `first/0` borrows one byte from a zeroed region and returns `{ok, 0}`.

```sh
build/native/ebi check examples/heap/placement.ebi --dump-core
build/native/ebi build examples/heap/placement.ebi -O2 -o build/placement --emit-llvm
```

Remove the final `write` in `assemble/0` and the compiler reports the gap `[2, 3)` at `freeze`. Ranges include the start and exclude the end. A write or copy makes a range readable only on success. Failure, renaming, and transfer leave gaps intact. The compiler tracks known arguments, branches, tuple fields, and exceptional exits. When it cannot determine a range statically, the runtime tracks the actual ranges written in each generation. Before a `read`, a copy from the buffer, a slice, or a freeze, it checks the bounds and then the entire visible range. A gap produces `badarg` and yields no data. Valid empty ranges are readable. A buffer being freed may still contain gaps.

[Newer checked interfaces](interfaces.md) record the region of the original allocation and which parameters can carry partially initialized buffers. Calls through an older interface require every buffer argument to be fully readable. The caller evaluates all arguments before checking them together and remains responsible for cleanup if the check fails.

### Types and layout

A library can [publish a checked template](../spec/04-numbers-layout.md) using `-export_ebi`. For example, the [typed cell helper](../tests/record_moves/transform.ebi) needs no concrete sample in its own module. The interface retains the source and storage constraints of the reachable private helpers. A [client](../tests/record_moves/typed.ebi) supplies the concrete payload. Every instantiation checks the layout, ownership and proof obligations again before native emission.

The compiler can infer `T` from an explicit result type such as `{ok, ebi_heap:cell(u8())} | {error, atom()}` or from an initial value that already has a machine representation. On its own, `heap:new(41)` leaves the width unspecified. A concrete payload can contain machine integers through 128 bits, machine floats, tuples, [native records](../tests/heap_updates/typed_sample.ebi), finite tagged alternatives, and fixed-length machine arrays. Generic aliases and functions retain storage constraints until specialization. A bare integer, a dynamic slice, a closure, a resource, or an unresolved parameter cannot supply a concrete cell layout.

The compiler and runtime use a single [native layout](../spec/04-numbers-layout.md#cell-layout) for each instance. For example, declare a record with `-layout(sample, native).`. With `tag :: u8()` and `count :: u32()` at offsets 0 and 4, the record costs 8 bytes against the quota. Reads and writes transfer only the meaningful fields, and value comparisons ignore padding. The same rules apply recursively. A tagged sum stores an ordinal and the active fields of its constructor. A fixed array stores its elements inline. Loading or taking an array yields a snapshot independent of the original backing storage. Rebuild the provider and its consumers together after any change to the layout contract.

In the [payload examples](../tests/heap_updates/cell_payloads.ebi), `choice(array(3,u32()))` has five alternatives. On Linux x86-64 the ordinal occupies one byte and the active fields start at offset 4. The object always costs 16 bytes. Storing `none` copies one byte, storing `{some,Values}` copies 13, and storing an `#entry{}` copies 6. Loading a snapshot clears the other bytes. An empty tuple or zero-length array costs zero bytes and still has an independent owner, generation and cleanup obligation.

The [checked interface](interfaces.md#comparing-a-contract-across-modules) records the concrete storage requirements at each call and callback reference. The examples exercise several ways to choose a layout.

| Function | How it selects a layout |
|---|---|
| `by_length/2` | One function reference is applied at lengths 0 and 3. Each use selects and verifies its own layout. |
| `replace_all/2` | Both the length and element type vary. The call from `floats/2` uses `array(3,f32())`, which occupies 12 bytes aligned to 4. The call from `wide/2` uses `array(2,i128())`, which occupies 32 bytes aligned to 16. |
| `indexed/2` | The first array fixes `N = 2`. The second array, the cell and the record field all have length 3. The source signature retains `ebi:succ(N)` for checking. The runtime entry checks the actual counts of both arrays. |
| `command/1` and `result/2` | The code stores values returned through the status ABI. Declaration order determines the stored ordinals, even though the native success status is always zero. |

The [suspension examples](../tests/placement/cell_waits.ebi) exercise both owners and snapshots. In `embedded/2`, the process keeps the handle and its cleanup flag while waiting. In `snapshots/2`, the original object has already been consumed when the process yields. Its two independent 20-byte snapshots occupy offsets 16 and 36 of a 64-byte process frame on Linux x86-64. In `tagged/2`, two alternatives start their first array at the same offset. A single snapshot and its discriminator survive the yield. The `snapshot_images` entries in the ABI report identify the defining reads, slots and array offsets. The runtime writes each snapshot directly to its slot and resumes using the same frame. Aliases share the image, and waiting adds no copy or heap charge. Cell images and sequence temporaries remain subject to the shared scratch space bound.

When allocating or writing a native record, every reachable branch must use the same declaration. A record with the same name from another module or a hand-written tuple cannot stand in for it, even if field order, widths, and tags match. A read can project fields structurally, but reading a value does not give it a record identity. To [select a value before allocating](../tests/heap_updates/cell_select.ebi), use `case`, `if`, or conditional matching to compute a scalar or a record with a common layout. LLVM merges fields of the same declared record before performing the outer operation. Distinct record tags can instead form a [tagged union](variants.md#passing-a-tagged-value-to-native-code). A shared projection selects from the active record. Writing the whole union requires a cell declared for that union. A join can retain distinct live owners on different paths. The native target rejects a join when it cannot determine the selected owner and its cleanup.

A branch can also [select a cell](../tests/record_moves/paths.ebi) from the original record or from its replacement. Both paths must agree on the payload type. Check each operation against [the permissions on every path](../tests/record_partial_move.py). For example, joining an owner with a read-only borrow permits `load`. A `store` requires write access on both paths, and `take` requires ownership on both.

A `cell` and a `buffer` draw on the same per-process quota for manual allocations. Exceeding the single-object limit takes precedence and returns `{error,system_limit}`. An insufficient remaining quota returns `{error,enomem}`. Evaluation of the initial value, including any side effects, precedes the allocation request. Failed initialization publishes no owner. A failure before commit preserves the previous value. An exception after commit leaves earlier writes in place. Implicit destruction counts as a separate `drop` effect.

## Understand control flow

- For an existing variable, `X = V` tests equality. Use `X := V` only in a sequence of statements in a function or a `maybe` block, with at least one statement following it. If the right-hand side throws, the new version never takes effect. You cannot update a binding captured from an outer scope.
- In `C := replace(C, Next)` the checked call takes ownership of the old value and delivers a new owner. Old aliases become invalid. The compiler rejects `C := ebi_heap:store(C, Next)` because `store` returns `ok` and the original object still requires cleanup.
- The [record example](../examples/heap/record_move.ebi) uses `R := R#r{t = update(R#r.t)}` to pass one owned cell to `update/1`. The function takes the cell through a `unique` parameter and returns it after writing `42`. The earlier snapshot still holds `82`. After the call, `Old#r.other` remains readable while `Old#r.t`, `C` and the whole old record are invalid. See the [field and alias rules](../spec/05-ownership.md#updates).
- A nested call like `R := R#r{t = g(f(R#r.t), late())}` protects the result of `f` until entry to `g`. If `late()` fails, the caller releases that result. Independent sibling cells keep their original owners. For a nested record, bind each intermediate projection before the update and rebuild in reverse order.
- Use `P ?= E` only at the top level of a `maybe` block. In an ordinary block a mismatch immediately returns the entire right-hand value. A successful match in the final position also preserves the entire right-hand value. Statements in the enclosing sequence continue normally. Exceptions propagate as usual. Support for `else` is pending.
- A [named Monad](../spec/02-types.md#conditional-match) changes the input to each matching step. `P ?= E` compares outer names, `P <- E` shadows them, and `R := R#r{t <- E}` installs the value delivered by the selected instance. A plain field in that block is installed directly. End the block with a result of the same constructor. A rejected pattern requires `fail/1` if the checker cannot prove success.
- Repeated occurrences of a variable must have equal values at runtime. Generic parameters can stand for the same value, and a mismatch preserves the original type. When passing generic fields in a map, required constant keys match by name or numeric value. Unrelated fields and key order do not affect inference.
- [Parentheses and unary signs](../tests/heap_updates/maybe_forms.ebi) can appear in the first item of a block. In `case N of _ -> maybe (N) end`, `maybe` is an ordinary call. In `case N of _ -> maybe (N) + 1 end end`, the inner expression is a block. If several parses are valid, the parser favors the ordinary call or operation at the first point where the parses differ. Whitespace has no effect. Use `'maybe'(N)` for an explicit call. The [message ordering example](../tests/heap_updates/maybe_order.ebi) shows how to distinguish forms that return the same value. The [names](../tests/heap_updates/maybe_names.ebi) in `#r.else`, `R#r.end`, and `m:after()` do not affect how the parser pairs block delimiters.
- Compare the two forms in [`encode/1` and `encode_case/1`](../tests/heap_updates/bindings.ebi). With zero quota they return `{error,enomem}`. With sufficient quota they can write and freeze one byte. A two-byte input returns `{error,bounds}`, runs the destructor once, and restores the quota.

## Run the record examples

With the native compiler and runtime built above, these two commands build standalone executables. Each prints `42`. Open the corresponding `.before.ll`, `.ll` and `.allocation.json` files in the output directory to inspect the generated code and handoffs.

```sh
build/native/ebi build examples/heap/record_move.ebi -O2 --standalone \
    --link-runtime build/native/src/runtime/libebi_runtime.a \
    --emit-llvm --allocation-report -o build/record-move
build/record-move/record_move.run

build/native/ebi build examples/heap/record_retry.ebi examples/heap/step_result.ebi \
    examples/laws/monad.ebi -O2 --standalone \
    --link-runtime build/native/src/runtime/libebi_runtime.a \
    --emit-llvm --allocation-report -o build/record-retry
build/record-retry/record_retry.run
```

[`record_retry:run/2`](../examples/heap/record_retry.ebi) starts with two independent cells containing the same number. The only Monad input is the result of `attempt/2`, used by the field bind. Its named [`step_result`](../examples/heap/step_result.ebi) type also determines how to handle the earlier Boolean pattern.

```erlang
maybe
    true ?= Enabled,
    R := R#r{t <- attempt(R#r.t, true)},
    save(R)
end
```

| Input | Effect | Result |
|---|---|---|
| `false, 82` | `fail/1` runs before `attempt/2`. Both cells are dropped. | `{error, pattern_mismatch}` |
| `true, 8` | The retry sees `5`. The error skips `save/1` and both cells are dropped. | `{error, exhausted}` |
| `true, 42` | The first attempt succeeds. | `{ok, {42, 42}}` |
| `true, 82` | The retry reads `42`. Only the target was written. | `{ok, {82, 42}}` |

The caller retains `other` while `attempt/2` is running. On normal return, the continuation takes `other` at creation because `save/1` takes both cells. If `bind/2` skips the continuation, its stored cell still needs cleanup. On success `save/1` takes each cell exactly once and returns their values. See [closure capture rules](../spec/05-ownership.md#closure-captures) and the [retry test](../tests/llvm_retry_field.py) for call counts, exceptions and cleanup order.

**Migrating an ordinary match.** In a block that only uses `?=`, a registered Monad input now selects its instance. `X ?= fetch()` matches the successful payload. To compare the full returned value, bind it with `=` or use `case`. A plain tuple that happens to contain `ok` has no registration. Use a statement for conditional matching or `t <- E` in a version update. The field spelling `t ?= E` is invalid.

## Native objects and reports

For a cell or buffer handoff, follow `holder` from `acquired_at` through the `binding` rows to its receiving argument, result or consuming operation in `handoffs`. A path such as `.2` denotes the second tuple element, the first field after the record tag. The four counters in `transfer` cover only the handoff. A replacement allocation or an explicit write in the callee has its own cost. See the [ownership guarantee](../spec/05-ownership.md#ownership-transfer-adds-no-allocation).

Build again in the same output directory to generate a checked interface, LLVM IR before and after optimization, and the accompanying reports.

```sh
build/native/ebi build examples/heap/heap_demo.ebi -O2 \
    --emit-interface --emit-llvm --layout-report --opt-report --allocation-report \
    -o build/heap-demo
```

Inspect `build/heap-demo/heap_demo.abi.json` and the `.layout.json`, `.opt.json`, and `.allocation.json` files alongside it. The `cells` section lists operation IDs, source locations, declaration identities, recursive shapes, field offsets, and charged sizes. The compiler checks the read-only descriptors of actual LLVM calls against the checked program, then rebuilds the ELF file with the same compilation settings and compares the two. For typed operations inside `try`, if the first step of `after` is a direct `free(C)`, it also checks that exit paths pass through that cleanup. Normal and exceptional paths may each have their own copy of the cleanup instructions. No path may run both copies. This check can detect object substitution before delivery. It relies on the correctness of the compiler, LLVM, and the runtime.

The `updates` section reports provenance, copying, and machine artifacts separately. `input` uses one-based numbering. A `result_path` of `root` means the function returns the owner directly. `source_write_on_return` indicates whether source checks confirm a write to that input on every normal exit. `pending` lists checks still to be performed. A cost or underlying storage identity without supporting evidence remains `null`.

| Checked implementation | Result origin | Old input payload | What the compiler can check |
|---|---|---|---|
| [`move_set`](../tests/heap_updates/move_set.ebi) | `input` | No snapshot observed | One write at a constant offset, return on success, and cleanup on failure. Checks data flow in the IR before and after optimization and in x86-64 ELF |
| [`checked_offset`](../examples/heap/checked_offset.ebi) | `input` | No snapshot observed | One write at the supplied `u64()` offset, return on success, and cleanup on failure |
| [`cell_updates`](../tests/heap_updates/cell_updates.ebi) | `input` | No snapshot observed | A whole-value `store` of `u8` or `u32`, with either parameter order and simple aliases. Checks the handle, descriptor, new value, width, and cleanup on failure |
| [`readback`](../tests/heap_updates/readback.ebi) | `input` | `snapshot` | Source checks reject `no_copy` even when the program subsequently ignores the old data |
| [`renewset`](../tests/heap_updates/renewset.ebi) | `fresh` | No input snapshot observed | A replacement with the same capacity has a separate allocation and cleanup obligation. Source checks reject `in_place` |

The `source_write_on_return` check can track `ok` through status aliases, branches, and checked functions. The result is `established` only when every normal exit confirms a successful write to the designated object. Ignoring a failure, returning the original value after catching an error, or updating only another object leaves the result `unknown`. The `write.validation` field separately lists checks on buffer writes and writes to scalar and flat-record `cell` values before optimization, after optimization, and in the ELF file. Other forms retain only the source summary.

<a id="linked"></a>

### Verify the shared library

```sh
build/native/ebi build examples/heap/heap_demo.ebi -O2 \
    --emit-interface --emit-llvm --layout-report --opt-report --allocation-report \
    --link-runtime build/native/src/runtime/libebi_runtime.a -o build/heap-linked
```

Start with `build/heap-linked/heap_demo.link.json`. In a single-module report, `object_sha256` identifies the `heap_demo.o` from the preceding example. A multi-module report lists each module and its `object_sha256` in `members`. Both reports use `runtime_sha256` and `image_sha256` to identify the runtime and the shared library. The compiler keeps a copy of the verified runtime, independently rebuilds the final ELF file, compares every byte, and checks each function's length, relative position, and instruction bytes unaffected by relocation. `runtime_call_sites` counts resource calls and tail jumps in the final code whose destinations have been individually checked. This static count cannot predict how many calls a particular run will make. After these checks, the compiler tries loading the image from a sealed memory file and verifies public entry points, actual symbol addresses, and the resource ABI. The separate `.abi.json` report still describes the relocatable object.

Current support covers the baseline Linux x86-64 CPU. The batch must include a `cell` operation or a checked resource update. With multiple modules, the first `.ebi` is the entry module. Each member retains its own object and `.abi.json`. The entry module also gets a `.so` and a `.link.json` for the batch. This requires a native configuration without sanitizers, the C++ toolchain selected at build time, `memfd`, and `/proc/self/fd`. Data stacks and mailboxes are outside the current scope. If optimization removes every native resource call, `--link-runtime` reports `E_LINK_UNSUPPORTED`. The runtime must match the production library from the compiler build byte for byte. This check trusts the local toolchain and system libraries. `future_loads` remains `unbound`. Subsequent loads or hot replacements by another program require separate verification. `cost` remains `null`.

### Preserve a previous batch

Use a dedicated output directory if possible. When updating a native batch with object or write relationships, the compiler rebuilds and compares each object, report, and selected program representation. Model output cannot replace a target or interface retained in the same batch.

When rebuilding the same target, omitting an option removes any corresponding reports, IR, assembly, or shared libraries that the compiler can identify as belonging to the previous build. The compiler reads `companion_sha256` in `.abi.json` to establish which files belong to the batch and detect accidental edits. This check does not authenticate their origin. If a file has changed, is a symbolic link, or has uncertain ownership, the build reports `E_OUTPUT_COLLISION` and preserves the previous batch. Inspect the files first or rebuild in a clean directory. For older source packages, see the [interface revalidation rules](interfaces.md).

<a id="checked-update"></a>

## Require in-place updates and zero copies of the old payload

The [checked update example](../examples/heap/checked_update.ebi) declares `-check({set/2, [in_place, no_copy]}).` On success, `in_place` requires the function to return an object with the same generation, backing storage, and capacity. `no_copy` requires the update to make no copy of the old payload. You can request either guarantee separately. Writing the new data has a separate cost. Neither guarantee implies `zero_alloc` or `no_alloc`.

Set up the full toolchain following the [Rocq and Iris instructions](rocq.md), then build the `native` configuration shown at the top of this page. The [manifest](../examples/heap/checked_update.memory) identifies the actual write in `set/2`. These Bash commands build once, then use the same inputs to revalidate the entire published batch.

```bash
export EBI_ROCQ="$PWD/build/rocq/bin/rocq"
export EBI_ROCQCHK="$PWD/build/rocq/bin/rocqchk"
args=(build examples/heap/checked_update.ebi -O2 -o build/checked
      --verify-memory examples/heap/checked_update.memory
      --emit-rocq build/checked/Checked.v
      --link-runtime build/native/src/runtime/libebi_runtime.a)
build/native/ebi "${args[@]}"
build/native/ebi "${args[@]}" --verify-only
```

In `build/checked/checked_update.link.json`, inspect `updates` for `requirements`, `proof`, `failure`, and the byte counts for the old and new data. Once the compiler certifies the update, both requirements are individually marked `verified`. The individual object in `.abi.json` remains `pending`. Both `check` and [v3 interfaces](interfaces.md) record only source-level findings. With `--verify-only`, the compiler checks the proof again from the original inputs, rebuilds the target, compares each file, and verifies the sealed load image without rewriting the output directory. The scope for later loads remains `future_loads=unbound`.

### Dynamic offsets

[`checked_offset.ebi`](../examples/heap/checked_offset.ebi) writes a binary into a four-byte buffer. Its [manifest](../examples/heap/checked_offset.memory) selects the write in `set/3`. For example, `patch(1, <<65,66>>)` yields `<<0,65,66,0>>`. An empty write at offset four succeeds. A nonempty write there fails the `ok` match, so the function releases its input once. The guarantees apply to `set/3`. The wrapper still allocates and freezes the buffer.

```bash
args=(build examples/heap/checked_offset.ebi -O2 -o build/checked-offset
      --verify-memory examples/heap/checked_offset.memory
      --emit-rocq build/checked-offset/Offset.v
      --link-runtime build/native/src/runtime/libebi_runtime.a)
build/native/ebi "${args[@]}"
build/native/ebi "${args[@]}" --verify-only
```

In `checked_offset.abi.json`, `write.offset_input` is 2 and `write.binary_input` is 3. Both identify one-based positions. A constant write uses `write.offset` instead. Existing packages that describe this function without the offset source need to be rebuilt.

### Current verification scope

Each manifest selects one operation. Use one `--verify-memory FILE` per entry. The [multi-entry test](../tests/verified_batch.py) checks distinct proofs and update reports for two functions using the same template. All three forms accept simple aliases and return the original owner directly on success.

| Proof request | Parameters | Operation |
| --- | --- | --- |
| `write-v1` | `unique(buffer())` and `binary()` in either order | Write at a nonnegative 64-bit integer constant and match the result against `ok`. |
| `write-at-v1` | `unique(buffer())`, `u64()`, `binary()` in that order | Use the second argument directly as the offset and match the result against `ok`. |
| `cell-replace-v1` | `unique(ebi_heap:cell(T))` and `T` in either order | A single `store` replaces a `u8()`, a `u32()`, or a supported flat native record. |

- The call requires exclusive access to the process environment and a valid, independently allocated object. An unassigned resource table can be used directly. A process context must be on its owning system fiber with no pending suspension. The new data, old payload, and result slot must be disjoint. A buffer can be partially initialized. Only the range actually written gains read access. Cleanup on error frees only the input whose ownership the call took. For records, the byte count for new data is the sum of the field sizes. A `u8()` and a `u32()` together account for 5 bytes written, while the allocation still costs 8 bytes.
- The first set of enforceable guarantees requires a [reviewed production configuration](../cmake/RuntimeReview.json). The current configuration uses Linux x86-64, Ubuntu Clang++ 21.1.8 (6ubuntu1) with the default Release flags, LLVM 21 archive tools, GNU ld.bfd, and isolated loading with glibc. The build checks each source file, compilation command, rebuilt object, and archive. Before certifying an update, the compiler checks the actual linked symbols, relocations, loaded bytes, and system library origins. `LD_AUDIT`, `LD_PRELOAD`, `LD_LIBRARY_PATH`, and `LD_BIND_NOT` must all be empty. See `reviewedUpdates` and `reviewFailure` in `build/native/src/llvm/runtime_identity.hpp`.
- The build rejects a mandatory guarantee if it lacks a proof for the same operation, a reviewed runtime, or target evidence. Ordinary syntax and builds that omit those requirements remain available. The guarantee excludes multiple writes, arbitrary branches, general allocation costs, and external reloads.

## Verify source semantics

Follow the [Rocq and Iris instructions](rocq.md) to prepare the full toolchain. Each manifest selects one entry point and the exact location of an operation.

```sh
for proof in swap replace write encode
do
    build/ri-iris/ebi verify examples/heap/heap_demo.ebi --prover rocq \
        --verify-memory "examples/heap/$proof.memory" --dump-core \
        --emit-rocq "build/Heap_$proof.v"
done
```

- [`cell-swap-v1`](../examples/heap/swap.memory) checks the initialized object, logical size, snapshot, and final value. It accepts direct writes, restricted helpers that take ownership, and updates to a single record field. Record templates require naturally aligned layouts.
- [`cell-replace-v1`](../examples/heap/replace.memory) checks `replace/2` directly on a caller-supplied object. It supports whole-value replacement for both scalar types and for naturally aligned flat records. It checks that success returns the original object and that failure performs cleanup with the old value and restores the quota. The input object must be disjoint from any storage retained by the caller.
- [`write-v1`](../examples/heap/write.memory) checks the designated input, constant offset, unwritten ranges, return on success, and cleanup on failure.
- [`cell-after-v1`](../tests/rocq/cell_after.ebi) protects a typed load and division with `try/after`. An explicit free precedes return or rethrow.
- [`write-at-v1`](../tests/rocq/write_at.ebi) accepts a dynamic `u64()` offset and takes ownership of the input. [`write-mut-v1`](../tests/rocq/write_mut.ebi) lends exclusive write access and leaves disposal with the caller. [`read-at-v1`](../tests/rocq/read_at.ebi) checks an independent snapshot from a borrowed input. All three have [source-level proofs](rocq.md#dynamic-ranges). Only the owned write qualifies for the separate [native update checks](#dynamic-offsets).
- [`encode-v1`](../examples/heap/encode.memory) checks fixed-size allocation, a write at offset 0, cleanup on mismatch, and ownership transfer on freezing. Both conditional matching and an explicit `case` are supported.

The `iris` configuration with Rocq, Iris, and the native runtime enabled can emit a source model and a link report in the same batch. Using `--emit-interface` with `--verify-memory` produces a [v4 or v5 package that requests fresh verification](interfaces.md#memory-replay).

```sh
build/ri-iris/ebi build examples/heap/heap_demo.ebi -O2 \
    --prover rocq --verify-memory examples/heap/replace.memory \
    --emit-rocq build/heap-checked/Replace.v --dump-core --dump-runtime \
    --link-runtime build/ri-iris/src/runtime/libebi_runtime.a -o build/heap-checked
```

Find `write` and `value` on the `rocq verified memory` line. Match them to the corresponding `source` and `value_id` under `operations` in `build/heap-checked/heap_demo.abi.json`. Under `updates`, `write.success_result` describes return on success and `write.failure_drop` describes cleanup on failure. The separate `build/heap-checked/heap_demo.link.json` report lists the hashes of the batch's object file, runtime, and shared library.

Check `axioms=[]`, the operation location, and `memory scope` in the output. The [step model](../src/rocq/Storage.v) handles a single owner, logical fields, quota, and faults. The compiler applies fixed templates to checked syntax and cleanup events and checks each item after erasure. An [independent audit](../src/rocq/StorageAudit.v) restates the observations. A result of `runtime=unbound` means the source theorem has yet to be connected to the actual allocator, machine code, and loading environment. Arbitrary splitting and recombination of borrows, arbitrary loops, and paths across suspension points remain outside the scope.
