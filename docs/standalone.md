# Building a standalone Ebi program

An Ebi program with a public `main/0` and a supported scalar result can start directly on Linux x86-64. Its launcher runs the initial process and any supported children as a [cooperative group](#process-groups), drives their resumptions and releases resources at exit. The launcher and Ebi runtime are part of the executable. The system loader and normal C and C++ libraries remain dynamic dependencies.

## Build, run and verify

Run these commands from the project root after a [native build](../README.md#build-and-run-your-first-program).

```sh
ebi=build/native/ebi
runtime=build/native/src/runtime/libebi_runtime.a
"$ebi" build examples/standalone/counter.ebi --standalone --link-runtime "$runtime" -o out/counter
out/counter/counter.run
"$ebi" build examples/standalone/counter.ebi --standalone --link-runtime "$runtime" -o out/counter --verify-only
```

The [counter](../examples/standalone/counter.ebi) prints `42`. It puts an integer in a typed cell, sends itself `later` and `read`, then yields. When it resumes, the receive expression skips `later` and selects `read`. Taking the cell transfers its value and consumes the handle. The runtime discards the one unmatched message at exit.

Use the runtime archive built with this exact compiler. With an installed toolchain the pair is `bin/ebi` and `lib/libebi_runtime.a` under the same prefix. The compiler carries its startup object and process driver. It still needs the configured C++ driver, system linker and libraries at build time. The resulting `.run` can execute in an empty directory without the compiler, archive, object files, source tree or Rocq.

### Reading the output

The first source module supplies the entry point. Supply all modules of the checked batch in the same order when replaying it. `main/0` must be public through `-export`. Its result can be a machine integer through 128 bits, a representable [integer domain](../spec/11-runtime-interop.md#integer-domain-abi) including disjoint intervals, `integer()`, a finite `f32()` or `f64()`, a boolean or a single literal atom. The launcher uses the slot width and calling convention of that entry. It reads the result only when the status is zero.

| Exit code | Meaning |
|---|---|
| 0 | Successful execution. Standard output contains one value and a newline. |
| 1 | An uncaught Ebi exception. Standard error identifies its status and label. |
| 2 | The launcher cancelled a saved continuation. |
| 64 | An invalid, repeated or incompatible launcher argument. |
| 70 | Startup, process management, cleanup or output failed. |

## Inspect execution and cleanup

```sh
out/counter/counter.run --ebi-stats
out/counter/counter.run --ebi-cancel-after=1 --ebi-stats
```

The second invocation intentionally exits with code 2 at the first yield. The optional last line on standard error is JSON. Check `cell_takes`, `cell_exit_reclaims` and `mailbox_exit_discards`. The completed program has counts `1,0,1`. The cancelled program has `0,1,2`. Both runs finish with zero live handles, pending continuations and used stack bytes. `stack_used_bytes` counts user slots. `frame_used_bytes` and `frame_peak_bytes` measure resident activations separately. `frame_pushes` and `frame_pops` balance on every exit, including `frame_exit_reclaims` during cancellation. `mailbox_saved_bytes` counts only copied state and remains zero for generated waits. `group_child_frame_peak_bytes` gives the largest peak of an individual child.

| Launcher argument | Effect |
|---|---|
| `--ebi-stats` | Print the process counters after cleanup. |
| `--ebi-quota=N` | Set the byte quota for resources and, when enabled, a separate quota of the same size for the movable byte heap. |
| `--ebi-stack=N` | Set the logical process stack quota per process in bytes. The default is 1 MiB. |
| `--ebi-processes=N` | Limit the number of live processes including the root. Accept 1 to 65,536. The default is 1,024. |
| `--ebi-scheduler=cooperative` | Use the default nonpreemptive scheduler. Eligible synchronous stack sites still have to pass the [native stack checks](native-stack.md). |
| `--ebi-scheduler=conservative` | Use the process data stack for those sites. |
| `--ebi-cancel-after=N` | Cancel the group at the root's Nth saved suspension. Counting starts at one. Repeated polls of a pending receive count once. |
| `--ebi-dependencies` | Used alone, print the paths of loaded system libraries and the loader without running Ebi code. |

## Process groups

The [family example](../examples/standalone/family.ebi) creates a child and sends it `start`. The child yields before replying to its parent. Both run on the same system fiber.

```sh
"$ebi" build examples/standalone/family.ebi -O3 --standalone --link-runtime "$runtime" -o out/family
out/family/family.run --ebi-processes=2 --ebi-stats
```

The program prints `42`. The JSON counters on standard error show two live processes at peak, two PID sends and four execution turns. The parent waits, the child yields, the child replies, and the parent finishes. `group_fiber` is the unique generation of the scheduler within the runtime instance. All PIDs in this group share that generation. A second group cannot reuse it.

The launcher owns one system fiber on its calling thread. It takes turns from a local FIFO. Children start only after their parent gives up its turn. Every process keeps the same owner through waits, GC, cancellation and final cleanup. There is no work stealing, reassignment or remote resumption. A busy process that never suspends can keep the fiber busy. Both scheduler settings retain this rule. They select the guarantees for synchronous native stack use.

Each process has its own stack, resource table and mailbox. A saved wait keeps its original monotonic deadline. A poll without delivery increments `group_empty_polls` and consumes no execution turn. After a whole round without progress the driver increments `group_idle_rounds` and sleeps for a millisecond. The driver never waits on one mailbox while another process can run. A receive without a timeout can wait forever. With collection enabled, the owner may relocate rooted byte objects during a wait.

Use `self/0`, `spawn/1` with a known zero-argument function or a simple forwarding closure, and `Pid ! literal_atom`. The closure can carry independently copied PIDs and supported scalar values. Delivery is limited to this group. An unlinked child can fail independently. When the root finishes or is cancelled, the driver stops its remaining children and closes all contexts. A host using the [C driver](../src/processes/ebi_processes.h) links `libebi_processes.a` before `libebi_runtime.a` and destroys its root context on the creating worker after the run.

## What the compiler verifies

A successful build publishes a complete batch. Each module keeps its `.o` and `.abi.json`. The entry module also owns `.run` and `.link.json`. The link report identifies the source inputs, member objects, startup code, entry adapter, process driver, runtime archive and linked executable. The scheduler fields record `system_fibers_per_group = 1`, `process_affinity = lifetime` and `work_stealing = false`. It records the interpreter, direct library requirements, the actual loaded dependency graph and library hashes. The compiler checks native definitions and loader settings, then runs a dependency probe on a privately built image. This probe skips the source entry, including a `main/0` that would normally wait forever.

`--verify-only` reproduces the batch in private storage and compares it with the published files. It never runs the submitted executable. Changes to inputs, flags, libraries, program contents or the expected executable mode `0755` can invalidate the check. Rebuilding a managed batch replaces or retires its executable only when the old inventory and permissions match. An unrelated same-name file prevents publication. A successful check describes the observed build environment. A later machine or loader configuration can change which system libraries run.

The profile requires a native build with the runtime enabled and sanitizers disabled. It uses the baseline CPU. Host integer imports, mandatory in-place update proofs, ownership transfers at the entry boundary and general tagged results require other supported entry paths. See the [contracts](../spec/11-runtime-interop.md#standalone-execution) and [regression tests](../tests/README.md#standalone-execution) for scope.
