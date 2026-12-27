# Native process mailboxes, yielding, and resumption across calls

[Native resource runtime](README.md) · [V1.6 native stack](../../docs/native-stack.md) · [Stacks and regions](../../spec/06-regions.md#native-stack) · [Runtime contract](../../spec/11-runtime-interop.md#stack-scheduling)

[ebi_mailbox.h](ebi_mailbox.h) gives each `ebi_rt_context` a private mailbox and one pending resumption point. The host calls entry points, sends messages, decides when to resume execution, and manages worker threads. This subset accepts only NUL-terminated literal atoms and compares them byte by byte. Support for general Ebi values, compound patterns, and arbitrary guards is still pending.

## Execution flow

1. Acquire protection with `ebi_rt_v1_process_enter` on entry to a compiled process. Only the current worker thread can call `ebi_rt_v1_receive`, `ebi_rt_v1_yield`, and `ebi_rt_v1_invoke`. Before calling them, leave any synchronous native stack interval and finish any native operation that pins data.
2. `receive` searches the mailbox in arrival order for the first matching message. If several clauses match that message, the first clause wins. On a match, the runtime removes only that message and writes the zero-based clause index. On timeout, it writes the clause count and leaves all unconsumed messages in the mailbox. Both outcomes return `EBI_RT_OK`, and the running code executes the selected branch directly.
3. If the process must wait, the runtime copies the match table and state bytes and saves the resume function's entry point. It then returns `EBI_RT_WAITING`, leaving the clause index and result slot unchanged. The running code calls `ebi_rt_v1_process_leave` to release the worker thread. If the runtime cannot create the wait record, the caller retains responsibility for its resources and error cleanup.
4. Any thread can send a message with `ebi_rt_v1_send_atom(ctx, "ready")`. The host can try to resume the process on any available worker thread by calling `ebi_rt_v1_resume(out, ctx)` with a fresh result slot. If no message matches and the deadline has yet to pass, the runtime retains the record and returns the waiting status. Once a result is available, the runtime acquires exclusive execution rights for the process, removes the old record, and releases the lock before calling the resume function. Resumption never replays work completed before suspension.
5. The resume function can wait again or finish and pass results back through the call chain. The runtime handles `process_enter` and `process_leave` for this resumption and returns the final Ebi status to the host. A waiting process cannot restart through an ordinary entry point. A process can run on only one worker thread at a time.

## Yielding a worker thread voluntarily

On the native path, the Ebi built-in `erlang:yield/0` maps to `ebi_rt_v1_yield(ctx, state, bytes, resume)`. On success, the runtime always copies the state and suspends execution, regardless of whether preemption is enabled. The host can immediately put the process back on the run queue. The next call to `ebi_rt_v1_resume` invokes the callback with index 0. Together, these steps count as one suspension and one resumption. All mailbox messages and timeout counts stay intact.

The host can query the current wait type with `ebi_rt_v1_pending_kind(&kind, ctx)`. The query does not acquire execution rights. Another worker thread may resume the process before the host acts on the result.

| Pending kind | What the host can do |
|---|---|
| `EBI_RT_PENDING_NONE` (0) | There is no pending record. A running, completed, or exited process can report this value |
| `EBI_RT_PENDING_RECEIVE` (1) | Try to resume after sending a message or reaching the deadline |
| `EBI_RT_PENDING_YIELD` (2) | Resume as soon as the previous worker thread releases execution rights |

## Waiting across function calls

`ebi_rt_v1_invoke(out, ctx, slot, state, bytes, start, complete)` calls a child function that may suspend during the current process execution interval. The compiler must evaluate the arguments first, then reserve a process stack slot if the result layout requires one. A non-null `slot` must point to the start of a live slot on this process's stack. The compiler guarantees its size and alignment. A null `slot` selects a 16-byte scalar slot that the runtime provides on a 16-byte boundary.

1. Before the call, the runtime copies `bytes` bytes of state and reserves a record for the completion callback. If space runs out, it skips `start` and calls `complete(out, ctx, state, NULL, 12)` directly. It passes the original state so the generated code can handle `error:system_limit` and release any slots already reserved.
2. `start(child_out, ctx, copied_state)` runs the child function. If the child finishes synchronously, the runtime immediately calls `complete(out, ctx, copied_state, child_out, child_status)`. The completion callback checks the status first and reads the result only on success. It handles errors, ends borrows, and cleans up slots.
3. If the child suspends, the runtime appends the prepared caller record to the wait record. This step allocates no memory and saves no pointer to the host's `out`. On resumption, results pass from the innermost call to each successive caller's `complete` callback. Only the outermost callback uses the `out` supplied by the host for this resumption.
4. Any callback can call another child function, wait for a message, or yield voluntarily. If it suspends again, the runtime appends only the remaining outer records to the new wait record. A completion callback that has already started must save any data it will need later.

## Two sets of status codes

| Event | Runtime status for `receive` and `yield` | Ebi entry status for `invoke`, `resume`, and callbacks |
|---|---|---|
| Waiting | `EBI_RT_WAITING` (9) | `EBI_RESUME_WAITING` (13) |
| Process has exited | `EBI_RT_CLOSED` (6) | `EBI_RESUME_CLOSED` (9) |
| Another worker thread holds execution rights | `EBI_RT_NOT_OWNER` (5) | `EBI_RESUME_NOT_OWNER` (8) |
| Invalid argument or missing required state | `EBI_RT_BADARG` (4) | `EBI_RESUME_BADARG` (2) |

Timeouts are in milliseconds. A timeout of `0` checks only the current queue. `UINT64_MAX` waits indefinitely. Finite waits use a monotonic clock starting when the receive operation begins. Messages that arrived on time still take priority if the host resumes after the deadline. Later messages stay in the mailbox for a future receive. Retries during a wait scan only new messages. The runtime starts no timer thread of its own.

## State and process exit

The state copy has at least 16-byte alignment. A zero-length state permits a null pointer. The compiler must check every address in the state. A result slot that survives suspension must never point into a worker thread's stack frame after that frame has returned. Save data managed by a moving collector as a valid root and offset. Raw pointers in the state copy do not relocate automatically. A callback must retain neither the host's result address nor the address of the state copy. The host must keep all modules containing these callbacks loaded until the current execution and any subsequent waits have ended.

`ebi_rt_v1_context_exit` cancels the entire pending call chain, records one cancellation, and clears all unconsumed messages. If a worker thread is still running the process, the process stack stays live until the protected interval ends. If a C++ exception crosses a callback boundary or the callback's waiting status disagrees with the actual suspension record, the runtime terminates the process and reports `EBI_RESUME_TRAP`. Leaving the process execution interval releases any remaining synchronous guarantees and process stack slots. The host can destroy the context only after all worker threads have stopped using it.

After exit, the host can still call `ebi_rt_v1_mailbox_stats` to query waits, resumptions, cancellations, and unconsumed messages. The `saved_bytes` count sums the lengths of the pending state and the saved state of every caller. It excludes alignment padding, scalar result space, and process stack slots. The mailbox, atom copies, and state records use native memory outside the buffer and process stack quotas.

## Verification

Run these commands from the repository root.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
ctest --preset native -R '^native_(mailbox|invoke|views)$' --output-on-failure
```

The [mailbox tests](tests/mailbox.cpp) check selective receive, successive resumptions across threads, arrivals before and after a timeout, exit while waiting or resuming, exception cleanup, message order with four concurrent senders, and 10,000 repeated waits. They also test voluntary yields in both scheduling modes, the completion order of nested calls, reservation failures, and the return through 10,000 nested calls that yield in sequence. Results go to `build/native/src/runtime/tests/mailbox-events.json`.

On Linux x86-64, [`native_invoke`](tests/invoke.c) calls the production runtime from C11. It uses [link-time wrappers](tests/invoke_allocations.cpp) to force separate allocation failures for the state and the call record. It checks that the runtime reports status 12, skips the child, and cleans up the result slot. It also blocks further allocations after a child yields and verifies that the runtime can still reattach the call chain and resume execution. [`native_views`](tests/views.cpp) moves registered slices during both kinds of wait and checks resumption across threads and root lifetimes.
