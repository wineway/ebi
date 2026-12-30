# 07 Function values, callback permissions, and effects

[Specification](README.md) · [Previous — Regions and processes](06-regions.md) · [Next — Dependent types](08-dependent-types.md)

This chapter draws on `approved-plan.md`, lines 81–106, 277–289, 594–620, 1089–1122, 1136, 1254–1327, 1551–1556, 1713, and 1735–1736. V2.1 sets the acceptance criteria for total functions and callback evidence. Fixed signatures, inferred permission requirements and invocation bounds are checked separately.

`stack:hint/1` records `region` on the original construction. It preserves the effects of evaluation, reservation, errors, and cleanup without adding a dispatch or suspension point. `heap:new`, `heap:alloc`, `heap:zalloc`, `arena:alloc`, and `arena:zalloc` have the effects of their corresponding resource operations. Placement at one site cannot establish that a whole function performs no allocations.

## Function categories

| Capability | Ordinary runtime function | `total` function | `-proof` function |
|---|---|---|---|
| General recursion | Allowed | Requires a termination proof | Requires a termination proof |
| [Incomplete pattern coverage](02-types.md#ordered-pattern-coverage) | Diagnose and preserve match exceptions, subject to failure-value checks | Prove coverage of the declared input domain | Prove coverage before erasure |
| Type-level computation | Forbidden | Allowed | Allowed |
| Network access, files, process communication, and unverified external libraries | Allowed under the interface contract | Forbidden | Forbidden |
| Allocation, reads, writes, freezing, release, and implicit destruction of manually managed resources, and explicit regions | Subject to permission checks | Forbidden | Forbidden |
| Pure calculations of capacities, slice ranges, and indices | Allowed | Allowed | Allowed |
| Invoking a function value | Check the actual contract | Must be pure, provably terminating, and representable in the model, with no unmodeled exceptions | Same as for a total function, with additional erasure requirements |
| Runtime code | Retained | Retained as needed for actual uses | Erased |

Ordinary functions may call total functions and must establish any required dependent preconditions. Keep infinite message loops in ordinary functions. `-check({f/1, [total]}).` and `-total([f/1]).` must pass the same checks. A declaration alone supplies no evidence.

### Checking purity separately

```erlang
-check({quot/2, [pure]}).
-spec quot(integer(), integer()) -> integer().
quot(X, Y) -> X div Y.
```

A function declared only `pure` remains a runtime function. It may depend only on modeled immutable inputs. Reading mutable external state, communicating, operating on manually managed resources, implicitly destroying resources, and calling callbacks with unknown effects are forbidden. Record exceptions and possible nontermination separately.

`quot/2` may be declared pure. Because its input domain includes `Y = 0`, the division-by-zero path prevents it from passing the `total` check. The exception must be preserved even if the result is ignored. A pure computation can also diverge. `pure` gives no guarantee of zero allocation and grants no permission for type-level computation, proofs, or erasure. A total function must additionally be defined throughout its declared domain and provably terminate. It remains available for runtime use.

<a id="inference"></a>

## Automatic effect inference

For each resolved expression, the judgment `Γ ⊢ e : T ▷ ε` describes the type `T` of its normal result and an upper bound `ε` on the side effects possible across all paths. The notation `Comp[ε,T]` is internal to compiler analysis. Source signatures, unification, value representation, calling conventions, return values, and exception rules stay unchanged. The notation introduces no runtime wrapper, implicit monad call, or new attribute.

The compiler composes [exceptional computations](01-syntax.md#exception-propagation) using the monadic operations of returning a normal value, sequencing on success, raising, handling and finalizing. This sequencing does not invoke user-defined `bind`, change a signature to return a Result, or require a handler in an ordinary function. Keep `may_throw` separate from purity. A `pure` function can propagate an exception. The proof requirements for `total` still apply.

Reading an already evaluated value again has an empty effect. When the result of `e` feeds `k`, the static effect is the union of both effects. The second step runs only if the first completes normally. Include evaluation of the call target and arguments as well as the call itself. Combine effects along possible paths through conditions, guards, short-circuit operations, timeouts, exceptional exits, handlers, `after`, and [implicit cleanup](05-ownership.md). Include the exceptional exit of any [guard](01-syntax.md#guard-evaluation) that may throw, even if a later clause matches all inputs. A conservative summary may include unselected branches. A union preserves neither order nor multiplicity, so it cannot justify deleting, moving, merging, or repeating an evaluation.

| Summary field | Meaning |
|---|---|
| `now` | Operations that may run during this evaluation. Reading a variable, obtaining a named function reference, and creating a closure do not run a function body |
| `arg1.call`, `arg2.field(1).call` | Effects of invoking a function value in a parameter or one of its fields. Numbering starts at 1. Substitute actual arguments in the direction of the call and combine effects across possible targets. Record the upper bound on call count separately |
| `arg1.call.arg1.call` | Latent effects of invoking a function passed as the first argument to the first callback. The path begins with `result.` if the invocation occurs in a returned function. Passing a function value alone leaves its body unevaluated |
| `result.call`, `result.field(1).call`, `result.result.call` | Latent effects of functions returned directly or inside aggregates. Preserve captures and forwarding relationships even if nothing in the module invokes the functions |
| `child` | Possible effects of the child process. The parent accounts for evaluation of the target and arguments and for `spawn` itself. An unresolved child target widens only the affected paths |

Assign the initial tags by resolved operation or verified implementation identity. Analyze a local function of the same name by its definition. Propagate effects for generics, derived definitions, and specializations through their [actual instances](03-generics.md). For recursive groups, compute a stable upper bound along actual execution edges. Function references, type-only dependencies, and calls simulated for escape checking do not execute the referenced function during this evaluation. When a finite set of fields is known statically, retain the full path to every field. In `G(fun work/0)`, `G` determines whether `work/0` runs. An abstract summary must preserve the function value passed in and its latent effects so the compiler can substitute the actual `G` and compare summaries across modules.

| Tag | Possible operations |
|---|---|
| `io` | Reading or writing external I/O |
| `send`, `receive`, `spawn` | Sending a message, executing a receive including its timeout, or creating a process |
| `process`, `fresh` | Querying or changing process state, explicitly yielding, or creating a fresh identity. In addition to process creation, `spawn_link` contributes `process`. `spawn_monitor` also creates a monitor reference and contributes both `process` and `fresh` |
| `resource`, `region`, `drop` | Manual resource operations (allocation, reads, writes, and explicit release), explicit stack or arena operations, and implicit destruction, respectively |

[Local `gc:hint/1`](06-regions.md#gc-bytes) contributes `resource` for the observable byte heap allocation and `drop` for implicit root removal. Preserve allocation, failure, and cleanup even if the program only queries the length or ignores the result. This annotation is forbidden in guards, proofs, and `pure` or `total` functions. Local byte heap allocation cannot satisfy `zero_alloc` or `no_alloc`. This subset provides no target proof of `no_gc`. Save only the root on suspension. An address obtained while the object is pinned cannot survive a suspension point.

`∅` means no side effect in the given dimension. Unverifiable external calls, dynamic targets without evidence, and paths that cannot be tracked safely have effect `⊤` (unknown), with `⊤ ∪ ε = ⊤`. Never publish missing or unresolved evidence as an empty effect. An otherwise valid ordinary call may have any effect. A `pure` check requires an empty immediate effect and passes symbolic callback requirements to the actual caller. An unknown effect cannot satisfy a purity guarantee. Check entry points, permissions, `once`, exceptions, termination, proof erasure, allocation, GC, and [suspension](#no-suspend) separately.

Suppose `pop/0` reads one message. The definition `saved() -> fun pop/0.` may be declared `pure`. Its summary has `now=∅` and `result.call={receive}`. For `twice(F) -> F() - F().` the summary has `now=arg1.call`, and the call-count bound allows multiple invocations. `twice(saved())` still receives twice. If it reads 0 followed by 1, it returns −1. `X = pop(), X - X` receives only once. The subtraction itself has an empty effect. Even `skip(pop())` receives once when the callee ignores its argument.

`--dump-core` should report value types, effects, exceptions, and termination separately. Each effect should be traceable to a call, argument, actual operation, or cleanup site. Provenance chains through recursion must be finite. Verify cross-module effects through [checked interfaces](11-runtime-interop.md#effect-interface).

[Memory proofs](09-proof-erasure.md#memory-proof) must derive operation order, counts, and resource identities from actual control flow. The model may use `bind` to express sequencing. Only a normal return advances to the next step, and exceptions follow the actual cleanup edges. Even a local allocation fully released within the function is subject to an observable quota. Releasing it cannot establish `pure` or `total`.

<a id="ordered-computation"></a>

## Ordered evaluation and resource state at exits

The internal representation `Comp[ε,T]` describes ordered evaluation and possible effects. The public interface still returns `T`. The internal representation adds no runtime dictionaries, closures, or result wrappers. Ordinary comma sequencing accepts any normal value. For an explicit call to `result:bind/2`, the implementation determines whether to invoke the callback. `:=` contributes only the actual effects of its right-hand side. An ordinary mismatch at `?=` returns from the current block. A Monad mismatch calls `fail/1` in the current computation. Include the selected operation’s effects and the effects of each continuation invocation. A plain step introduces neither a callback nor an implicit `pure` or `bind`. In both cases record normal exits separately from exceptions.

Track owners, borrows, temporaries, handoffs, and cleanup separately for each exit. All five `ebi_heap` operations contribute `resource`. Implicit destruction contributes `drop` separately. A read-only `load` depends on the current contents, so a prior read cannot be reused after a write. Even if allocation ultimately fails or the result is ignored, preserve evaluation of the initializer and all calls, sends, exceptions, and resource effects reached during execution.

The built-in [`ebi:unpredictable/1`](10-library.md#unpredictable) marks a use of a Boolean decision. Type-check its argument in its original context, including all guard restrictions. Evaluate the argument once, retaining its exact result, refinements, effects, failures and cleanup obligations. The marker has no additional evaluation step, call edge, allocation or suspension. An erroneous prediction cannot change behavior.

A target that [selects an address for a conditional access](11-runtime-interop.md#conditional-memory-access) must use the original decision and preserve exactly the accesses of the chosen path. It may neither repeat the condition nor evaluate a potentially failing operation on the other path. Keep permission checks, the first failure and cleanup in their original order. This ordering also applies when an early normalization shares a checked access between two continuations. For multiple fields, preserve the order of the selected accesses and resolve each result from the original edge, including any still-live old value.

## Checking callback and enclosing permissions separately

```erlang
-spec invoke(fun((buffer()) -> ok), buffer()) -> ok.
invoke(F, B) -> F(B).

-spec invoke_write(fun((borrow_mut(buffer())) -> ok),
                   borrow_mut(buffer())) -> ok.
invoke_write(F, B) -> F(B).

-spec invoke_take(fun((unique(buffer())) -> ok),
                  unique(buffer())) -> ok.
invoke_take(F, B) -> F(B).
```

- In `invoke/2` both resource positions are read-only. A callback that writes or releases the resource is invalid.
- `invoke_write/2` receives only exclusive read and write access. It cannot pass the resource to a consuming callback. A temporary read-only reborrow requires conflicting writes to stop for its lifetime.
- `invoke_take/2` takes ownership on entry, and its callback also declares that it takes ownership. Failures and cleanup before and after callback entry follow the [handoff rules](05-ownership.md). Reject `F(B)` if only the callback parameter declares `unique` and the enclosing parameter remains read-only.
- `once(F)` guarantees at most one invocation and permits zero. It grants no permissions over `B`, authorizes no move of closure captures, and establishes neither purity nor automatic cleanup. An interface that may call repeatedly cannot accept a function value limited to one call.

Infer a bound of zero, one or many calls per source, even for parameters that omit `once`. Add successive calls, including calls through aliases and calls in exception handlers or `after`. Take the maximum over mutually exclusive paths. A call counts on entry even if the callback raises. A behaviour implementation may omit the outer `once` on a corresponding callback parameter. Check the remaining signature as usual and prove the bound from the implementation, including its downstream calls, independently of the existence of any callers.

When a generic operation receives a callback, record the source, destination argument and transfer count. A declared `once` bound on the operation can discharge one transfer. Otherwise recheck the concrete implementation at specialization. A generic definition that promises `once` must establish it for every permitted implementation. Keep the source when the result stores the callback in a field or in another closure, even if it has zero immediate calls.

Preserve provenance through named and anonymous functions, function values in containers, generic arguments, return values, and control-flow joins. Check whether function values are captured, retained, or returned, whether callbacks may run zero, one, or multiple times, whether inputs are copied or discarded, and who performs cleanup on each path. If a closure that captures a unique resource is skipped or an exception occurs, the actual holder must still clean up captures that have not been transferred. Apply the same checks to `map`, `ap`, `bind`, intermediate callbacks in tuple expansion, and derived versions.

For unresolved dynamic targets, control-flow joins, and recursive groups, use only a contract that every possible target supports. If trustworthy evidence is missing, require a verifiable declaration or a rewrite. Whether the caller later uses `B` cannot establish permissions.

<a id="permission-polymorphism-in-v2"></a>

### Anonymous function clauses

Each clause of an anonymous function has its own parameters. A parameter shadows an outer binding only in its own clause. Repeated occurrences in the same parameter patterns require equality. A map key or a binary size expression reads an available binding. It does not introduce a parameter.

In `G = fun(true) -> F(); (F) -> 7 end`, the first clause calls the outer `F`. Its absence is an unbound variable error. The second clause binds its own `F` and does not call the outer function. Guards, coverage, captures, invocation bounds and ownership follow the resolved bindings in each clause. Selecting a branch preserves the sources associated with its published bindings.

### Permission inference

An invocation needs access to the callable itself as well as to its arguments. In `run(F) -> F()`, infer access from [what the body does with its captures](05-ownership.md#closure-captures). A reader requires a shared loan, a writer requires an exclusive loan and a consumer takes the environment. An owning reader can therefore be called more than once. A function that only forwards `F` inherits the receiving contract.

In `keep(F) -> {saved,F}`, the call count is zero. Returning a non-copyable closure transfers its storage obligations and invalidates the caller's old holder. A borrowed receiver cannot pass that closure to `keep/1`. Follow later applications through the new field. If a callback produces another closure, check the returned closure independently, including uses inside a generic receiver. For `apply_to(F,G) -> F(G)`, a bound of one call on `F` gives no bound on `G` without the contract of `F`.

Infer the minimum permissions at unannotated generic inputs and callback payloads from checked operations. Each position has its own variable. Matching value types alone place no equality constraint on these permissions. Keep explicit modes fixed and the default on a concrete resource parameter read-only. Follow aliases, fields, branch alternatives, calls and owned results. In a recursive group, propagate each argument's requirement back through the actual argument positions until all inferred permissions are stable. Recheck each selected combination against the actual caller's permissions, the order of operations and cleanup. Reject an unresolved or conflicting requirement.

An input position includes its projection path. For example, in `{read,A} | {take,A}` an operation on the `take` payload can require a transfer while the `read` payload remains borrowed. The same applies to simultaneous fields in a tuple. Repacking or forwarding a field preserves its original parameter and path. Combine the uses of that path through recursive calls. One whole-parameter mode can express the result only when all resource positions agree. A concrete sibling retains its declared convention even when another field is polymorphic.

Match a callback in a tagged union to its possible constructors by the checked tag, tuple arity and field path. The order of the alternatives in a declaration or in a branch join cannot select a calling convention. Keep mutually exclusive slots separate. An unknown tag or projection must cover every source that can reach the call. All possible targets at a single slot must agree on resource transfer, lifetime and cleanup.

The receiver mode applies at the callable field. In `{inspect,borrow(F)} | unique({consume,F})`, only the second arm can take an owning closure that consumes its capture on invocation. Record the restriction through forwarding and recheck retained environments even when the receiver never invokes the callback. The mode on a receiver and those on its callback inputs are independent.

Compare the callback's argument and result conventions at every compatible resource path. Align union alternatives by the shapes that can reach the same position, regardless of their order or number. Distribute a tuple's explicit permission to its resource fields before comparison. For example, a callback that borrows the `read` alternative and consumes the `take` alternative may accept either spelling in the [aggregate permission rule](05-ownership.md#who-owns-a-resource). A callback that consumes `read` instead fails that check even if reordering the alternatives would make the two lists of permission names identical.

When the same closure arrives under mutually exclusive tags, check the receiver at each reaching position. Preserve the position through calls, aliases and repacking. Calls along the same execution path still count together. A reader that owns its capture can be lent on one arm and transferred on another. A consuming closure cannot pass through a reachable read-only invocation. A possible transfer prevents reusing the original closure after the join.

The same structural paths, including known tags and arities, identify invocation bounds, retention, transfers and cleanup in a checked interface. An invocation of a callback in a disjoint constructor does not count against a `once` callback. Unknown discriminators cover all compatible alternatives. Native verification reconstructs the possible calls and their checked storage operations independently, keeping each target's own captured environment.

For `bind({ok,X},K) -> K(X)` and `bind({error,E},_) -> {error,E}`, assume both alternatives are possible on entry. The following requirements apply whether the callback is named or anonymous.

| Successful callback | Error payload | Required input permissions | Successful payload permission |
|---|---|---|---|
| Reads `X` | atom | `borrow` | `borrow` |
| Writes and retains `X` | atom | `borrow_mut` | `borrow_mut` |
| Consumes or returns `X` as an owner | atom | `unique` | `unique` |
| Reads `X` | owner delivered with the error | `borrow` for `ok`, `unique` for `error` | `borrow` |

In the last case the function must be able to deliver the error owner. Declare a fixed error resource explicitly, for example `{error,unique(cell())} | {ok,A}`. The type variable in the success alternative cannot grant ownership of the error. On success the caller retains `X` across the read. On failure the function delivers the error owner and skips `K`. A generic `pure(X) -> {ok,X}` that returns an owner also takes ownership of its input. A callback may consume a fresh argument on each invocation. Only consumption of the same captured value constrains subsequent invocations of that closure.

Include the source and destination of generic requirements in checked interfaces. Specialize by data type and callback permission convention and recheck the body of the selected instance. The same rules apply to an ordinary higher-order definition, a selected behaviour operation and a derived definition.

## Evidence for actual callbacks

```erlang
-total([diff/1, one/0]).

-spec diff(fun(() -> ebi:nat())) -> ebi:nat(0).
diff(F) -> F() - F().

-spec one() -> ebi:nat().
one() -> 1.
```

`diff/1` requires both calls to terminate without side effects and to produce the same result for the same inputs. Checking only arity, return type, the function name `pure`, or `once` is insufficient. When a function value is merely passed along, preserve its requirements and known evidence. Verify the evidence for the intended use when the function is invoked.

| Call | Required behavior |
|---|---|
| `diff(fun one/0)` | Allowed if `one/0` has passed totality checking. Both the model and execution return 0 |
| `diff(fun pop/0)` where `pop/0` reads the mailbox | Reject with `E_TOTAL_CALLBACK` and identify the argument and the invocation sites inside `diff/1` |
| `pop() - pop()` in an ordinary function | Execute both calls. Reading 0 followed by 1 returns −1 |
| `witness(F())` and `X = F(), witness(X)` in a total function | Both impose the same effect requirements on `F`. Introducing an intermediate binding cannot bypass verification |

Propagate call-site requirements along the call graph. For recursive groups, solve the requirements conservatively before checking termination and logical preconditions. Inspect verified definitions for named functions and the body, captures, and indirect calls for anonymous functions. Retain only guarantees common to all branches. Preserve side effects evaluated separately in an ordinary function even if the result is used only in a proof.

<a id="no-suspend"></a>

## Suspension effects and call chains

The compiler infers `no_suspend` internally for a specific target, call implementation, and execution interval. It adds no `-check` option. The conclusion means that no reachable path within the interval can suspend the current process, explicitly or implicitly. Whether the runtime permits preemption requires [a separate check](11-runtime-interop.md#stack-scheduling).

- Explicit yielding (`yield`), a `receive` that may wait, asynchronous waits, and runtime operations that may block or switch processes all prevent this inference. Check guards, indirect calls, callbacks, FFI reentry, exception cleanup, `after`, slow allocation paths, and fallbacks. Treat unknown targets and calls without checked summaries as potentially suspending.
- Infer each candidate callee's summary independently of whether its caller can suspend before or after the call. A synchronous callee cannot transfer that conclusion to its caller. A grant must end before a new suspension. Check a later call again after resumption.
- When a caller waits for a result, the check extends until the result or exception returns, including every intervening tail call. A tail transfer may end the current temporary frame's lifetime. Live enclosing frames and result slots must stay valid throughout execution of the tail-call target.
- Synchronous GC may remain inside the interval only if it preserves the current thread and call frame, registers and updates roots correctly, and requires no process switch. Safepoints that may yield must stay outside the interval. Required budget, yield, and cancellation checks cannot be removed to establish this property.
- None of `pure`, `total`, `native`, `zero_alloc`, `no_alloc`, or `no_gc` implies `no_suspend` on its own. Conversely, absence of suspension gives no guarantee of termination, zero allocation, or bounded stack use. Choosing the [native stack](06-regions.md#native-stack) also requires checking work, space, and region lifetimes.

A target may prove that a particular record construction uses fixed storage or that a literal exception returns a status directly. Bind that evidence to the checked function instance, operation, representation and target configuration. Check the emitted operations, including all reachable helpers and failure exits. Continue to account for argument evaluation, field checks, cleanup and work on each path. Without this evidence, retain the conservative summary. Recompute affected facts after specialization or a control-flow change. A suspension summary alone grants no permission to [reuse record storage](11-runtime-interop.md#record-reuse).

For a chain of private calls, verify every intermediate tuple and record construction separately. A fixed layout alone cannot rule out an allocation slow path. Establish the actual storage, initialization and delivery on each path, including calls used to compute or select fields. Check the entire interval through the return of the enclosing update, including failures and cleanup. Retain the conservative summary wherever the target evidence is incomplete.

For a recursive group, solve suspension, bounded work and storage reuse separately. Check every reachable call and backedge. A tail transfer that keeps stack use constant can still perform unbounded work. For a countdown, prove a finite initial bound, an exit at zero and strict progress without wraparound on every returning edge. Include work before the loop, all iterations and their callees, the final test, failure paths and cleanup. An unknown or overflowing work bound cannot justify a bounded interval.

## Optimizations must preserve callback behavior

When applying static dispatch, inlining, closure elimination, loop fusion, or specialization to callbacks, check the actual target and version, inputs, evaluation count, conditions, first exception, termination, effects, regions, and cleanup. Purity alone cannot establish that executions may be interleaved. Even if every callback is total, check intermediate value identities, aliases, allocation failure, and destruction. For callbacks with side effects, the optimizer cannot use the interface laws of pure implementations to change the number of calls. See [execution order for library operations](10-library.md) for counterexamples.

### Named callbacks that may wait

A private scalar helper that directly applies a statically known, capture-free function can specialize on that target. Keep every application, source operand and effect, including possible waits. Recompute the control flow and live values for a specialized body before planning the native continuation. The same rule applies with optional inlining disabled. Calls with unknown targets, resource handoffs, unsupported return types or unsupported waiting positions require a compatible ABI before they can be lowered.
