# Process stacks, native stacks, and resumption in LLVM

With the `native` configuration on Linux x86-64, Ebi can place a callee's fixed-size, nonescaping local objects on a worker thread's native stack. **A caller that may suspend can still use a synchronous helper before and after a wait.** The compiler checks all paths through the helper, its callees and cleanup. The runtime checks nonpreemption, work, the machine frame budget and physical stack space for each new interval. The [owning system fiber](../spec/11-runtime-interop.md#fiber-affinity) can reuse the native stack for other processes between turns.

A suspension returns from the compiled entry. LLVM assigns the values needed after a wait to stable slots in a [resident process frame](../spec/06-regions.md#resident-frames) as they become available. The [mailbox](../src/runtime/mailbox.md#storage-during-a-wait) registers the frame and the callback. The next turn uses a fresh native call frame. It reads the same slots without restoring a native stack or unpacking a payload. An ordinary helper that computes a value without waiting or requesting a stack object adds no process frame or slot.

## Running the same object file in both modes

Use CMake 3.28 or later, Ninja, Clang 21, GMP, and LLVM 21.1. Run these commands from the repository root.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
build/native/ebi build examples/stack/worker.ebi --backend llvm -O3 \
  --emit-llvm --opt-report --allocation-report -o build/worker
clang++-21 -std=c++20 -Isrc/runtime examples/stack/main.cpp build/worker/worker.o \
  build/native/src/runtime/libebi_runtime.a -pthread -o build/run-worker
build/run-worker
```

With enough physical space, the nonpreemptive run grants both synchronous calls their requested interval.

```text
preemptive result=6 process=3 native=0 remaining=0
nonpreemptive result=6 process=1 native=2 remaining=0
```

In [`worker.ebi`](../examples/stack/worker.ebi), `wait_sum(1, 2)` creates `P`, calls `sum/2` once, waits for `ready`, and calls it again. Each sum is 3. The host in [`main.cpp`](../examples/stack/main.cpp) sends a message that does not match, then receives `ready` from another thread. The original owner resumes and obtains the final result. The original output location goes out of scope during the wait.

| Stage | Live data and responsibilities |
|---|---|
| Call to `make_point/2` | `wait_sum/2` reserves 2 bytes. The constructor writes directly into that space. |
| Execution of `sum/2` | A two-byte temporary uses the native stack on a grant or the process stack on fallback. It expires before the helper returns. The combined logical peak is 4 bytes. |
| Waiting for a message | The two-byte caller slot remains live. A separate 32-byte frame includes a 16-byte link and 10 bytes of live values at offsets 16 and 24. The mailbox reports zero copied bytes. |
| Completion | The function returns 6 and releases all stack slots. The earlier unmatched message stays in the mailbox. |

The output fields `process` and `native` count user slot pushes. `remaining` counts logical bytes still in use. A separate frame counter records one push and one pop for `wait_sum/2`. The grant ends before waiting. A later call checks the current budget again. [The shared helper test](../tests/llvm_stack_routes.py) changes the budget during a wait and also starts two children.

## How Ebi selects a stack

1. After proof erasure, the compiler tracks the origins of local values, caller-provided result slots, temporary objects, borrows, and cleanup order. Execution tests cover fixed-layout numeric tuples, records, [fixed-length arrays](../tests/llvm_stack_arrays/vecslots.ebi), and [fixed-capacity buffers](../tests/llvm_stack_arrays/bufslots.ebi). The caller manages the result slot and can forward it through compatible calls. External entry points cannot return `local(...)` directly.
2. The compiler infers [`no_suspend`](../spec/07-functions-effects.md#no-suspend) and work bounds from control flow and direct calls. Waits, explicit yields, unknown calls, and slow paths that may suspend rule out the native stack. Even without suspension points, the compiler keeps the process stack if it cannot bound recursion depth or work. This analysis requires no extra user attributes.
3. LLVM generates a guarded native version for a qualifying function. Both the original entry and its resumption can call the same guard. The compiler checks the upper bound on frame size using the optimized ELF object's `.stack_sizes` section, actual calls, arguments, alignment, and helper functions. It writes the bound back into the check and regenerates the object file. If the final evidence is insufficient, it removes the branch to that native version.
4. The host sets scheduling guarantees and budgets through [`ebi_rt_v1_stack_configure`](../src/runtime/ebi_runtime.h). The default mode is `EBI_RT_MODE_UNKNOWN`. Both `EBI_RT_MODE_PREEMPTIVE` and the unknown mode keep the process stack. Set `EBI_RT_MODE_NONPREEMPTIVE` only if the host can guarantee that neither the process nor the worker thread changes during the interval. The operating system may pause execution and resume it on the same thread and stack.
5. The runtime checks the budgets and physical stack bounds before entering the synchronous version. If headroom is insufficient, it uses the process stack version. Arguments are evaluated only once. Both versions charge size and alignment at the original allocation site. Exhausting the logical quota raises `error:system_limit`. An uncaught error returns status 12 to the host and leaves the original output untouched.

In [`layers.ebi`](../tests/llvm_layers/layers.ebi), `outer/2` calls `child/2` through `relay/2` and `middle/2`. The two intermediate functions have no local slots, yet they pass along the synchronous guarantee obtained by the outer function. When the runtime grants the entire chain access to the native stack, it reserves work and machine frame space once and charges each of the two local slots separately against the logical quota. If the budget cannot cover the outer call, an inner call can request its own reservation based on its own upper bound.

| `ebi_rt_stack_config` field | Purpose |
|---|---|
| `quota` | Combined logical quota for both stacks. It defaults to 1 MiB and is separate from the resource buffer quota. |
| `mode` | Scheduling guarantee the host provides during a synchronous interval. It cannot change while an interval is active. |
| `native_limit` | Maximum number of native frame bytes reserved at once. Set it to 0 to use only the process stack without changing the scheduling mode. |
| `work_budget` | Maximum number of compiler-defined work units reserved at once. A value of 0 disables native stack grants. |
| `reserve` | Extra physical stack space to keep in reserve, at least 64 KiB. |

## A final call that borrows an owner

In [`exits:last/1`](../tests/permissions/exits.ebi), the final `read(C)` needs the cell until the read completes. The caller holds the cleanup obligation. It makes the same ordinary call as `V = read(C), V`, releases the cell on both success and failure, and reports `tail: false` in the ABI operations. A resolved `fun read/1` uses the same rule.

The compiler checks the loan, the result lifetime and the absence of suspension. Before optimization it also checks the full call graph for a path from the callee back to the caller, including ordinary calls inside resolved callbacks. Such a cycle would retain another owner and return point on every turn. The compiler rejects it. A call with no outstanding cleanup still qualifies for a [bounded tail transfer](../spec/06-regions.md#bounded-tail-calls) when its arguments and result meet the transfer rules.

## Yields, waits, and errors

An expression such as `self() ! ready` sends a literal atom to the active process. It does not create a suspension point. An adjacent receive can still suspend. A direct reference to a known, capture-free callback can be specialized before planning the wait. The [self-send tests](../tests/llvm_self_send.py) cover immediate delivery, remote delivery with local completion, and repeated callback applications in both scheduling modes. The [process driver](../spec/11-runtime-interop.md#cooperative-process-groups) also supports sending literal atoms to PIDs in the same group. Other message payloads require a broader ABI.

The native entry point in [`cooperate.ebi`](../examples/stack/cooperate.ebi) yields twice in succession. Each time control returns to the [host](../examples/stack/cooperate.cpp), the host checks that the result slot still holds its original value and resumes execution on its original fiber. This requires no external messages.

```sh
build/native/ebi build examples/stack/cooperate.ebi --backend llvm -O3 -o build/cooperate
clang++-21 -std=c++20 -Isrc/runtime examples/stack/cooperate.cpp build/cooperate/cooperate.o \
  build/native/src/runtime/libebi_runtime.a -pthread -o build/run-cooperate
build/run-cooperate
```

After both resumptions, the host checks suspension and resumption counts, mailbox state, and the result, then prints `7`. LLVM entry points and `ebi_rt_v1_resume` use Ebi status codes. Code 0 means the result has been delivered, and 13 means execution has suspended. The runtime's internal `EBI_RT_WAITING` code is 9. See the [mailbox ABI and host responsibilities](../src/runtime/mailbox.md).

- When `ebi_rt_v1_pending_kind` reports `EBI_RT_PENDING_YIELD`, the host can requeue the work immediately. For `EBI_RT_PENDING_RECEIVE`, it can wait for a matching message or a timeout. The host sends a message with `ebi_rt_v1_send_atom` and calls `ebi_rt_v1_resume` with a fresh output location. Keep the module containing the callback loaded until completion or process exit.
- The supported form of `receive` is in terminal position, with literal atom patterns and no guards. Omit the timeout or specify an integer from 0 to 4294967295 milliseconds. An explicit `erlang:yield()` can stand alone or have its result bound to a variable. It evaluates to `true` on resumption and yields in both scheduling modes.
- [Waits across function calls](../tests/llvm_await/awaiting.ebi) support statically resolvable call chains. A call takes numeric or Boolean arguments and appears as a complete statement or a result binding. On success, it returns a number of up to 16 bytes, returns a Boolean, or writes into a process stack slot reserved by the caller. Compatible tail calls can forward the result destination directly after cleanup. Other calls use the caller's resident frame and run its continuation exactly once after the callee finishes.
- Self-recursion and mutual recursion can span multiple scheduler turns. The compiler removes calls reachable only after a successful `erlang:yield/0` and resumption in the caller. The remaining call graph must be acyclic. An immediately ready `receive`, a yield on a different branch, or an `after` block reached only when recursion returns cannot guarantee a yield.
- [Tail transfers](../tests/llvm_reschedule/rounds.ebi) release the outgoing frame. [Non-tail calls](../tests/llvm_recursive_waits/recursive_waits.ebi) keep the caller's frame, destination and cleanup state. The runtime follows the links iteratively when results arrive. Deeper recursion can require more process memory. A failed frame expansion raises `error:system_limit`. Explicit region reservations still use the separate logical stack quota.
- A [`try/after`](../tests/llvm_after/protected.ebi) preserves the pending value or exception. If cleanup raises an error, that error replaces the previous outcome. [`catch`](../tests/llvm_catch/recovery.ebi) accepts literal `error:Atom` patterns and the [match reasons](../spec/11-runtime-interop.md#native-match-failures) `error:{badmatch,_}`, `error:{case_clause,_}` and `error:{try_clause,_}`, each with optional [guards](../spec/01-syntax.md#guard-evaluation). For the same reason, a false guard tries the next handler in source order. If none succeeds, the original exception propagates. Inner slots are reclaimed before the handler runs. Outer slots remain valid.
- In `try … of`, the handler covers only the protected block. A wait inside that block preserves the bindings needed by the selected clause. A guard in `of` or `catch` can raise a new exception. The current `after` runs before that exception reaches an outer handler. Restrictions still apply to stack traces, transferring outer resources across the handler boundary, and returning local objects from a handler.
- Live addresses borrowed from the host and binary snapshot descriptors cannot be carried directly across a wait. Hosts using the [read-only byte C ABI](../src/runtime/views.md) can save registered roots in the suspended state. Objects may move during a wait. Removing roots and running projection callbacks are prohibited while waiting. Process exit cancels pending resumptions. The host must wait until worker threads stop using the context before destroying it.

## Exceptions in expressions

A [`try` expression](../spec/01-syntax.md#exception-propagation) can supply a value to the next operation. For example, `increment(0)` returns `1` and `increment(2)` returns `6`.

```erlang
-spec increment(i32()) -> integer().
increment(X) ->
    Q = try 10 div X catch error:badarith -> 0 end,
    Q + 1.
```

The compiler emits the addition once at the join of the division and handler. An uncaught error skips it. The same rule applies to arguments, tuple fields, comparisons and discarded statements. A literal `erlang:error(Reason)` has no normal result. A returned `{error,Reason}` is an ordinary value. The existing caller-owned output slot and status codes are unchanged.

When a later operand suspends inside `try`, the process data stack retains the earlier operands. On resumption the compiler-generated continuation uses their original values. The [native tests](../tests/llvm_exceptions/resume.ebi) check send order, handler selection, cleanup, cancellation and resource reuse. The restrictions on which calls and values can cross a wait still apply. The [exception lowering rules](../spec/11-runtime-interop.md#exception-lowering) apply independently of the optimization switch for [variant binds](variants.md).

## Inspecting build artifacts

`--dump-runtime` lists suspension points and logically live values. When the corresponding features are enabled, `.abi.json`, `.opt.json`, and `.allocation.json` provide the following fields.

| Field | How to read it |
|---|---|
| `stack_sites` | Use the source location, value ID, and symbol to find caller reservations, direct construction, forwarding, or temporary objects, along with size and alignment. |
| `stack_selection` | `process` always uses the process stack. `native-if-granted` still requires runtime checks. The fields `reason`, `work`, `native_frame_bytes`, and `machine_frame_bytes` explain the decision. |
| `frame_abi` | `ebi-resident-frame-v1` identifies code that uses the aligned process frame cursor. |
| `receives`, `yields`, `invokes` | At registration, `live_bytes` counts the scalar slots in `slot_offsets` and each retained image in `snapshot_images` once. `frame_bytes` gives the entire activation size and `saved_bytes` counts bytes copied at suspension. A non-tail invocation reserves a reusable trailer at `call_offset`. `scalar_result_offset` locates a scalar destination. Tail transfers forward the destination directly. |
| `snapshot_images` | For each [cell snapshot](../spec/06-regions.md#resident-process-frames) with a live array, `value_id` identifies the original load or take. The runtime writes its result at the frame-relative `offset`. The slot reserves `bytes` at the specified `alignment`, with one addressable byte for an empty image. The `views` list contains distinct image-relative array offsets. Different alternatives can share an offset. The generated callback derives each live array address from its frame. |
| `stack_contracts` | A `-zero_alloc` declaration can report zero GC heap allocations only for a closed call chain checked against the IR before and after optimization and the ELF object. Process stack blocks, wait records, and other native allocations are counted separately. |

Dynamic peaks remain `null` at compile time. Use `ebi_rt_v1_stack_stats` to obtain the observed `process_peak`, `native_peak`, `peak_bytes`, `sync_entries`, and `last_fallback` values. The two stacks can peak at different times, so use `peak_bytes` for the combined logical peak. Use `ebi_rt_v1_frame_stats` for compiler frame space, segment growth and exit reclamation. Neither counter measures the worker's physical machine stack depth.

The performance benefit of the native stack depends on the entry point. The bounds of the main thread's stack on Linux can change, so the runtime must recheck them before each grant. For a pthread worker with a fixed stack, the runtime can reuse the bounds when the conditions permit. Follow the [benchmark instructions](../benchmarks/native/stack/README.md) to rerun the synchronous entry tests, round trips across waits, and comparisons with preemptive scheduling.

This implementation covers part of the [region and stack specification](../spec/06-regions.md#native-stack), the [scheduling guarantees](../spec/11-runtime-interop.md#stack-scheduling), and the LLVM stack lowering work for V1.7. The host currently schedules execution, sends messages, and resumes processes. A general preemptive scheduler, moving GC for arbitrary Ebi values, a general-purpose FFI, and final load-time verification of stack guarantees remain open. When the compiler is built with `EBI_ENABLE_RUNTIME=OFF`, the LLVM backend rejects explicit `stack` operations that require the runtime.
