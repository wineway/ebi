# 10 Standard library interfaces and error semantics

[Specification](README.md) · [Previous — Proofs and erasure](09-proof-erasure.md) · [Next — LLVM AOT and interoperability](11-runtime-interop.md)

This chapter draws on `approved-plan.md`, section 2 (lines 355–405, 480–519), section 3 (lines 683–826, 899–918, 946–955), section 4 (lines 1104–1122), section 5 (lines 1460–1466, 1478–1490), and section 6 (lines 1704–1723). It lists the interfaces for which the plan gives names or contracts. V1.5 defines the semantics of buffers, arrays, and slices. V1.6 extends native execution and variable-length sequences. V2.2 adds the corresponding dependent constraints.

<a id="placement"></a>

## Explicit allocation and initialization

| Checked operation | Success result | Initialization and disposal |
|---|---|---|
| `heap:new(V)` | `{ok, unique(ebi_heap:cell(T))}` | Initialize the entire cell with V. Apply the type, layout, quota, and cleanup rules of [`ebi_heap:alloc(V)`](#heap) |
| `heap:alloc(N)` | `{ok, unique(ebi_mem:buffer())}` | N bytes, initially unreadable. Free the buffer independently or freeze it after full initialization |
| `heap:zalloc(N)` | Same as above | Equivalent to `ebi_mem:alloc(N)`. All bytes start at zero |
| `arena:alloc(A,N)` | `{ok,B}`, where B is a child buffer of A | N bytes, initially unreadable. Release the buffer with A |
| `arena:zalloc(A,N)` | Same as above | Equivalent to `ebi_mem:alloc(A,N)`. All bytes start at zero |

N is a nonnegative byte count. The call `heap:new(V)` uses V as the initial value. The call `heap:alloc(V)` uses V as the size. When `V :: u32()` and V equals 8, the two operations use 4 and 8 bytes respectively. A standalone allocation returns `{error,system_limit}` if it exceeds the per-block limit and `{error,enomem}` if quota or memory is insufficient. If the arena lacks enough space, the operation returns `{error,enomem}` and leaves the cursor and existing contents unchanged. A successful zero-length allocation still has its own identity.

Uninitialized allocation does not zero the payload. Even if the underlying bytes happen to be zero, reads may access only initialized ranges. Validate ownership, generation, and bounds before checking initialization. A destination range becomes readable only after a successful write or a successful copy from an initialized range. A valid empty range is always readable. Initialization must cover the entire visible range for `read`, copy sources, readable slices, snapshots, and transfers across a boundary that cannot preserve initialization information. The operation `freeze` requires the entire buffer to be initialized. The `check` command reports `E_UNINITIALIZED` for a statically known gap. Dynamic accesses check before reading and report `badarg` on a gap without returning any contents. Failure never extends an initialized range. After the freeze operation takes ownership, it handles any subsequent failure.

The analysis tracks buffers along reachable control flow, distinguishing tuple fields, aliases, and argument transfers. It covers match failures, exception handlers, and `after`. An out-of-bounds result causes no write and cannot establish an uninitialized read on an unreachable branch. Evaluate known integer operations, `byte_size/1`, and short-circuit conditions in the order of the original expression. [Guard exceptions](01-syntax.md#guard-evaluation), including integer or floating-point division by zero, reach the same handlers and cleanup as exceptions from ordinary expressions. A skipped operation creates no exceptional path. If the gaps in the visible range contain more bytes in total than all candidate writes could cover, report `E_UNINITIALIZED` even when the exact gap locations are unknown. Check all other statically unresolved ranges at runtime. Both `element/2` and pattern destructuring preserve the state of the field they select. Count overlapping portions of writes with the same starting offset only once. When a later branch determines a previously used offset, length, or capacity, recheck earlier writes under the actual constraints of that path. When one binding appears in several argument positions or tuple fields, all those positions must satisfy the same conditions. Track origins by binding and version. Conclusions about a position in an earlier version cannot carry over to the new version.

Passing a buffer between functions preserves the initialization state of the underlying handle. For direct calls with source available for checking, track reads, writes, and return origins using the actual arguments. The `.ebii` v3 summary records the heap or arena origin of each uninitialized allocation by function and operation order. It lists the parameter positions at which checked exports can accept partially initialized buffers. Imports must reconstruct these entries from source. When calling an older package that does not declare this capability, check the full capacity of each buffer argument after evaluating all arguments and before transferring ownership. The caller handles cleanup if a check fails. Even zero-length buffers require handle identity checks. Including an older module in a new package must preserve the original transfer constraints.

## Standalone buffers in `ebi_mem`

The signatures below use two module-local types. The opaque type `buffer()` represents buffers, and `reason()` represents atoms that identify errors. Outside the module, use `ebi_mem:buffer()` or the [type shorthand](01-syntax.md). Offsets and lengths are in bytes.

```erlang
-spec alloc(non_neg_integer()) ->
    {ok, unique(buffer())} | {error, reason()}.
-spec read(borrow(buffer()), non_neg_integer(), non_neg_integer()) ->
    {ok, binary()} | {error, reason()}.
-spec write(borrow_mut(buffer()), non_neg_integer(), binary()) ->
    ok | {error, reason()}.
-spec copy(borrow(buffer()), non_neg_integer(),
           borrow_mut(buffer()), non_neg_integer(), non_neg_integer()) ->
    ok | {error, reason()}.
-spec free(unique(buffer())) -> ok.
-spec freeze(unique(buffer())) -> binary().
```

| Call | Normal behavior | Failure or restriction |
|---|---|---|
| `alloc(N)` | Check the allocation limit and process quota, then create a zero-initialized standalone buffer of fixed capacity N bytes | Return `{error,enomem}` or `{error,system_limit}` with no new destruction obligation |
| `read(B,O,L)` | Read L bytes starting at O and return an independent, immutable snapshot. It stays valid after a write to or release of the source | Return `{error,bounds}` on an out-of-bounds read |
| `write(B,O,Data)` | Write `byte_size(Data)` bytes starting at O | Return `{error,bounds}` on an out-of-bounds write. Never truncate, grow the buffer, or write partially |
| `copy(Src,SO,Dst,DO,L)` | Check both source and destination bounds before copying L bytes | V1 requires two distinct, nonoverlapping buffers. Reject the same buffer even for disjoint ranges |
| `free(B)` | Consume ownership of the standalone buffer and release it early. A checked call returns `ok` | Forbid release during an active borrow, double release, and subsequent access |
| `freeze(B)` | Consume ownership of the standalone buffer and return the **entire buffer** as an immutable binary. The operation may transfer storage if it can guarantee no future writes. Otherwise it copies the data | If result construction fails after ownership transfer, the freeze operation cleans up and raises an exception. The caller must never release the buffer again |
| `alloc(A,N)` | Reserve a disjoint, zero-initialized child buffer of N bytes in arena A. Return `{ok,B}` on success | Insufficient capacity returns `{error,enomem}` and leaves the cursor unchanged. The region reclaims the child buffer |

Only owners of standalone buffers can call `free/1` or `freeze/1`. To retain the contents of a borrow, slice, or buffer inside a region, read a snapshot during its lifetime. See [regions](06-regions.md) for arena creation and exit.

When a [local allocation contract](05-ownership.md#memory-contract) is required, the proof for `alloc/1` must distinguish an excessive size, insufficient process quota, and permitted failures of the underlying allocator. It must account for quota already in use and prove success when the size is valid, sufficient quota remains, and no other fault occurs. Failure must preserve the contents of existing objects and the quota balance. Even a successful zero-byte request returns a handle with its own identity and cleanup obligation.

### Bounds and low-level errors

First check that O and L are nonnegative integers, then that `O =< N`, and finally that `L =< N - O`. Validate the offset before subtraction and conversion to machine integers. Machine overflow must never bypass a check. An empty operation at the end is valid. Reject known negative offsets statically. Dynamic entry points validate the actual arguments first.

| Operation on a valid B of capacity 4 | Result |
|---|---|
| `read(B,0,4)` immediately after allocation | `{ok,<<0,0,0,0>>}` |
| `read(B,4,0)` | `{ok,<<>>}` |
| `write(B,4,<<>>)` | `ok` |
| `write(B,3,<<1,2>>)` | `{error,bounds}` with all 4 original bytes unchanged |
| `read(B,5,0)` | `{error,bounds}` even though the length is zero |

For calls that bypass checked entry points, low-level validation follows a fixed order. Check the handle structure first and report `badarg` for a forged handle. Next check process ownership and report `not_owner` for a handle belonging to another process. Then check liveness and report `closed` for an invalidated handle. Other invalid arguments produce `badarg`. Valid nonnegative arguments outside the bounds produce `bounds`. These defensive errors leave the success types of checked `free/1` and `freeze/1` unchanged. Invalidate the handle before reusing storage. If native accesses are still in progress, wait for the last one to finish. An old handle must never refer to reused storage.

<a id="heap"></a>

## Typed objects in `ebi_heap`

Outside the module, write the full opaque type `ebi_heap:cell(T)`. There is no new shorthand. The following signatures use the module-local name. The compiler identifies the five built-in operations by module, function, and arity.

```erlang
-spec alloc(T) -> {ok, unique(cell(T))} | {error, enomem | system_limit}.
-spec load(borrow(cell(T))) -> T.
-spec store(borrow_mut(cell(T)), T) -> ok.
-spec take(unique(cell(T))) -> T.
-spec free(unique(cell(T))) -> ok.
```

Record values passed to `alloc` or `store` must come from the same declaration and layout on every reachable path. Aliases, branch joins, and identical tags, arities, or field widths cannot turn a different record or bare tuple into an instance of that declaration. Values of the same declared record may join even when field values differ. The constraint still applies to values passed through checked parameters, function results, or aggregate projections. For known tuple positions and known keys in map patterns, preserve the projection's origin on each reachable branch. Evidence from only some branches is insufficient to determine the layout.

Infer `cell(T)` from an explicit result context first. Otherwise use the known [machine representation](04-numbers-layout.md#cell-layout) of the initial value. A standalone `alloc(41)` lacks a machine format, so the diagnostic must request a signature. Resolve nested fields and array lengths before allocating. The cell is invariant in its payload, including signedness, declaration identity, constructor order, and array length. Later writes preserve the type. A snapshot owns the value of each active field and every array element independently of subsequent mutation or release. A failed write leaves the previous value intact. Uninitialized allocation, raw pointers, type reinterpretation, and mixing with the `ebi_mem` byte interfaces are prohibited.

Permissions on a cell apply to the resource itself. For example, `borrow_mut(ebi_heap:cell(array(2,u32())))` grants exclusive access for whole-value replacement. It grants no mutable slice into the object. A read-only borrow permits a snapshot and forbids replacement or consumption. Every slice derived from a snapshot follows the lifetime of that snapshot. Temporary storage must remain valid for every use, including across a suspension.

A fixed array obtained by `load` or `take`, including a field of a larger snapshot, remains independent of the source object across waits. Use [resident process storage](06-regions.md#resident-process-frames) for a snapshot needed on resumption. The wait retains no native pointer and does not add a cell operation, copy or heap charge. Reclaim the storage with the activation on completion, failure or cancellation.

| Operation | Normal result and responsibility on failure |
|---|---|
| `alloc(Initial)` | Evaluate the initial value once, allocate and fully initialize the object, then return `{ok,C}`. Failure rolls back the reservation and leaves the caller with no new destruction obligation |
| `load(C)` | Return an independent snapshot. Writes and release leave the old value unchanged. If reading the value fails, the borrow ends and the owner remains valid |
| `store(C,V)` | Evaluate and check all of `V` before committing once. Return `ok`, preserving the original storage, generation, and quota usage. A failure before commit preserves the old value. A later exception leaves the committed write in place |
| `take(C)` | Consume the object and return its last value. If result construction fails after ownership transfer, clean up and propagate the exception |
| `free(C)` | Consume the object and return `ok`. Owners that have been neither consumed nor transferred are destroyed under the [default rules](05-ownership.md#updates) |

Typed objects share the process quota `Q` with `ebi_mem`. Let `S` be the object's physical size, `L` the per-object limit, and `U` the amount in use. First check `S > L` and return `{error,system_limit}` if true. Then check `S > Q - U` and return `{error,enomem}` if true. Failure of the underlying allocation also returns `{error,enomem}`. Perform these checks before any potentially overflowing addition or narrowing conversion. Disposal invalidates the handle and refunds the quota exactly once. Account for table entries, results, and snapshots separately.

```erlang
-spec swap(u32(), u32()) -> {ok, {u32(), u32()}} | {error, atom()}.
swap(Initial, Next) ->
    case ebi_heap:alloc(Initial) of
        {error, Reason} -> {error, Reason};
        {ok, C} ->
            Before = ebi_heap:load(C),
            ok = ebi_heap:store(C, Next),
            {ok, {Before, ebi_heap:take(C)}}
    end.
```

With an adequate per-object limit and no other faults, `swap(41,42)` returns `{ok,{41,42}}` when 4 bytes remain and `{error,enomem}` when 3 bytes remain. Both paths restore quota usage to its original level on exit.

## The `packet` example module

```erlang
-module(packet).
-export_ebi([encode/1]).
-export([preview/1, encode_binary/1]).

-spec encode(binary()) -> {ok, buffer()} | {error, atom()}.
encode(Data) ->
    case ebi_mem:alloc(byte_size(Data)) of
        {error, _} = Failure -> Failure;
        {ok, B} = Result ->
            case ebi_mem:write(B, 0, Data) of
                {error, _} = WriteError -> WriteError;
                ok -> Result
            end
    end.

-spec preview(binary()) -> {ok, binary()} | {error, atom()}.
preview(Data) ->
    case encode(Data) of
        {error, _} = Failure -> Failure;
        {ok, B} ->
            Snapshot = ebi_mem:read(B, 0, min(16, byte_size(Data))),
            ok = ebi_mem:free(B),
            Snapshot
    end.

-spec encode_binary(binary()) -> {ok, binary()} | {error, atom()}.
encode_binary(Data) ->
    case encode(Data) of
        {error, _} = Failure -> Failure;
        {ok, B} -> {ok, ebi_mem:freeze(B)}
    end.
```

- Call `encode/1` with inputs of 0, 256, and 257 bytes. On success, the capacity equals the actual byte count. Both `B` and `Result` refer to the same resource. The write borrows `B` temporarily. Success forwards the existing result, whose inferred type is `{ok,unique(buffer())}`, and transfers ownership to the caller.
- An injected allocation failure returns the original error without running a destructor. For an injected write failure or exception, end the exclusive borrow first, then clean up exactly once and preserve the original error or exception. The compiler must reject a version that releases `B` before returning `Result`.
- When the read returns normally, `preview/1` explicitly releases the buffer once, even if the result is an error. If the read raises an exception, an implicit destructor cleans up. Omitting the explicit release also permits cleanup at scope exit. The source must stay live until the read finishes.
- After freezing, `encode_binary/1` exposes only ordinary data. Account separately for the outer result wrapper and any copying. An external host can obtain results only through public entry points and cannot obtain the resource from `encode/1` directly. When the native entry point's return descriptor specifies `release = ebi_rt_v1_release_binary`, the host calls that release function once after its last use of the snapshot. The host must never treat the snapshot as a buffer handle.

<a id="unpredictable"></a>

## Marking a hard-to-predict decision

`ebi:unpredictable(Condition)` accepts one `boolean()` expression and returns the same value. It tells the compiler that the developer expects this decision to be hard to predict. A regularly alternating sequence can be evenly split and still predictable. The marker makes no claim about the relative frequency of `true` and `false`.

When source syntax expands into several operations, keep the marker on the result of the entire expression, including a result delivered through a callback. For example, `ebi:unpredictable(R#flags.enabled)` marks the value of `enabled`. A field with an integer type fails the Boolean check. Constructor tags, literal record defaults and proof arguments must satisfy the same check even when their types are known directly.

A pattern cannot carry the marker. Check this rule after record expansion and on [discarded paths in `maybe`](01-syntax.md#immutable-versions-and-conditional-matching). Recheck both expression and pattern rules on definitions imported from a checked interface.

```erlang
case ebi:unpredictable(IsLeft) of
    true -> read_left(Data);
    false -> read_right(Data)
end
```

Use the marker directly on a `case` subject, an `if` or clause guard test, or an actual Boolean argument to a private dispatcher in the same module. Passing `ebi:unpredictable(IsLeft)` to a function leaves its signature, parameter positions and calling convention unchanged. Only when every incoming argument for that parameter is explicitly marked and the compiler can trace that exact parameter to the decision can the dispatcher use the opt-in. A marker on one use does not select a different test of the same expression.

The marker does not permit new guard operations, speculation or additional memory accesses. It requests [conditional address selection and merging of available scalar fields](11-runtime-interop.md#conditional-memory-access) wherever the compiler can prove that transformation legal. It does not guarantee branchless machine code.

## Arrays, slices, and tuples

| Operation | Checkable contract |
|---|---|
| `ebi_array:fill(N, Init)` | Create a contiguous array of fixed length. Evaluate the initial value once. Reusing it requires `Copy` |
| `ebi_array:from_tuple(Xs)` | Evaluate each element once in order. Determine a uniform element format from the expected type or fields |
| `ebi_array:get(A,I)` | Fetch an element if the subscript is statically valid and the element is copyable. V2.2 constrains the subscript with `fin(N)` |
| `ebi_array:at(A,I)` | Check dynamically and return `{ok,Value}` or `{error,bounds}` |
| `ebi_slice:sub(Data,O,L)` | Create a view over a proven range of elements without copying the payload. Allow an empty range at the end |
| `ebi_slice:checked_sub(Data,O,L)` | Check dynamically and return `{ok,Slice}` or `{error,bounds}`. The view is read-only even if the source permits writes |
| `ebi_slice:checked_sub_mut(Data,O,L)` | Borrow an exclusive range of initialized bytes from a writable buffer or writable byte view. Return `{ok,Slice}` or `{error,bounds}` |
| `ebi_slice:put(S,I,Byte)` | Write a single `u8()` at the zero-based relative index of an exclusive byte slice. Return `ok` or `{error,bounds}` without modifying any byte on failure |
| `ebi:tuple_all(Xs)` | Accept a tuple of resolved unary Result values. Return all successful values in field order or the leftmost error |
| `ebi:tuple_sequence(Xs)` | Use the resolved Applicative. For empty input, call `pure({})`. Otherwise combine the fields in position order |

See [arrays and views](04-numbers-layout.md) for restrictions on writable slices and noncopyable elements. The expression `ebi:tuple_map(M,Ts)` maps types. See [tuple expansion](03-generics.md) for the shapes, results, and ownership transfer conditions of value operations.

## Evaluation order for sequence operations

```erlang
sum_selected(Data) ->
    Squared = ebi_array:map(fun square/1, Data),
    Large = ebi_array:filter(fun above_nine/1, Squared),
    ebi_vector:sum(Large).

square(X) -> X * X.
above_nine(Y) -> Y > 9.
```

In this example, the context establishes a contiguous input array of at most 4096 `u8` elements, `u16` squares, and a `u32` sum. Complete the entire map in order, then filter in order, and finally reduce the retained elements in order. Filtering preserves relative order and produces a sequence that owns its data and records the number of retained elements. The retained elements may be noncontiguous. The result cannot inherit the input's static length or be treated as a slice of the source array.

- For input elements 0, 2, 3, and 4, the squares are 0, 4, 9, and 16. Only 16 survives the filter, so the sum is 16. The maximum sum is `4096 × 255² = 266342400`. This optimization case requires a single traversal with no intermediate container allocations when the callbacks and reduction provably terminate without exceptions, the elements are copyable, destruction is unobservable, and the intermediate values serve only as representations that can be eliminated.
- Replace the callbacks with versions that can fail. For inputs 1 and 2, suppose the second map call raises `map_second` and the first filter call would raise `filter_first`. The operation must raise `map_second` first and make no filter calls. Interleaving operations per element must never cause the filter exception to occur first.
- Keep the staged implementation unless equivalence is established for evaluation counts, the first exception, termination, allocation failures, destruction, aliasing, floating-point rounding, and region lifetimes. Never elide explicit resource allocation, growth, or observable quota failures.

## Modules awaiting full interface definitions

The table lists the minimum planned operations. Each operation still needs a full name, signature, complexity specification, and error table. Documentation for users must spell out generic constraints, retention of borrows, possible allocations, failures, and cleanup responsibilities.

| Module | Specified scope |
|---|---|
| `ebi_mem`, `ebi_math` | Additional bulk copying, filling, comparison, and basic integer and floating-point operations that preserve bounds, errors, and rounding |
| `ebi_vector`, `ebi_string` | Variable-length contiguous sequences, filter results and reductions, capacity reservation, UTF-8 validation, and slicing. Resolve active borrows before growing storage |
| `ebi_hashmap`, `ebi_sort` | Lookup, insertion, deletion, sorting, and searching. Key equality, comparator effects, and stability still need precise definitions |
| `ebi_simd`, `ebi_io` | Baseline scalar fallbacks, vector implementations, bulk I/O, short reads and writes, cancellation, and buffer liveness contracts |

Ordinary library entry points must check the costs of callbacks and conversions across external boundaries for each operation. Native loops must never bypass allocation or bulk processing contracts by calling back through host wrappers for each element. Explicit vector types, `ebi_atomic`, and custom allocators are outside the V1 interfaces defined in this chapter.

### Native execution of numeric sequences

The native implementation may use private scratch storage with a statically checked capacity for intermediate numeric arrays and filter results. The storage remains local to the invocation. A filter appends accepted elements in order and only its initialized prefix is accessible. Validate physical element formats, storage bounds and result lifetimes. Reject unsupported escapes, suspension, recursive reuse or unbounded temporary layouts before publishing an object. Keep explicit resource allocation and failure observable.

The baseline completes each stage before starting the next. The compiler may combine a direct or single-use chain of `map`, `filter` and `sum` when the actual callback bodies, bindings and numeric domains establish that interleaving is unobservable. A declaration of purity alone is insufficient. Respect every floating-point rounding point and propagate the earliest exception. The build option `--no-sequence-fusion` preserves the staged implementation for comparison, independently of inlining and loop versioning. Report the selected operations and any retained intermediate storage.
