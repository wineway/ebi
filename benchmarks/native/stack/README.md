# Calling costs, process stack placement and resumption

[Ordinary calls](#ordinary-calls) measure steps within one process turn. The first experiment below measures complete public entries. Each [native stack](../../../docs/native-stack.md) pair uses the same `-O3` object file and production runtime. The main thread and a separate pthread run in sequence on the same pinned CPU. The report lists their results separately.

| Module | Work in one measurement | Logical quota |
|---|---|---:|
| [points](../../../tests/llvm_stack/points.ebi) | Call `sum_coords/2`, including the caller's result slot | 2 bytes |
| [wide](../../../tests/llvm_stack/wide.ebi) | Call `wide/2`, including the temporary tuple | 2 bytes |
| [worker](../../../examples/stack/worker.ebi) | Call `wait_sum/2`. Once it returns a waiting status, send `ready` from the same thread and resume the call to completion | 4 bytes |

## Reproduce the measurements

Run the commands from the repository root on Linux x86-64. The defaults are Clang 21 and llvm-objdump 21. Use `--cxx`, `--objdump`, `--ebi`, and `--runtime` to set specific paths.

```sh
cmake -S . -B build/native -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=clang++-21 -DEBI_ENABLE_RUNTIME=ON
cmake --build build/native --target ebi ebi_runtime -j2
ctest --test-dir build/native -R '^stack_(measurement|calls)$' --output-on-failure
python3 -B benchmarks/native/stack/measure.py --output build/stack-pairs
```

CTest uses `--smoke` with two pairs of 256 calls each to check answers, stack selection, remaining quota, and the timing loop in the final linked binary. It sets no speed threshold. For a full run, use `--cpu` to select an allowed core. The default is the one with the lowest number. When comparing versions, choose separate output directories and keep the same `--seed` (default 271828) and CPU.

## Interpret the measurements

- Each pair fixes nonpreemptive scheduling, the module's logical quota, 1,048,576 work units, and a 65,536-byte safety margin. Only `native_limit` varies. A value of 0 forces fallback to the process stack, while 1,048,576 allows the native stack. Each phase starts with a fresh context. A separate control enables preemption at the same high limit to check fallback to the process stack. The report lists it under `preemptive_control` and excludes it from paired ratios.
- `worker` keeps its two-byte caller slot on the process stack and a separate 32-byte resident frame through the wait. The temporary in each synchronous `sum/2` uses the native stack when granted and the process stack on fallback. `round_trip_check` records stack, frame and mailbox counts before delivery, after sending and after resuming. `saved_bytes` remains zero. The native run must show one completed grant before delivery and two after resumption, with no grant active at either observation.
- In `points` and `wide` a native grant can avoid the only process block allocation in that turn. In `worker` the retained slot needs its own block in both runs. The fallback can reuse free space there for both calls to `sum/2`. Check the allocation counts before attributing a time difference to the choice of stack.
- A full run has ten pairs. Both variants in a pair reuse a batch of 8,192 sets of random bytes. Both complete warmup and validation before timing the public entry point, runtime, and result write. Input generation and validation are outside the timed region. The order of the variants is randomized and balanced for each function and thread. The time ratio is the median of the per-pair native stack time divided by process stack time. The interval from the second to the ninth order statistic has nominal coverage of about 97.85% only for independent, identically distributed samples from a continuous distribution.
- Latency measurements run separately with 256 requests per variant per pair. A single server schedules one arrival every 100 microseconds. Each request records queue time and service time in nanoseconds, along with its status. Queue time includes host wake-up latency. P99 uses the nearest rank across all requests for the same scenario.

`measurement.txt` lists elapsed time per call or complete round trip, throughput, and P99 latency from arrival to completion. `measurement.json` retains samples for each pair, error rates, differences, counts, and individual request latencies. The directory also contains the inputs, runtime, LLVM IR, object files, and `linked.asm`. This benchmark sends immediately on the owning worker. It excludes external senders, operating system waits, maximum gaps between safepoints and wait latency for other processes. Unavailable costs are `null`. Results from shared machines are diagnostic only.

## Ordinary calls

Run the second experiment on a pinned CPU. Pass both optional baseline paths to compare against a matching compiler and runtime built before resident frames. Omit both paths for a single build.

```sh
python3 -B benchmarks/native/stack/calls.py --output build/stack-calls
python3 -B benchmarks/native/stack/calls.py --output build/stack-comparison \
  --baseline-ebi "$OLD_BUILD/ebi" --baseline-runtime "$OLD_BUILD/src/runtime/libebi_runtime.a"
```

[The Ebi loops](calls.ebi) compute the same integer recurrence. Each of 16 trials uses 65,536 steps after 128 untimed warmup steps. [The driver](calls.py) randomizes case order, balances which build runs first and uses the same input in each pair. It checks the linked calls in `linked.asm` and compares results, actual pushes, peak frame size and allocations. Time excludes validation. Counters include the warmup.

| Case | What one step includes |
| --- | --- |
| `direct` | Integer recurrence in a tail loop |
| `ordinary` | The recurrence in one direct helper with inlining disabled |
| `resident` | The ordinary loop inside a waiting function with one yield after all steps |
| `placed` | One helper each step with a two-byte process slot, then one yield after the loop |
| `pause` | One helper, yield and resume every step |
| `immediate` | A complete public call through a child with an immediately ready zero-timeout receive |

`calls.txt` reports median nanoseconds per step. `calls.json` records the machine, settings, artifact hashes, commands and raw samples. These timings include dependent arithmetic and control flow. A small difference between `ordinary` and `direct` cannot establish a fixed latency for the machine call instruction. Use `--smoke` for a short structural and correctness check without a speed threshold.
