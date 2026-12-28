# Native process mailboxes, yielding, and resumption across calls

[Native resource runtime](README.md) · [V1.6 native stack](../../docs/native-stack.md) · [Stacks and regions](../../spec/06-regions.md#native-stack) · [Runtime contract](../../spec/11-runtime-interop.md#stack-scheduling)

[ebi_mailbox.h](ebi_mailbox.h) gives each `ebi_rt_context` a private mailbox and one pending resumption point. The [owning system fiber](README.md#process-ownership) calls entry points and drives resumption. Senders on other threads can deliver data to its mailbox. This subset accepts only NUL-terminated literal atoms and compares them byte by byte. Support for general Ebi values, compound patterns, and arbitrary guards is still pending.

## Storage during a wait

A suspended process never needs a copy of the native call stack or a saved machine stack pointer. It returns to the owning scheduler. To resume, the driver calls the registered continuation in a new native frame with a fresh destination for the result.

| What survives | Where it lives |
| --- | --- |
| Live objects with process stack placement and caller-owned result slots | Stable blocks of the [process data stack](README.md#process-stack-and-execution-intervals), charged against the logical stack quota |
| Generated bindings, root IDs, offsets and pending parent calls | Aligned [resident frames](../../spec/06-regions.md#resident-frames) in stable process segments, accounted by `ebi_rt_v1_frame_stats` |
| Independent payloads passed through the host copy API | Private copies in [continuation and parent records](mailbox_internal.hpp), accounted by `saved_bytes` |
| Clause selection, cursor and deadline | The pending receive record in the mailbox |
| Resources and movable objects | Their process-local tables and registered roots |

For example, [the nested wait test](../../tests/llvm_await/driver.cpp) keeps two live two-byte slots during a wait. A poll without delivery leaves those four bytes intact. Successful completion pops both slots, and cancellation reclaims the slots and pending records once. A scalar wait can have zero user slot bytes and a live compiler frame at the same time. Fixed ownership preserves the identity of the process. Its scheduler is free to reuse the native stack between turns.

## Execution flow

The [native self-send example](../../tests/repair/cases/plain_effect.ebi) sends `zero` and `one` from Ebi. LLVM lowers `self() ! LiteralAtom` to the current context's mailbox. The builtin must be the actual self operation and the atom must be representable by the runtime. Messages already in the queue participate in the next receive in arrival order.

1. Acquire protection with `ebi_rt_v1_process_enter` at the public entry. Generated code calls `ebi_rt_v1_receive_frame`, `ebi_rt_v1_yield_frame` and `ebi_rt_v1_invoke_frame` on the owner. A wait requires the current top frame, its full size, no active synchronous interval and no operation that pins data.
2. `receive` searches the mailbox in arrival order for the first matching message. If several clauses match that message, the first clause wins. On a match, the runtime removes only that message and writes the zero-based clause index. On timeout, it writes the clause count and leaves all unconsumed messages in the mailbox. Both outcomes return `EBI_RT_OK`, and the running code executes the selected branch directly.
3. If the process must wait, the runtime records the frame address, size and resume entry point. A receive also borrows its immutable table of literal atoms from the loaded module. The runtime returns `EBI_RT_WAITING` with the index and result unchanged. Slot mutation is blocked as soon as the wait is registered. The running code calls `ebi_rt_v1_process_leave` to end the turn. A rejected registration leaves cleanup to the caller.
4. Any thread can send a message with `ebi_rt_v1_send_atom(ctx, "ready")`. Only the owner can try to resume the process, by calling `ebi_rt_v1_resume(out, ctx)` with a fresh result slot. If no message matches and the deadline has yet to pass, the runtime retains the record and returns the waiting status. Once a result is available, the runtime acquires exclusive execution rights for the process, removes the old record, and releases the lock before calling the resume function. Resumption never replays work completed before suspension.
5. The resume function can wait again or finish and pass results back through the call chain. The runtime handles `process_enter` and `process_leave` for this resumption and returns the final Ebi status to the host. A waiting process cannot restart through an ordinary entry point. Each process stays on its original fiber until final cleanup.

## Yielding the current process voluntarily

LLVM lowers `erlang:yield/0` to `ebi_rt_v1_yield_frame(ctx, frame, bytes, resume)`. It suspends in both scheduling modes. The owning fiber can immediately return the process to the tail of its local queue. The next call to `ebi_rt_v1_resume` invokes the callback with the same frame and index 0. Together, these steps count as one suspension and one resumption. All mailbox messages and timeout counts stay intact.

The host can query the current wait type with `ebi_rt_v1_pending_kind(&kind, ctx)`. The query does not acquire execution rights. The result is a snapshot. Only the owner may act on it.

| Pending kind | What the host can do |
|---|---|
| `EBI_RT_PENDING_NONE` (0) | There is no pending record. A running, completed, or exited process can report this value |
| `EBI_RT_PENDING_RECEIVE` (1) | Try to resume after sending a message or reaching the deadline |
| `EBI_RT_PENDING_YIELD` (2) | Resume on the owning fiber on the next turn |

## Waiting across function calls

`ebi_rt_v1_invoke_frame(out, ctx, slot, frame, bytes, start, complete)` calls a child that may suspend during the current process interval. The compiler evaluates the arguments first and reserves a process slot when the result needs one. A non-null `slot` must identify a live slot in this process. The compiler guarantees its size and alignment.

1. The runtime uses the caller's last 64 bytes for the parent link and a 16-byte aligned scalar result. A null `slot` selects that scalar destination. The caller keeps its frame alive until the child completes.
2. `start(child_out, ctx, frame)` runs the child. On synchronous completion the runtime unlinks the caller and runs `complete(out, ctx, frame, child_out, child_status)` immediately. The callback checks the status before reading the result, handles errors, ends borrows and cleans up slots.
3. If the child suspends, the runtime appends the prepared caller record to the wait record. This step allocates no memory and saves no pointer to the host's `out`. On resumption, results pass from the innermost call to each successive caller's `complete` callback. Only the outermost callback uses the `out` supplied by the host for this resumption.
4. A callback can call another child, wait for a message or yield. The link is detached before `complete` starts, so the same trailer can serve a second child. If the callback suspends again, the runtime attaches only the remaining outer records to the new wait.

The compiler accepts [recursive waiting calls](../../spec/06-regions.md#resident-frames) when each cycle must cross a successful explicit yield. Each retained caller contributes a resident frame. Completion walks the chain in a loop on the owning fiber. A deep return therefore needs no matching chain of native call frames. If a new segment cannot be reserved, the caller receives status 12 (`error:system_limit`) before the child body runs. Already completed effects remain visible. The [recursive wait tests](../../tests/llvm_recursive_waits/driver.cpp) check the separate frame and user slot counts through completion, resuspension, allocation failure and cancellation.

## Host callbacks with independent payloads

`ebi_rt_v1_receive`, `ebi_rt_v1_yield` and `ebi_rt_v1_invoke` retain the copy contract for hosts that supply temporary state. A pending receive owns a copy of its table. A host invocation reserves a copy and a parent record before running `start`. On reservation failure it skips `start` and calls `complete(out, ctx, state, NULL, 12)` with the original payload for error handling. The same chain can contain both host records and resident links.

## Two sets of status codes

| Event | Runtime status for `receive` and `yield` | Ebi entry status for `invoke`, `resume`, and callbacks |
|---|---|---|
| Waiting | `EBI_RT_WAITING` (9) | `EBI_RESUME_WAITING` (13) |
| Process has exited | `EBI_RT_CLOSED` (6) | `EBI_RESUME_CLOSED` (9) |
| Foreign worker or conflicting execution interval | `EBI_RT_NOT_OWNER` (5) | `EBI_RESUME_NOT_OWNER` (8) |
| Invalid argument or missing required state | `EBI_RT_BADARG` (4) | `EBI_RESUME_BADARG` (2) |

Timeouts are in milliseconds. A timeout of `0` checks only the current queue. `UINT64_MAX` waits indefinitely. Finite waits use a monotonic clock starting when the receive operation begins. Messages that arrived on time still take priority if the host resumes after the deadline. Later messages stay in the mailbox for a future receive. Retries during a wait scan only new messages. The runtime starts no timer thread of its own.

## State and process exit

A resident frame includes its 16-byte link. It remains live through re-registration and is released after the activation's final use. Host payload copies have at least 16-byte alignment and expire when their callbacks return. A zero-length host payload permits a null pointer. Neither path may retain the host's result address or a pointer into a returned native frame. Keep moving objects reachable through registered roots and relative offsets. Keep the callback modules and their borrowed tables loaded until completion or exit.

The owner calls `ebi_rt_v1_context_exit` to cancel the entire pending call chain, record one cancellation, and clear all unconsumed messages. If the owner is still inside the process, the process stack stays live until the protected interval ends. If a C++ exception crosses a callback boundary or the callback's waiting status disagrees with the actual suspension record, the runtime terminates the process and reports `EBI_RESUME_TRAP`. Leaving the process execution interval releases any remaining synchronous guarantees and process stack slots. The host can destroy the context only after all worker threads have stopped using it.

After exit, `ebi_rt_v1_mailbox_stats` still reports waits, resumptions, cancellations and discarded messages. `saved_bytes` counts only pending host copies, including caller payloads. A generated wait has zero copied bytes even when the entire chain is live. Read compiler frame usage with `ebi_rt_v1_frame_stats` and user slot usage with `ebi_rt_v1_stack_stats`.

## Verification

Run these commands from the repository root.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
ctest --preset native -R '^(native_(mailbox|invoke|resident|views)|llvm_(resident|recursive_waits))$' --output-on-failure
```

The [resident runtime tests](tests/resident.cpp) cover invalid frames, wrong owners, repeated registration, reuse and mixed host chains. The [LLVM execution test](../../tests/llvm_resident.py) blocks fresh C++ allocations during a prepared wait, checks a 51-frame chain across two segments and injects a segment growth failure.

The [mailbox tests](tests/mailbox.cpp) check selective receive, foreign resume rejection and successive local resumptions, arrivals before and after a timeout, exit while waiting or resuming, exception cleanup, message order with four concurrent senders, and 10,000 repeated waits. They also test voluntary yields in both scheduling modes, the completion order of nested calls, reservation failures, and the return through 10,000 nested calls that yield in sequence. Results go to `build/native/src/runtime/tests/mailbox-events.json`.

On Linux x86-64, [`native_invoke`](tests/invoke.c) calls the production runtime from C11. It uses [link-time wrappers](tests/invoke_allocations.cpp) to force separate allocation failures for the state and the call record. It checks that the runtime reports status 12, skips the child, and cleans up the result slot. It also blocks further allocations after a child yields and verifies that the runtime can still reattach the call chain and resume execution. [`native_views`](tests/views.cpp) moves registered slices during both kinds of wait and checks owner-only resumption and root lifetimes.
