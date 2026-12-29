# 06 Stacks, caller regions, arenas, and process isolation

[Specification](README.md) · [Previous — Ownership](05-ownership.md) · [Next — Functions and effects](07-functions-effects.md)

This chapter draws on `approved-plan.md`, section 3 (lines 828–944), section 4 (lines 1194–1198), section 5 (lines 1460–1476), and section 6 (lines 1719–1729). V1.4 checks return regions and escape. V1.5 defines arena allocation and reclamation. In V1.7, explicit stack placement and caller result slots depend on target support.

## Scope and storage location

| Syntax | Scope and storage guarantees |
|---|---|
| Parameter of type `local(T)` | Accepts a value in the caller's region or an ordinary GC value. The recipient must keep references within the lifetime of the source region |
| Result of type `local(T)` | The result is valid only in the region specified by the contract. Track independent values, origins in parameters or fields, associated borrows, and newly created result slots. By itself, `local` allows heap allocation, stack allocation, or allocation elimination |
| `stack:hint(Expr)` | The outermost allocation must use the stack. Existing members retain their placement. The guarantee holds even with inlining and optimization disabled |
| `gc:hint(<<7,9>>)` | Creates a read-only payload on the current process's movable byte heap, subject to the [local usage rules](#gc-bytes) below |
| `arena N of A -> ... end` | Creates a region of N bytes for multiple sub-buffers and reclaims them together on exit |

`local` grants no permission to write, take ownership, or release a resource early. If the result of `choose(X,Y)` might refer to either input, it can be used only while both inputs are valid. On a path proven to have a single source, only that source's lifetime applies. Check borrow permissions separately under the [ownership rules](05-ownership.md).

Only explicitly qualified uses of `stack:hint/1` at supported construction sites have placement semantics. They require no `-ebi` declaration. Remove the obsolete `-ebi([stack]).` switch and replace the old prefix `stack Expr` with `stack:hint(Expr)`. The compiler must suggest these edits for both old source files and checked packages containing old source. `stack(X)`, `hint(X)`, `arena(X)`, atoms with these names, and functions of the same names in other modules retain their ordinary meanings. Only `arena N of A -> ... end` requires `-ebi([arena]).`

After the annotation is erased, the original construction retains its own value ID, construction site, and annotation site. The annotation constrains only the outermost new object. Evaluate each subexpression exactly once in source order. Construct the object directly in the reserved temporary slot or caller result slot. Creating a complete copy first, silently removing the reservation, or treating the annotation as a runtime call is forbidden. Existing members retain the lifetimes of their respective sources. Reject incorrect arity, use in patterns or guards, duplicate annotations, projections, record updates, and references to existing variables in place of a new construction.

<a id="gc-bytes"></a>

## Optional local read-only bytes

`B = gc:hint(<<7,9>>)` must be a standalone binding statement in the body of a function clause, with `B` a fresh variable. The only accepted binaries are `<<>>` and binaries in which each segment is an integer literal in `0..255`. Explicit bit widths, formats, dynamic segments, repeated annotations, and tuples are excluded. The type of `B` remains `binary()`. Its only permitted uses are as the direct argument to `byte_size(B)` or the direct source of `ebi_mem:write(H, Offset, B)`, which copies the contents into a standalone or arena buffer. The value cannot be returned, aliased, stored inside another value, captured, passed to another function, or used in a pattern or guard. Reject all unsupported constructions and uses.

Each execution of the binding allocates the actual payload and registers a root private to the process. The root stays live while the process waits at a `yield`, allowing the collector to move the object. After resumption, use the root to access the object's current location. Unregister the root when the call returns normally, unwinds on an exception, or transfers control to a tail call. Process exit cleans up all remaining roots. Account for the read-only byte quota separately from the explicit heap, stack, and arena quotas. The [collector](11-runtime-interop.md#gc-bytes) reclaims the payload after its root is removed.

Roots registered outside a `try` remain valid on entry to `catch` or `after`. Discharge any cleanup obligations acquired inside the block that are no longer live before handling the exception. If execution waits in a handler or during cleanup, continue to save and restore references through roots. Unregister the outer roots together on final exit from the call. This rule applies only to local roots that cannot be transferred.

## The current call's implicit region

Each function call has a temporary region. An ordinary `begin ... end` only groups expressions. A variable name going out of scope does not by itself pop the stack. Restore the stack top on normal return, during exception unwinding, and before a true tail call transfers control.

```erlang
-type interval() :: {byte(), byte()}.

-spec span(local(interval())) -> integer().
span({Lo, Hi}) -> Hi - Lo.

-spec wide(byte(), byte()) -> boolean().
wide(Lo, Hi) when is_integer(Lo), Lo >= 0, Lo =< 255,
                  is_integer(Hi), Hi >= 0, Hi =< 255 ->
    Pair = stack:hint({Lo, Hi}),
    span(Pair) > 64.
```

`wide(1,66)` returns `true`. The temporary tuple is valid within `wide/2`, and `span/1` retains no reference to it. V1.7 supports small tuples of immediate values, fixed-length buffers, and Plain Native records, tuples, algebraic data types, and fixed-length arrays whose sizes and alignments are known and within the limits.

- Recognized construction sites include `stack:hint(ebi_mem:buffer(256))`, `stack:hint(ebi_array:fill(256, 0))`, and `stack:hint(ebi_array:from_tuple({1,2}))`. Array element formats must be determinable.
- `stack:hint(X)` cannot move an existing variable. An ordinary function call cannot serve as an allocation site. Stack layouts for lists, maps, and closures remain outside this subset.
- If the target lacks a required capability, reject the build, identify the location, and suggest a rewrite that avoids the capability. If a supported target runs out of space, raise `error:system_limit` before writing and preserve the stack top as it was before the failure. Falling back to the heap or changing the result type to return an error tuple is forbidden.

<a id="native-stack"></a>

### Using the native stack when execution cannot suspend

Each process has a logical process stack that stays with the process. Its [system fiber](11-runtime-interop.md#fiber-affinity) can schedule other processes while it waits. A fixed owner does not keep a native call frame alive across a suspension. A worker thread's native stack is usable only while the corresponding call frame remains valid. V1.7 LLVM AOT may use a native call frame directly if all the following conditions hold. This choice also applies to functions without an explicit `stack` annotation. For `stack:hint(Expr)`, the target must also guarantee the object's stack placement and region lifetime.

1. The [runtime](11-runtime-interop.md#stack-scheduling) guarantees that preemptive process scheduling is disabled throughout the interval and that the same worker thread executes it. The compiler proves that neither the interval nor any reachable call [can suspend](07-functions-effects.md#no-suspend).
2. The native frame and the addresses of its stack objects remain valid from reservation through last use and cleanup. A slot supplied by a native caller must lie within the active worker's physical stack. Automatic storage duration alone does not establish its location. No reference escapes the frame, and no state needs to be resumed after the frame expires. References to movable objects in the frame have updatable roots. Reacquire addresses after the GC moves objects.
3. The work fits the scheduling budget. Peak native stack usage is bounded and sufficient space is available. Preserve the logical stack quota, the order of allocation failures, rollback on exceptions, and the space bound for tail calls.

Apply the suspension test to each candidate callee and every path it can reach through cleanup. A caller or process entry that can suspend may call a proven synchronous helper before a wait and again after resumption. Each call may use the native stack for local objects whose lifetime and borrows end inside its granted interval. An enclosing grant may cover a nested call when its bounds include the entire nested chain. A function that can suspend keeps its own region objects on the process data stack. Retain caller result slots and values needed across the wait there even when a synchronous callee writes them. A missing proof or denied grant selects process storage without evaluating arguments twice. Analyze spawned entries independently. Ordinary calculations can remain in registers, SSA or ephemeral machine temporaries.

<a id="resident-frames"></a>

### Resident process frames

Each activation that needs resumable data has one aligned, stable layout. Assign fixed slots to nonconstant values needed after a possible wait, including cleanup responsibilities, active `after` state, handles, offsets and required roots. Materialize each value at its definition or the incoming control-flow edge. A loop may reuse its slots. Do not duplicate an object already constructed in its process region. Reconstruct addresses of movable data through valid roots. No pointer into an expired native frame may survive.

When a fixed array from a [cell snapshot](10-library.md#heap) is live across a wait, use its own aligned slot in the activation for the complete snapshot image. The original `load` or `take` writes directly to this slot. Keep distinct snapshots separate. All projections of one image share its slot. Check each projected extent against the image and reconstruct its address from the owning frame and a fixed offset on resumption. Record the image's offset, extent and alignment separately from scalar slots and count its space once for each wait at which it is live. This requires an owned snapshot with a known layout and lifetime. Borrowed views and foreign addresses cannot supply that storage.

LLVM reserves fixed frame space with a checked cursor advance and restores it on completion. Growth must preserve older frame addresses. A suspended call retains its caller's frame and result slot through completion. A tail transfer reclaims the outgoing frame before reuse. Success, errors and cancellation release each frame exactly once. A failed reservation leaves prior frames and the logical stack top intact. Account for compiler-internal frame storage separately from the user-visible region quota. Preserve the original checks, effects and failure order for explicit reservations and caller slots. A region pop immediately invalidates its slot and returns its logical charge. An empty small backing block can be reused in the same execution interval. Release unused user blocks when yielding control to the scheduler. Count physical block allocations separately from logical reservations.

A wait registers only control state and a reference to the retained frame. Generated yields, receives and waiting calls must never build a temporary payload, copy a native stack or serialize the live values on suspension. Resume reads the required slots directly. See [runtime ownership](11-runtime-interop.md#resident-waits).

For recursive calls that may wait, LLVM checks the call graph after resolving supported callback specializations. It removes an edge from the graph for one scheduler turn only when every path to that call in its function crosses a successful resumption from an explicit `erlang:yield/0`. The remaining graph must be acyclic. An immediately ready receive, a timeout, an exceptional exit from a yield or a cleanup reached only after the call returns cannot guarantee this break.

Registering a `receive` can fail even when the expression has no timeout. Include this exceptional edge in control flow and liveness analysis. A variable used only in the enclosing `catch` or `after` must survive any earlier yield or non-tail call that can suspend before the receive.

Such cycles may retain non-tail callers. Each suspended caller keeps its own resident frame and result destination. The owning fiber completes the chain iteratively, including any further waits in a continuation. Native stack depth must stay independent of the number of suspended callers. A tail transfer releases its frame before entering the callee. Reject a recursive tail call if the callee cannot use the same result destination directly.

Recursion uses the same physical frame storage limits and separate logical region quota as other waiting calls. A failed segment allocation raises `error:system_limit` before the callee body runs. Propagate errors and release each pending obligation once. Cancellation retires the chain on its owning fiber.

If the compiler cannot establish the conditions, keep the process stack path. Reject the build if the target cannot honor a mandatory contract. At runtime, if only the remaining native stack space is insufficient, execution may switch to a verified process stack path before reservation and handoff. Insufficient logical quota or available stack space still raises `error:system_limit` as above. Never retry after writing, move an object with mandatory stack placement to the heap, or keep a live native stack address across suspension or a return from the owning frame.

## Constructing a return value in the caller's region

```erlang
-module(points).
-export([sum_coords/2, main/0]).
-type point() :: {byte(), byte()}.

-spec make_point(byte(), byte()) -> local(point()).
make_point(X, Y) ->
    P = stack:hint({X, Y}),
    P.

-spec sum_coords(byte(), byte()) -> 0..510.
sum_coords(X, Y) when is_integer(X), X >= 0, X =< 255,
                      is_integer(Y), Y >= 0, Y =< 255 ->
    {A, B} = make_point(X, Y),
    A + B.

-spec main() -> 0..510.
main() -> sum_coords(1, 2).
```

`points:main()` calls `sum_coords(1,2)` and gets 3. The caller reserves a slot, `make_point/2` constructs `P` directly in it, and the final expression returns the value. On return, the callee reclaims only its own temporary region. The tuple stays valid until the caller's region ends. The tuple requires no GC heap allocation, no copy on return, and no new return keyword. A host calling `main/0` receives only an independent integer result.

Determine each result slot's placement according to how long the **caller** needs the result. If `sum_coords/2` qualifies for a native interval and finishes using the result before it returns, it may reserve the slot in its own native frame. This remains valid when a surrounding function waits later, including calls across modules in the same checked batch. If the caller must wait for a message before reading the result, the slot must reside from the outset in a caller region that survives suspension. Even if `make_point/2` cannot suspend, it cannot return an address into its own temporary frame.

| Case | Outcome |
|---|---|
| Change the result of `make_point/2` to ordinary `point()` while retaining `stack:hint` | Reject the escape of a local object |
| Return ordinary `{X,Y}` as an ordinary `point()` | Construction on the GC heap is allowed |
| Return `B = stack:hint(ebi_mem:buffer(256)), B` as `local(buffer())` | The interface records the capacity. During the buffer's lifetime the caller may borrow it for reading or writing under the permissions it has acquired. It cannot separately call `free` or `freeze` on the buffer |
| Return an independently allocated buffer as `unique(buffer())` | Resource handoff and destruction rules apply. The lifetime is independent of the current call's region |
| Hide a temporary reference, short-lived borrow, or arena sub-buffer in a result, container, closure, or exception | Reject the escape if the reference cannot remain valid for the required lifetime. Report the allocation, return, and escape sites |

A result slot is required only for actual allocation in the caller's region. Source arity and call syntax stay the same. Pass slots only between checked interfaces with compatible calling conventions. Verify target capabilities, size, alignment, and representation at build and load time. External native entry points and unchecked dynamic calls cannot receive local stack results.

### Result slots and tail calls

1. After evaluating arguments in order, save the stack top, check the result slot requirements, and reserve the slot. A failed reservation leaves the stack top unchanged and commits no pending argument transfers. Nested transfers already completed remain in effect.
2. The callee sets up a separate temporary region after the result slot. Mutually exclusive branches may share a slot if their layouts are compatible. Nested calls save separate marks and must preserve live outer objects. Reject an unknown layout or a possible overwrite.
3. Once the result is fully constructed and all relevant `after` blocks have completed normally, reclaim the temporary region and deliver the result. If an exception crosses the call boundary, perform cleanup before restoring the stack top to its position before reservation. Preserve outer results and the original exception semantics.
4. For a true tail call, first finish evaluating arguments and complete all entry preparation that can fail. Preserve values awaiting transfer and any compatible result slot from the enclosing call. End borrows, clean up the remaining owners and current temporary region, then transfer control. Reuse a compatible result slot without a second reservation. Diagnose any argument that refers to a region about to be reclaimed and any slot that cannot be safely forwarded. Never silently turn constant-stack tail recursion into ordinary recursion.
5. Implicit cleanup must never add an `after` block that waits for a return at every iteration of a message loop. If an explicit `after` must wait for the call's result, preserve that order. The call cannot directly transfer control as a tail call.

A result slot eliminates GC heap allocation only for the corresponding object. A function-level `zero_alloc` check must also cover slot reservation, wrappers, temporary values, reachable calls, and exception cleanup. Preserve active regions and their origins across message waits, GC, resumption on the owning fiber, and fallback. Reacquire addresses when necessary. Resumption must never repeat side effects.

### Bounded tail calls

A chain of true tail calls must have a bound on native stack space, process stack space and simultaneously live temporary resources that is independent of the number of transfers. This applies to self calls and mutual calls, including programs without explicit stack allocation. Work, cumulative allocation counts and values deliberately retained by the program may still grow.

Tail position passes through the final expression of a block and the selected bodies of a terminal `case`, `if` or `receive`. In a terminal `andalso` or `orelse`, the selected right operand supplies the result directly. The left operand must return for the short-circuit decision. In a terminal `try` without `after`, a selected `of` body or a selected handler runs outside its own catch scope. It can transfer directly when it has no other pending continuation. An argument, a guard, a protected call with an active handler and a call whose result is still needed for cleanup retain their continuations.

When a final call such as `read(C)` borrows a cell or buffer that the caller owns, keep that owner alive through the call. A checked synchronous call can return for cleanup just as in `V = read(C), V` if the borrow cannot escape and the call edge lies outside every recursive cycle. This includes checking paths back through ordinary calls and resolved callbacks. On success, a returned error or an exception, discharge each outstanding obligation once in the same order as for the explicit binding. This rule grants no extension of region or result slot lifetimes.

Evaluate the arguments once in source order. On a loop backedge the new parameters take effect together. In `f(N-1, R, flip(L))`, reusing storage for the next tuple must preserve the old values of both `L` and `R` through argument evaluation and transfer.

For example, the recursive calls below reuse the same result destination. A failed argument evaluation must unwind the current call without entering the next one.

```erlang
-spec even(u32()) -> boolean().
even(0) -> true;
even(N) when N > 0 -> odd(N - 1).

-spec odd(u32()) -> boolean().
odd(0) -> false;
odd(N) when N > 0 -> even(N - 1).
```

The [native transfer checks](11-runtime-interop.md#native-tail-transfers) apply even at O0. A program that requires a returning adapter on a synchronous tail cycle must be diagnosed if the target cannot implement the cycle in bounded space. Ordinary non-tail recursion can retain a caller at each level.

## Arenas

```erlang
-ebi([arena]).

-spec head_copy(binary()) -> {ok, binary()} | {error, atom()}.
head_copy(Data) ->
    arena 64 of
        A ->
            {ok, B} = ebi_mem:alloc(A, 64),
            case ebi_mem:write(B, 0, Data) of
                ok -> ebi_mem:read(B, 0, byte_size(Data));
                {error, Why} -> {error, Why}
            end
    end.
```

If creation fails, return `{error, Reason}` immediately without executing the region body. On success, `alloc/2` carves nonoverlapping, initially zeroed sub-buffers from the remaining space. Insufficient space returns `{error, enomem}` and leaves the cursor unchanged. If a match such as `{ok,B} = ...` fails, reclaim the region before propagating the exception.

In this example, if arena creation and allocation succeed, an input of at most 64 bytes can be written and read back as an independent snapshot. A longer input returns `{error,bounds}` without a partial write. Arena handles, sub-buffers, and their slices cannot escape or be released separately. Reclaim the arena as a unit on every normal, failed, or exceptional exit.

The [initial memory contracts](09-proof-erasure.md#memory-proof) cover only the modeled operations on standalone buffers and typed objects within one process. Whole-region reclamation, borrows and resumption across suspension points, shared concurrency invariants, and external implementations require separate models. The rules in this chapter still govern stacks, arenas, suspension, and process isolation. Evidence of release for a local buffer cannot serve as evidence for an object in a region.

## Concurrency and isolation

[Typed objects](10-library.md#heap) and byte buffers share the owning process's quota for standalone resources. A typed object cannot be substituted for a stack allocation, arena suballocation, borrowed view, or resource owned by another process. Message and external boundary checks cover handles hidden in fields and closures. Process exit reclaims all remaining objects. Old handles cannot access storage that is later reused.

In V1, each manually managed resource belongs to a single logical Ebi process. Check tuples, lists, maps, closures, and hidden fields recursively. Handles, borrows, and local results must never leak through `!`, captures by `spawn`, shared tables, global or process-private storage, serialization, exception payloads, or exit reasons. A send expression still returns the value it sends. An ordinary send cannot transfer a unique resource.

| Operation | Decision |
|---|---|
| `Pid ! {payload, B}` where `B` is a standalone buffer | Reject |
| `{ok,Bin} = ebi_mem:read(B,0,N), Pid ! Bin` | Sending the snapshot is allowed. The original holder remains responsible for `B` |
| `Bin = ebi_mem:freeze(B), Pid ! Bin` | Sending the immutable data is allowed. `B` has been consumed |
| Send a function that captures a local slice | Reject even if the outer message contains no explicit handle |

The runtime performs final cleanup when a process is forcibly terminated. Process ownership checks and a process-private resource table alone cannot establish uniqueness within a process. Static guarantees depend on a checked program and a trusted runtime. Cross-process ownership transfer, restricted shared storage, and custom allocators each require separate evaluation in a later stage.
