# 05 Ownership, borrowing, transfer, and destruction

[Specification](README.md) · [Previous — Numbers and layout](04-numbers-layout.md) · [Next — Regions and processes](06-regions.md)

This chapter draws on `approved-plan.md`, section 3 (lines 571–826 and 922–944), section 4 (lines 1153–1198), and section 6 (lines 1704–1723). V1 defines resource semantics within a single process. Implementations may introduce local inference, control flow, higher-order calls, and runtime support in stages. Every optimization level must preserve the observable order of supported operations.

## Who owns a resource?

The runtime manages the lifetimes of ordinary lists, tuples, maps, closures, and immutable `binary()` values. The compiler must still track restricted fields inside aggregates. In V1, manually managed buffers and arenas store only bytes and are accessed through opaque handles. Ordinary binaries cannot be passed to `ebi_mem:free/1`. `unique` grants authority to dispose of a resource. The resource type determines its destructor. An ordinary value cannot acquire a release operation simply by being marked unique.

For an [explicit allocation](10-library.md#placement), initialization facts belong to the object and its current generation. Aliases, borrows, version updates, and handoffs all preserve those facts. A conditional write establishes new facts only on its success path. At a control-flow join, only ranges known to be initialized on every incoming path remain statically known. If static analysis is inconclusive, the runtime must check the range before access. An owner may release a partially initialized standalone buffer. Arena allocations cannot be released individually, frozen, or allowed to escape.

1. On success, `ebi_mem:alloc(N)` returns `{ok,B}`. The type of `B` is automatically `ebi:unique(ebi_mem:buffer())`. Failure creates no owner.
2. **A concrete resource parameter defaults to read-only.** Declare `borrow_mut(T)` for writes and `unique(T)` to take ownership. For a generic input or anonymous callback, apply [permission inference](07-functions-effects.md#permission-inference). The caller passes the value directly. The checked parameter determines whether the call borrows the value or transfers ownership.
3. **The compiler can infer ownership of a standalone resource in a result.** The resource in `buffer()` or `{ok, buffer()}` needs no explicit `unique`. Every path that returns the resource must establish its origin and ownership. The caller takes ownership on success.
4. Both normal and exceptional exits automatically destroy resources still owned by the exiting scope. The full-expression rules below govern cleanup of temporary results that are not retained. No `-auto_free` declaration is needed.
5. `ebi_mem:free(B)` releases a resource early, consumes the ownership associated with the binding, and cancels implicit destruction on that path. Release is forbidden while any borrow remains active.

| Position | Permitted actions | Prohibited actions |
|---|---|---|
| Parameter of type `buffer()` or `borrow(buffer())` | Read, reborrow for reading, or leave unused | Write, release, freeze, pass to a consumer, or return ownership of the resource |
| Parameter of type `borrow_mut(buffer())` | Read and write within the exclusive range, or temporarily reborrow for reading | Consume, move the existing owner out of the borrowed location, allow overlapping access, or return ownership |
| Parameter of type `unique(buffer())` | Take ownership on entry to the checked function, then read, write, transfer, release, or freeze | Use after consumption or conflict with an active borrow |
| Result of type `buffer()` or `unique(buffer())` | Return a standalone resource allocated here, taken from an input, or received from a checked call | Return a read-only borrow, a mutable borrow, or a buffer in a region as an independently owned resource |
| Checked read-only view in a result | Preserve the source parameter, range, and permissions so they remain traceable | Outlive any possible source or act as an owner |
| `local(T)` and `once(F)` | Limit the region lifetime and the number of calls, respectively | Infer write or disposal rights from locality or call count |

Resolve aliases by binding identity first, then determine permissions by position. The definition, caller, last read, pending destructor, and arguments to a specialization cannot increase a parameter's permissions. A named function with fixed resource types needs an explicit signature to write or take ownership. An anonymous function checks its body against any fixed permissions supplied by the context. For an open parameter, infer the least permission sufficient for all reachable paths. A permission diagnostic should identify both the parameter and the offending operation.

A permission around a whole tuple applies to its resource fields. For a union, first follow the complete field path through each alternative. Use known tags, arities and positions at each tuple boundary, including inside mode wrappers. Exclude an alternative only when the path cannot reach it. If several alternatives remain, satisfy every possible requirement. This rule applies equally to concrete calls, inferred parameters and callbacks. It requires no runtime permission check.

For example, in `{read, cell()} | unique({take, cell()})`, passing `{read, C}` borrows `C` and leaves it available to its owner. Passing `{take, C}` transfers it. For this declaration the latter mode has the same effect as writing `{take, unique(cell())}`. An unknown tag cannot establish a borrow.

A checked finite set of tags also constrains a projection. At each tuple boundary keep the intersection of the possible tags. Disjoint sets exclude that path. An open or unknown head cannot establish disjointness. For example, if `K` has type `read | peek` and both arms borrow, `op({K, C})` leaves `C` available even if an additional `take` arm transfers its payload. If the domain of `K` also admits `take`, the caller must provide ownership and cannot reuse `C`. These rules apply to stored callbacks as well as direct resource fields.

A single argument can carry the same handle under mutually exclusive tags or tuple arities. Check each feasible permission separately and reserve the strongest required access to that handle while evaluating later arguments. A successful pattern on the same binding can rule out incompatible alternatives. Keep the modes and usage limits of every surviving alternative. After a possible transfer the original holder is unavailable, even when some paths only borrowed it. Retain cleanup on those paths. Two fields of one tuple and two separate arguments can coexist and do not establish exclusivity.

The caller and the callee must agree on every resource path. Reject conflicting explicit permissions on that path, including a `unique` field inside an explicitly borrowed tuple or a borrowed field inside an explicitly transferred tuple. Check this condition again when a template is instantiated. Separate union alternatives and sibling paths can have different permissions. A callback introduces independent input and result positions. An enclosing mode on its container cannot grant permission to its arguments.

## Three similar functions

```erlang
-spec pass(unique(buffer())) -> buffer().
pass(B) -> B.

-spec pick(unique(buffer()), buffer()) -> buffer().
pick(A, _) -> A.

-spec first(unique(buffer()), unique(buffer())) -> buffer().
first(A, _) -> A.
```

The normalized signature of `pass/1` is `-spec pass(ebi:unique(ebi_mem:buffer())) -> ebi:unique(ebi_mem:buffer()).` It returns the same resource. Changing the signature to `-spec pass(buffer()) -> buffer().` makes the body invalid. A function may compute from a read-only parameter and allocate a separate result, in which case it must handle allocation failure separately. `pick/2` returns the first owner. The caller retains the second. `first/2` takes both owners and cleans up the second before returning the first. Using `_` in both definitions leaves their respective parameter contracts unchanged.

```erlang
-spec dispose_or_keep(boolean(), unique(buffer())) -> ok | {kept, buffer()}.
dispose_or_keep(true, B) -> ebi_mem:free(B);
dispose_or_keep(false, B) -> {kept, B}.
```

The caller gives up the original binding on both paths. It can continue using the resource only through the result on the `{kept, NewB}` branch. If the second clause returned `ok` instead, that path would also destroy the resource on exit. If one path consumes a resource and another retains it, unconditional use after the join is invalid. The diagnostic should identify the allocation, consumption, and conflicting use.

<a id="generic-ownership"></a>

## Generics and aggregates

```erlang
-spec duplicate(A) -> {A, A} when A :: ebi:copy().
duplicate(X) -> {X, X}.

-spec discard(_A) -> ok.
discard(_) -> ok.

-spec discard_owned(unique(_A)) -> ok.
discard_owned(_) -> ok.

-spec pass_owned(unique(A)) -> A.
pass_owned(X) -> X.
```

`_A` is a type variable. Consider each function separately with the same standalone buffer. `duplicate/1` is rejected, `discard/1` leaves ownership with the caller, `discard_owned/1` cleans up once on exit, and `pass_owned/1` returns the original resource. A generic input with no operations requires at most a shared borrow. Returning the input as an owner requires ownership even if the signature is `pass(A) -> A`. `M(A)`, aggregates, open maps, `term()`, type aliases, and unions cannot hide restricted fields. Reject any widening that would lose a restriction. Moving a field out of a parameter requires the function to take ownership of the enclosing aggregate. A repeated pattern variable imposes a match constraint. Aliasing, destructuring, and reborrowing never duplicate ownership.

| Capability | Inference and checks |
|---|---|
| `Copy` | A value may be copied for use while retaining the original. Immutable GC values may be shared. Purely numeric aggregates derive this capability field by field. Unique resources, exclusive borrows, and closures that capture unique resources cannot be copied |
| `Drop` | Track the active branch and the destruction obligations for fields still owned. Fields already moved out require no further cleanup. Discarding an uncalled closure also cleans up any captures it still owns |
| `Send` | A value may be sent through a verified message representation. Purely numeric aggregates can be sent by value and immutable binaries can be shared. V1 forbids sending manually managed resources, borrows, local values, and closures that capture them |

Infer required capabilities from actual use. A `when` clause may expose the constraints. Check the generic definition, every concrete instance, and any fallback implementation. Instances that require resource destruction cannot be used in totality proofs. `Send` alone gives no guarantee of zero-copy delivery.

For a [shared type parameter](03-generics.md#generic-consistency) inferred as a union, check the required capabilities on every possible alternative, including nested fields. A single unique owner rules out copying the union. Cleanup follows the alternative actually present and releases each remaining owner once on normal and exceptional exits. The caller retains its owner across a read-only borrow. After a transfer, the old binding and its aliases cannot be used even when a new binding receives the same resource back. Widening the possible values of `T` cannot widen the writable payload of `cell(T)`, which remains invariant.

When a generic function forwards a value to another generic function, propagate the callee's usage requirements through the actual substitution. Include requirements inferred from use and requirements declared in a `when` clause. Check them against the original arguments, including through recursive forwarding and specialization. Selecting the data representation of an instance cannot erase a capability requirement or grant a new permission to the callee. A callback receiving the value keeps its restrictions on copying and sending. Its declared input determines whether the callback can write or take ownership. Narrowing a binding with a pattern or a guard preserves these restrictions. Storing the same binding and its alias together requires `Copy`, and sending the value requires `Send`. An independently written literal has its own permissions even when its value matches the narrowed binding.

Native objects are also classified by field. Plain Native objects contain no GC references or destruction obligations and need no scanning. Traced Native objects contain managed fields and require precise roots, safepoints, and reference updates after relocation. Resource Native objects contain resources. They must preserve field identities, track partial moves, and support cleanup on exceptions. If they also contain managed fields, they require scanning. V1 prioritizes Plain Native layouts. Reject a layout if the target lacks the scanning or cleanup support it needs. A plain-data view of manually managed bytes requires valid layout, alignment, initialization, and value ranges. Storing GC pointers or fabricating ownership is forbidden.

<a id="updates"></a>

## Typed objects and resource versions

`ebi_heap:cell(T)` is a standalone resource private to one process. A successful `alloc` creates one owner. `load` borrows the cell for shared access, `store` borrows it exclusively, and `take` and `free` take ownership. A concrete cell parameter with no mode is read-only. Conflicting access must wait until the borrow ends. Restrictions follow aliases, aggregate fields, closures, and results returned across calls. Consumption invalidates the old name and all its aliases at once. Cross-module handoff uses `-export_ebi`. An external native entry point can return only the ordinary value extracted from the cell.

In the first version, the right-hand side of `C := replace(C,V)` must be a direct call. The callee consumes the old owner on entry and returns a valid owned result on the normal path. The new object may differ from the original. Any identity guarantee requires a separate check of the [target guarantees](11-runtime-interop.md#updates). A version binding itself neither copies, releases, nor freezes the resource and grants no write permission. Reject `C := ebi_heap:store(C,V)` because it would lose an object that is still owned.

For a record with an independently owned field, a version may update that field with a chain of checked named calls. In `R := R#r{t = g(f(R#r.t))}`, the update base must be the previous binding of `R`. The first call takes the explicit projection `R#r.t` through an owning parameter. Each subsequent call takes the previous result and the final result must be an owner accepted by the field type. Passing a separate alias for the first argument or changing the update base to an alias is rejected.

For nested updates such as `X := X#x{r = P#r{t = f(P#r.t)}}`, the binding `P = X#x.r` must identify the corresponding intermediate record in the old version. A different record containing the same cell does not establish this relation. Static sibling projections may be saved before the call. Each retained owner must still be live at its original path when rebuilding. In particular, consuming a sibling in another argument prevents reconstruction.

Evaluate the base once and the arguments in source order. Reserve the field when evaluating its owning argument. Transfer it on call entry and bind the returned owner before rebuilding the record. Only normal completion publishes the new version. After transfer, old aliases of the field and the old record as a whole are invalid, even if the same object returns. Given `Old = R` before transfer, a static read of a disjoint plain field such as `Old#r.other` remains valid. For a nested read such as `Old#x.left#r.other`, require a checked record projection at every level. The first difference from the moved path must select a distinct field of the same record. A parent containing a moved field, a resource projection from the stale root, a dynamic index and a handwritten `element/2` all require the operand to be live.

A plain projection must be disjoint from the actual resource paths, including storage owned or borrowed by a callback in the field. A function type alone does not establish this. Within a closure, a whole-value use needs a live operand at invocation even if the expression only binds an alias, matches a pattern or discards the result. A proven disjoint plain read imposes no loan on the other fields. When this proof depends on a callback supplied by a caller, the checked interface records the requirement for a resource-free callback at its source position. Follow this obligation through forwarding and check every actual closure, including its nested captures. An unresolved source cannot establish a plain read.

During argument evaluation, the original holder remains responsible for each resource until handoff. If an exception occurs after handoff, the recipient is responsible. Check a conditional mismatch as a normal exit. Each owner carried by the result may be handed off only once. Clean up the remaining local resources in order. The actual transfers on each exit determine which resources remain accessible outside the block. Borrow escape, duplicate cleanup, and restoration of a consumed binding after an exception or mismatch are forbidden.

For an ordinary `{ok, T} ?= E` where both `{ok, T}` and `{error, Bad}` can own resources, the mismatch transfers only the owner in the error alternative. A fallback variable in an exhaustive `case` follows the same narrowing. A refutable ordinary `=` that would lose an owner on mismatch remains invalid. An expression can join distinct owners, or consume an earlier owner on a subset of paths. Only operations safe on every reaching path are permitted after the join. A cell selection requires the same invariant payload on every path. Retain the [constructor evidence](02-types.md#conditional-match) of each payload separately from its storage and independently of the access modes.

Checked functions can take an owned record and a statically known callback. For example, `on_t(unique(#r{}), once(fun((unique(cell())) -> cell())))` transfers the field to the callback, then returns the rebuilt record. Each transfer creates a fresh holder. Calling a reusable callback again with the previous result is legal. Reusing the consumed input is an error even when the callback returns the same underlying handle.

A name leaves a selection when an enclosing expression uses its checked binding. Follow the binding through outer joins, including a selection with only one returning arm. A later argument of the same call, a tuple field, a nested match or a closure capture can use that binding. A newly bound callback parameter with the same spelling has a different identity. Preserve the owners required by an outgoing name and its loans until handoff or scope exit. Release owners retained only by an arm when that arm exits. A `begin` block groups expressions in the current scope.

A field bind `R := R#r{t <- E}` participates in [selection of the current Monad](02-types.md#conditional-match). Save the other fields before evaluating `E`. When `E` produces an ordinary value, the same record version checks apply immediately. For `M(T)`, evaluate `E` before creating the continuation. If `E` takes the old owner, its subsequent failure cannot restore the old version. A continuation that passes the whole record to `save(unique(#r{}))` needs ownership of both the delivered payload and each retained owner. Only the invoked continuation rebuilds and uses this version. A later retry by the instance must supply valid fresh inputs and respect any limit on invoking the continuation.

Commit pattern bindings and ownership only after the complete pattern succeeds. A failed Monad pattern supplies only `pattern_mismatch` to `fail/1`. Release any undelivered owned fields once, in reverse acquisition order. A borrowed payload stays with its owner. The selected implementation may skip the callback, delay it, or handle the result of `fail/1`.

## Closure captures

Infer storage and invocation separately for every captured resource. Use the binding, the underlying holder and its field path to merge aliases. Take the strongest requirement among reachable uses. Retain existing conflicts, lifetimes and region restrictions.

| Operation in the closure | Minimum capture if the loan lasts long enough | Effect at creation |
|---|---|---|
| `ebi_heap:load(C)` | Shared borrow | Other reads may coexist |
| `ebi_heap:store(C,V)` | Exclusive borrow | Suspend conflicting outer uses until the last use of the closure or a derived alias |
| `ebi_heap:take(C)`, passing `C` to a consumer or delivering it as an owner | Ownership | Move `C` into the environment and invalidate old aliases immediately |

A returned closure must keep its captures live. When a loan would end too soon, transfer the resource at creation if the creator owns it and there is no conflicting borrow. Otherwise reject the escape. A local nested closure may keep a loan from its enclosing scope when that scope covers all uses. A closure cannot capture an exclusive slice or use a transfer to extend an arena's lifetime.

Check the lifetime again when a binding leaves a branch or a protected expression. A reader of an owner local to a branch takes ownership at creation if it leaves the branch alone. If the branch yields `{Reader, Owner}` to a local binding, the reader can borrow the owner until the last call. Moving the owner before that call invalidates the reader. When an `after` block raises, discard the pending closure and release any owned captures in reverse acquisition order.

For example, `make_reader(unique(cell()))` can return `fun() -> ebi_heap:load(C) end`. Its environment owns `C` and supports repeated reads. A function with only a read or write loan on `C` cannot return that reader. The final holder destroys any remaining owned captures, even if the closure was skipped. A closure with an owner or exclusive loan cannot be copied. If any invocation may consume a capture, all aliases of the same closure together may invoke it at most once. Separate invocations of a factory may create distinct closures. Check each result and [the permissions of receivers](07-functions-effects.md#permission-inference) independently.

<a id="exclusive-slice-loans"></a>

## Exclusive slice loans

A view's logical slice type alone cannot grant permission to write. Track the originating buffer, its generation, the visible interval, permission and any parent loan. Aliases share a loan. Reading, writing, moving or disposing of the source while an overlapping exclusive loan is live conflicts with that loan. Two disjoint loans may remain active together. Unknown boundaries cannot establish disjointness. An empty range does not overlap another range, but a live view still requires its backing storage.

A writable view can temporarily lend a subrange for reading or writing. During the reborrow, the parent cannot make conflicting accesses to that subrange. Access through the child does not invalidate the parent. Restore access after the final possible use of the child and all its aliases. A failed range check delivers no loan. Track normal, exceptional and cleanup paths independently.

Private and checked functions may require an explicit `borrow_mut(slice(u8()))` or its fixed-length form. The call requires a writable argument with an invariant element type and compatible length. Check overlapping arguments together. A read-only parameter never restores write access, even if the original argument was writable. Do not return an exclusive view, hide it in a value, capture it, send it or keep it across an unsupported suspension.

## Scope of a borrow

- Multiple read-only borrows may coexist. A mutable borrow grants exclusive access to its range and prohibits overlapping borrows and ownership transfers. Subranges proven disjoint may be borrowed mutably in parallel. A read-only borrow cannot be upgraded. See [Numbers and layout](04-numbers-layout.md) for invariance in writable positions.
- A borrow used only for a call ends on return or exception. In V1, the only borrowed values a user function may return are read-only slices traceable to source parameters. A path extends the source borrow only if it actually returns a view. A failure or exception that delivers no view ends that borrow.
- Until the last possible use of the result and all its aliases, the source cannot be released, frozen, or transferred, and active read-only ranges cannot be overwritten. If multiple parameters could be the source, the lifetime and permissions are limited to those common to every possible source. Equal capacity does not establish a common origin.
- `ebi_mem:read/3` produces an independent snapshot without extending the source borrow. Even in syntactic tail position, the read must finish before the borrow ends, the owner is cleaned up, and the result is delivered. A tail call cannot justify releasing the source early.
- The first version of `ebi_mem:copy/5` also requires two distinct, nonoverlapping buffers. Reject `ebi_mem:copy(B,0,B,8,4)` even though the ranges are disjoint. See the [library interfaces](10-library.md) for operations and errors.

## When ownership changes hands

Suppose `f/2` explicitly takes ownership of its first parameter. At every point where execution could fail, exactly one party is responsible for each resource.

| Stage | Responsibility on failure or continuation |
|---|---|
| Evaluating the second argument of `f(B, g())` | Reserve `B` for this call. Later arguments cannot use it in conflicting ways. If `g()` throws, cancel the reservation. The original scope retains ownership and cleans up on exit |
| `pass/1` has succeeded in `f(pass(B), g())` | The temporary result owns the resource. The original `B` is invalid. If `g()` throws, clean up the temporary exactly once without restoring the original binding |
| Preparing the entry point, ABI, or result slot after evaluating all arguments | Complete all preparation that can fail before handoff. On failure, cancel reservations and clean up according to the caller's ownership at that point |
| Successful entry into the checked function | The callee becomes responsible immediately. No exceptional edge during handoff may leave a resource without an owner. An entry point with an unspecified handoff point cannot accept ownership |
| Result constructed, explicit `after` still pending | The callee still owns the pending result. The `after` block cannot consume it. If `after` throws, cancel delivery, clean up the result, and propagate the new exception under Erlang rules |
| Successful return | Hand off all fields together. The previous owner no longer destroys them. If the recipient discards them, apply the temporary-result rules in the next section |

A success branch that returns `{ok,B}` while an `after` block unconditionally calls `free(B)` must therefore be rejected. Only implicit destruction can be canceled. An explicit `after` must run. Tail calls must also complete all preparation that can fail before ending the implicit scope. See [caller regions](06-regions.md) for region handoff.

## Destruction order and observable quotas

```erlang
probe_drop() ->
    {ok, _} = ebi_mem:alloc(1),
    ebi_mem:alloc(1).

probe_keep() ->
    R = {ok, _} = ebi_mem:alloc(1),
    {R, ebi_mem:alloc(1)}.
```

Suppose a checked call has one byte of payload quota left, the first allocation succeeds, and there are no other failures. `probe_drop/0` returns the quota before the second allocation, so that allocation succeeds. In `probe_keep/0`, `R` retains the first result. The second allocation fails for lack of quota, and the first result is still delivered as part of `R`. The implementation may retain physical capacity but must return the logical quota on time.

1. If a full expression in a sequence succeeds and no enclosing expression uses its result, destroy any unretained temporary owners **before the next expression starts**. This rule applies only to owners that have no outstanding borrows and have not been transferred. `_` simply leaves that position unbound. Determine whether a value is discarded only after checking the entire match, aliases, other fields, and enclosing uses.
2. `_B` is a named binding. A named owner is cleaned up when its scope exits unless it has already been released, frozen, or transferred. The last read can end a borrow. It cannot by itself trigger early destruction of an owner. Discarding a view ends only its associated borrow.
3. Arguments, fields under construction, a whole value retained by a pattern, return values, and results awaiting `after` are still in use. While patterns or guards are selecting a branch, preserve values that later branches may need.
4. Both normal and exceptional exits clean up from the innermost scope outward. Within each scope, cleanup runs in **reverse order of acquiring cleanup responsibility**. Responsibility for fields received together is acquired in source order and discharged in reverse order. Aliases and destructuring patterns leave that order unchanged. Clean up only active fields still owned, once each. Destruction must preserve any existing error or exception.
5. On forced process termination, the runtime ultimately reclaims all live resources. Each underlying allocation is released at most once. Individual implicit cleanup instructions need not all run.

The [effect summary](07-functions-effects.md#inference) records implicit `drop` on the paths that actually perform cleanup, including failures during argument evaluation, exceptional exits, and canceled result delivery. Returning an owner directly adds no resource operation or destruction. Explicit `free/1` counts as `resource` and precludes later implicit destruction of the released resource. For both named definitions and anonymous closures, determine handoff from the function's own entry point and execution paths. Cleanup effects propagated across calls must remain traceable to the point of responsibility. A single summary tag cannot establish exactly-once cleanup.

<a id="memory-contract"></a>

## Identity and cleanup in memory contracts

[Memory proofs](09-proof-erasure.md#memory-proof) track owners through the actual allocation and cleanup steps. Resource identity, generation, allocation site, and capacity belong to the proof model. A runtime handoff needs no additional record for them. A new identity is acquired only on successful allocation. Reusing the underlying storage cannot revive handles or borrows from an earlier generation. After release, only historical facts about the resource may be referenced.

| Proof scope | State changes to verify |
|---|---|
| RI5 local allocation and exit | On success, record the actual capacity, active owner, and quota charge. Failure grants no ownership and leaves existing contents and quota unchanged. A local owner that was never transferred must release its resource exactly once before exit and return the corresponding quota |
| RI6 borrowing and updates | Read permissions may be split and recombined according to their origin and lifetime. Combining them cannot grant disposal rights. Exclusive write permission is limited to the borrowed range. A successful write changes only the target slice, preserving all other bytes and disjoint resources. A failed write must leave no partial changes |
| RI6 handoff and exceptions | For normal returns, error returns, match failures, exceptions, and `after`, check when each identity is acquired, held, transferred, frozen, or released. The original holder is responsible until handoff. Continue tracking the recipient afterward, including any result awaiting delivery |

Each obligation must have exactly one valid disposition. At exit, use the actual state or execution steps to establish that every obligation has been discharged. Comparing total usage alone is insufficient. Releasing a different object of the same capacity cannot compensate for a leak. Removing an explicit `free/1` can preserve the cleanup guarantee if implicit destruction still runs at the specified time. Reject the guarantee if an actual cleanup path is missing or runs twice.

## Ownership transfer adds no allocation

In V1 this guarantee applies by default to transfers of `unique` values through bindings, arguments, and results within a process. The recipient takes over **the same resource and its destruction obligation**. `unique(T)` and `T` have the same runtime representation. An existing handle may be passed in a register. The transfer allocates no GC heap words, performs no native allocations, copies no payload bytes, and makes no updates to the runtime resource table. No `move` or extra attribute is required.

| Operation | Accounting rule |
|---|---|
| `pass(B)` or forwarding an existing `Result = {ok,B}` | Reuse the original handle or the entire original result. Rebuilding the wrapper is forbidden |
| Constructing a new `{ok,B}` from a separate `B` | The handoff still adds no allocation. Account for the outer tuple separately. Reuse is allowed if the tag, fields, identity, evaluation order, and effects are proven unchanged |
| `alloc/1`, `read/3`, a copy during freezing, or destruction | Account for each operation's own cost. To constrain GC heap allocation throughout a function and its reachable calls, use `zero_alloc` separately |

A handoff must introduce no boxing, control blocks, tokens, destructor records, or hidden preallocation. Two resources of the same type and capacity are not interchangeable. Explicit release followed by allocation establishes a new origin that must be tracked. GC relocation preserves logical identity. Check provenance and cost in LLVM IR before and after optimization, machine code, cross-module calls, exceptional paths, and fallback paths. If the target cannot verify the guarantee, reject the build and identify the transfer site.

The LLVM target records the acquiring site, carrier, destination and argument or result slot in `handoffs`. A holder number identifies one period of responsibility in the translation unit. The caller acquires a new holder on return even when the callee returns the same handle. Binding an alias keeps the existing holder. These numbers exist only in compiler reports.

Before optimization the emitter checks that each owned handle reaches the intended call argument, loop edge or caller slot unchanged and removes its temporary witnesses. Production builds reproduce the submitted artifacts from the checked input, including both IR stages when requested. This check relies on the LLVM pipeline. Straight-line forwarding additionally has a separate IR and machine code check. Digests identify the inspected IR and cannot establish the guarantee by themselves.
