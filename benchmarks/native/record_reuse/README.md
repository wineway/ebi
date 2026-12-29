# Record update costs

This Linux x86-64 experiment compares a previous Ebi compiler, the candidate
and [handwritten C++](reference.cpp) on the same 16-slot table. It covers
fixed-capacity updates and returning two versions. It does not measure a
growing map, rehashing, persistent snapshots, dispatch between CPUs or
request latency under load.

## Reproduce

Use Clang and LLVM 21.1. From the repository root, run the untimed kernel
checks against the current compiler and C++ alone.

```sh
cmake --preset no-gc
cmake --build --preset no-gc --target ebi
python3 -B benchmarks/native/record_reuse/measure.py --smoke \
  --ebi build/no-gc/ebi --cxx clang++-21 --objdump llvm-objdump-21
```

For a full comparison use a fresh output path. Build the earlier compiler
from an archive of its committed sources with the same Release preset.
Check that the chosen logical CPU is available. Reserve it and its SMT
sibling for the experiment when possible.

```sh
mkdir -p build/reuse-base/source
git archive f25a79be1579bc063dcff2718bad7f4ca9e37592 | tar -x -C build/reuse-base/source
(cd build/reuse-base/source && cmake --preset no-gc && cmake --build --preset no-gc --target ebi)
python3 -B benchmarks/native/record_reuse/measure.py \
  --baseline build/reuse-base/source/build/no-gc/ebi --ebi build/no-gc/ebi \
  --output build/reuse-observations
python3 -B benchmarks/native/record_reuse/pairs.py --cpu 15 --output build/reuse-observations
```

[The observation report](results.md) includes [paired samples](pairs.csv).
To export a new set or recompute the checked-in timing statistics, use the
following commands. Each CSV row is one matched comparison. The order
field uses `N` for candidate, `O` for previous, `C` for C++ and optionally
`P` for Ebi before the helper placement change. The `pre_policy_ns`
column is empty when the fourth compiler is absent. Counts apply to each
sweep. Each nanosecond total sums the steady sweeps in one process.
Each input and oracle digest is FNV-1a over defined fields encoded as little-endian unsigned 64-bit words.

```sh
python3 -B benchmarks/native/record_reuse/pairs.py --export build/reuse-observations > build/reuse.csv
python3 -B benchmarks/native/record_reuse/pairs.py --rescore benchmarks/native/record_reuse/pairs.csv
```

## What each call does

[The Ebi template](reuse.ebi.in) takes its group, table and update helpers
from [live.ebi](../../../tests/record_reuse/live.ebi). Both languages use
two groups of eight slots with three 64-bit words per group. A multiplicative
hash selects the first group and seven fingerprint bits. Packed-byte matches
identify candidate lanes, then key equality decides the hit. Both preserve
the read-only input, return a status and publish complete results only on
success. Both read packed keys and values low byte first.

- **Boundary** uses one update per entry, Ebi `--no-inline` and C++
  `noinline` helpers. The trace checks the hash, lookup, update and
  successful group replacement calls.
- **Batch** allows normal inlining, with eight updates per entry.
  Each update sees the result of the previous one.

Both use `-O3`, baseline x86-64 and no LTO. They link against the exact
same separately compiled [timing host](host.cpp). Each status and every
word, including unfilled output sentinels, are compared with an independent
[slot-by-slot model](../../../tests/record_reuse/table_oracle.hpp). The
host verifies the entire input still equals its original value.

| Workload | Initial fill and operation order | Successful publication |
| --- | --- | --- |
| `overwrite` | Four keys per home group, random existing keys | Final table |
| `mixed` | Four per group, alternate hit and fresh insert by row and turn, 50% each | Final table |
| `cross` | Twelve with the same home, select among the four displaced keys | Final table |
| `full` | Sixteen keys, all hits until a missing final key | None, status −1 |
| `retained` | As in overwrite, keep the previous version observable | Penultimate and final tables |

Two controls supplement each mode. `abi` passes a zero count and returns
the original table, so this includes entry checks, any snapshot and
publication. `early` requests eight updates and fails on the first. That
costs one attempt with no successes. A full batch in `full` makes seven
successful updates followed by one failure. Neither failure publishes
anything. Unit costs count actual attempts, including the failed attempt.
The ABI control counts calls. All successful returns have status zero.

## Sampling and evidence

[The driver](pairs.py) pins itself and all children to one logical CPU.
Each fresh process first touches its data there. For each mode and workload
it runs three or four implementations in random order on the same 4,096
input rows. The [generator](cases.hpp) draws distinct initial keys by partial
shuffle within each home group and uses a seeded `mt19937_64` stream for
keys and values. Each round uses new seeds and shuffles workload order.
Each process runs a single first call and one full warm-up before steady
sweeps. Clocks enclose only the loop over inputs, kernel calls and status
stores. Data preparation, initial filling, checking after every sweep and
printing take place outside the clock.

An excluded five-sweep pilot determines a common repeat count per cell,
rounding up from 5 ms divided by the fastest median sweep time. Each of
31 fresh rounds yields one paired comparison of summed steady sweep times.
The median, unscaled median absolute deviation and ordered observations
10 and 22 describe each cell separately. The interval has 97.055% nominal
coverage for the population median under independent, identically
distributed continuous observations. Shared-machine interference and
serial correlation can weaken that interpretation.

A median candidate/previous time ratio of at least 1.05 triggers a separate
31-round run with new seeds and the same repeat count. No round is trimmed
or replaced. Invalid work, CPU placement or artifacts abort the run. A
ratio interval spanning 1.05 leaves the five-percent regression threshold
unresolved. The C++ time target is 1.00 and an interval spanning it leaves
the ordering uncertain. Throughput ratios reverse the time ratios within
each pair.

- `verified.json` records commands, tool and file hashes, linked object
  checks, initial correctness runs, build and link wall times, object and
  text sizes, and the path measurements. The directory also contains IR,
  reports, linked disassembly, binaries and compressed register traces.
- [The trace audit](costs.py) binds the same object to both hosts and
  checks the call inside each timed loop. It rejects unresolved symbols,
  including external allocation and GC helpers. Short traced runs count
  attempts through actual `put` calls, surviving `locate` calls or an
  inlined countdown and its hash operands. Reads and writes include all
  spills, calls and returns. Peak stack includes the touched red zone below the incoming stack pointer. Per-turn
  result stores cover only the destination table. Direct whole-table copy
  bytes are a lower bound from observed register transfers preserving all
  48 offsets. Scalar reconstruction and spills can contribute additional
  traffic. These path observations do not estimate workload averages.
- `plan.json` records the sampling policy and host details. `pilot`,
  `initial` and `retest` each have a JSON schedule saved before execution
  and a JSONL log of commands, order, seeds, input and answer digests,
  counts and raw durations. Counts in each raw record apply to one sweep.
  First call, warm-up, generation, initialization, oracle, verification
  and whole-process times are separate from the steady sweeps.
- `summary.json` reports paired comparisons, rates, total work across
  timed sweeps and uncertainty for each cell in each run. A shared-host
  observation does not establish a release result on a dedicated machine.

## Additional comparisons

The four-way sample adds `--pre-policy PATH` to `measure.py`. This optional
compiler must select verified storage reuse in both modes. In the optimized
loop it calls `locate` on each attempt, while the candidate retains the
private updater as the call. The ordinary baseline must select neither.
The driver checks the actual call sequence in the linked code. For a
fully inlined retained loop, the trace checks the multiply operands
against every packed key and the decrements against the entire countdown.
Without an addressable update result, per-helper destination bytes are
unavailable. Total dynamic reads and writes still include everything.

The original three-way schedule uses seeds 501319 for the pilot, 501823
for the main run and 502549 for a retest. A separate generator seeded with
951941 plus each phase seed inserts the pre-policy compiler (`P` in
the compiler sample file) at a random position from zero to three for each
comparison. The original inputs and relative order are unchanged. The
common sweep count covers all participants and either Ebi time comparison
at or above 1.05 triggers the independent retest. The optional timing
column is empty for three-way experiments.

[The helper study](diagnose.py) compares the verified optimized Ebi object
with the original C++ kernel and two isolated C++ changes. One variant
keeps only the lookup out of line and consumes its return registers.
The other writes the lookup result through a pointer. The update is
inlined into both callers. The driver records the exact C++ source
diffs and checks the executed calls, returned fields and results.
It uses seven batch cases, five excluded calibration sweeps, one
warm-up per process and 31 randomized four-way rounds. Its independent
seeds are 700417 and 700819. This experiment has its own [raw observations](diagnostic.csv).
Columns `E`, `C`, `R` and `P` are total measured nanoseconds for the Ebi,
default C++, register and pointer variants. Here `P` refers to a C++
experiment, separate from the extra Ebi compiler in `pairs.csv`.

```sh
python3 -B benchmarks/native/record_reuse/diagnose.py \
  --base build/reuse-observations --output build/reuse-diagnostic --cpu 15
python3 -B benchmarks/native/record_reuse/diagnose.py \
  --rescore benchmarks/native/record_reuse/diagnostic.csv
```

A new run uses the Ebi object from the supplied comparison. The recorded
helper study used the candidate immediately before the private updater
policy changed. See the report for its identity and the later integrated
measurement.
