# Movable read-only bytes and slices

[Native resource runtime](README.md) · [V1.6 byte heap](../../spec/06-regions.md#gc-bytes) · [Runtime contract](../../spec/11-runtime-interop.md)

With `EBI_ENABLE_GC=ON`, [ebi_views.h](ebi_views.h) provides a controlled heap for read-only bytes. Each `ebi_rt_context` owns its objects and roots. This subset supports explicit root registration, synchronous callbacks, and a moving garbage collector that the host triggers explicitly. The runtime does not yet provide layouts or root maps for general Ebi values or support suspension and resumption of arbitrary functions. With the [byte heap disabled](README.md#optional-moving-byte-heap), the host can still use ordinary borrowed slices for as long as the input remains valid.

## Compiling local read-only literals

In the [supported use cases](../../spec/06-regions.md#gc-bytes), `B = gc:hint(<<7,9>>)` creates a read-only object private to the process. LLVM keeps a root ID for B. The expression `byte_size(B)` queries the length associated with that root. The call `ebi_mem:write(H, Offset, B)` uses `ebi_rt_v1_view_write_to_buffer` to write the current contents to a heap or arena buffer while the source is pinned. The generated code drops the root on exit. The host can explicitly trigger collection, and process exit also reclaims the storage.

The `probe/0` function in [rooted.ebi](../../tests/placement_gc/rooted.ebi) yields after creating the object. The owning fiber can trigger relocation while the process waits and resume it after delivery. The ABI field `byte_root_offsets` lists the byte offsets of the root IDs in the [resident process frame](mailbox.md#storage-during-a-wait). The process table already holds these registered roots, so the collector skips the raw frame bytes.

## Keeping slices valid across garbage collection

1. Call `ebi_rt_v1_view_create` to copy the input once and obtain a source root. An empty input permits a null pointer.
2. Call the checked code through `ebi_rt_v1_view_apply(&result, ctx, source, callback, user)`. The entire source object stays pinned for the call. On success, the returned pointer and length must describe a range within this call's input. An empty slice at the end is valid. The runtime creates a new root using the source object, the offset from the original allocation, and the length. Creating the slice copies no data.
3. Drop the source root with `ebi_rt_v1_view_drop`, then trigger relocation with `ebi_rt_v1_view_collect`. The entire source object stays live as long as the result root is valid. All aliases share the relocated storage.
4. To access the slice again, pass the result root to `ebi_rt_v1_view_apply`. Use a null first argument for read-only access. Each time, the callback receives the current base address plus the offset. Save only the root across a wait. Never retain a raw pointer supplied to a callback.
5. Drop the result root when finished. The next collection reclaims objects that have no roots and no native operations pinning them.

A root is a process-private ID. Copying the ID by value creates another reference to the same root. Dropping the root through any copy invalidates all copies. To give a slice an independent lifetime, create a new root with a projection callback. Query `ebi_rt_v1_view_info` for the source ID, offset, length, and relocation generation. The source ID supports identity comparisons only within the same process. It cannot grant access to the parent slice.

## Roots while a process waits

Finish the projection and return from the callback before [`yield` or `receive`](mailbox.md) saves the state. Store only the root ID in the pending state. Once the wait record exists, the runtime preserves the entire set of registered roots until the process resumes or exits. Attempts to create or drop a root, run a callback, or change the quota during the wait return `EBI_RT_NOT_OWNER`. While the process waits, only the owner may query `view_info` and trigger `view_collect`. Other threads may read `view_stats`. Taking a statistics snapshot does not pin the object or interfere with entry and release of execution intervals. After relocation, the resume function uses the same ID to reacquire the slice and drops the root when finished. A resumption attempt that finds no matching message leaves the roots in place.

## Quotas, failures, and exit

Each object is subject to the `max_allocation` limit set at process creation. The byte heap has a separate payload quota that defaults to `UINT64_MAX`. Use `ebi_rt_v1_view_set_quota` to change it. Objects count against the quota until reclaimed. Aliases incur no additional charge. The collector prepares every object to be moved before updating all base addresses together and reclaiming unrooted objects. Temporary duplicate data and bookkeeping use additional physical memory. If allocation fails, all previous addresses, roots, and collection counters remain intact.

A callback can trigger collection while the source is pinned. Pinned objects stay in place, and other eligible objects can move. If the callback fails, the runtime returns its original status without retrying it. If it throws a C++ exception, the runtime reports `EBI_RT_TRAP`. The result slot stays unchanged if the projection is out of bounds, the source root becomes invalid during the callback, or the process has exited. Exit invalidates every root. Data still in use by native operations remains live until the last callback finishes. Wait for all users to finish before destroying the process object.

## Verification

Run these commands from the repository root.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
ctest --preset native -R '^(native_views|llvm_views|placement_gc)$'
```

- [native_views](tests/views.cpp) checks aliases, empty slices, rejection of access from another process, quotas, allocation failure partway through relocation, and thread restrictions during native intervals. It also tests collection, root removal, and process exit while an object is pinned. During both kinds of wait, it moves slices, rejects remote resumption, resumes on the original fiber, and checks contents, generations, and final reclamation.
- [llvm_views](../../tests/llvm_views.py) compiles [bench_parse.ebi](../../benchmarks/ebi/bench_parse.ebi) at `-O0` and `-O3` and links a test-only checked entry point with the production runtime. The [driver](../../tests/llvm_views.cpp) forces collection before and after parsing. On success, it rejects use of the root from a different worker, triggers another local relocation, and compares the bytes individually. Error cases cover short headers, exceeded limits, and truncated input. Measurements go to `build/native/aot-views/views.json`.
- `ctest --preset no-gc -R '^llvm_views$'` runs the same 20 success cases and 6 failure cases. It directly checks the base address and length of each borrowed result and verifies that failures leave the result slot untouched. The report goes to `build/no-gc/aot-views/views.json`.
- [placement_gc](../../tests/placement_gc.py) checks imports in the actual machine code, host symbols, quotas, root offsets, relocation across waits, and data contents at `-O0` through `-O3`. It covers normal execution, exceptions, tail calls, and cancellation. The `no-gc` and `llvm` presets verify that the target rejects unsupported operations and preserves the previous release.
