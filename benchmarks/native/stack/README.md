# Stack selection for synchronous LLVM entry points and result slots that survive waits

Each [native stack](../../../docs/native-stack.md) measurement pair uses the same `-O3` object file and production runtime. The main thread and a separate pthread run in sequence on the same pinned CPU. The report lists their results separately.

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
ctest --test-dir build/native -R '^stack_measurement$' --output-on-failure
python3 -B benchmarks/native/stack/measure.py --output build/stack-pairs
```

CTest uses `--smoke` with two pairs of 256 calls each to check answers, stack selection, remaining quota, and the timing loop in the final linked binary. It sets no speed threshold. For a full run, use `--cpu` to select an allowed core. The default is the one with the lowest number. When comparing versions, choose separate output directories and keep the same `--seed` (default 271828) and CPU.

## Interpret the measurements

- Each pair fixes nonpreemptive scheduling, the module's logical quota, 1,048,576 work units, and a 65,536-byte safety margin. Only `native_limit` varies. A value of 0 forces fallback to the process stack, while 1,048,576 allows the native stack. Each phase starts with a fresh context. A separate control enables preemption at the same high limit to check fallback to the process stack. The report lists it under `preemptive_control` and excludes it from paired ratios.
- The two-byte caller slot in `worker` stays on the process stack. One synchronous `sum/2` call before the wait and another after it can use the native stack. Each batch runs a separate untimed `round_trip_check` on the first input and records stack and mailbox counts during the wait, after sending, and after resuming. The checks account for the resumption state's `saved_bytes` separately from the result slot. The timed run also checks every answer, actual pushes and pops, peak usage, allocations, synchronous regions, and send and receive counts.
- A full run has ten pairs. Both variants in a pair reuse a batch of 8,192 sets of random bytes. Both complete warmup and validation before timing the public entry point, runtime, and result write. Input generation and validation are outside the timed region. The order of the variants is randomized and balanced for each function and thread. The time ratio is the median of the per-pair native stack time divided by process stack time. The interval from the second to the ninth order statistic has nominal coverage of about 97.85% only for independent, identically distributed samples from a continuous distribution.
- Latency measurements run separately with 256 requests per variant per pair. A single server schedules one arrival every 100 microseconds. Each request records queue time and service time in nanoseconds, along with its status. Queue time includes host wake-up latency. P99 uses the nearest rank across all requests for the same scenario.

`measurement.txt` lists elapsed time per call or complete round trip, throughput, and P99 latency from arrival to completion. `measurement.json` retains samples for each pair, error rates, differences, counts, and individual request latencies. The directory also contains the inputs, runtime, LLVM IR, object files, and `linked.asm`. This benchmark sends immediately. It does not measure thread migration, independent senders, operating system waits, maximum gaps between safepoints, or wait latency for other processes. Unavailable costs are `null`. Results from shared machines are diagnostic only.
