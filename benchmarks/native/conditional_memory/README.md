# Choosing an address on a Boolean condition

The [source marker](../../../spec/10-library.md#unpredictable) lets a developer opt
into matching a pair of conditional memory accesses. This comparison includes
unmarked inputs, explicitly selected accesses and independent C++ implementations.
[Results](results.md) include the cost of choosing poorly on predictable inputs.
The [shared offset follow-up](shared/README.md) compares two explicitly marked
versions and tracks both the table update and the effect on neighboring code.
The [dependency study](schedule/README.md) measures how retaining one
Boolean projection affects register use, code placement and the time
remaining on the overwrite path.
[Ordered reads and joins](fields/README.md) measures the cost of retaining
two table versions and choosing several fields from slices.

## Reproduce

Build LLVM 21.1 and the compiler's Release `no-gc` preset as described in the
[native guide](../README.md). Use the same versions and target configuration
for both compiler revisions. Run the following commands in the repository root.
The smoke test does all its work in a fresh temporary directory and takes no
performance samples.

```sh
ctest --test-dir build/no-gc --output-on-failure \
    -R '^(conditional_access|llvm_conditional_memory|conditional_memory_measurement)$'
```

To build the unmarked control, use a clean source tree at
`be2f98b4863a245b4d28b1c1f821a16a0657e727` and its own `no-gc` build.
Supply absolute compiler paths and a fresh output directory.

```sh
python3 -B benchmarks/native/conditional_memory/compare.py \
    --ebi build/no-gc/ebi --baseline /path/to/be2f98b/build/no-gc/ebi \
    --cxx clang++-21 --objdump llvm-objdump-21 --output build/access-pairs

python3 -B benchmarks/native/conditional_memory/time_pairs.py build/access-pairs \
    --cpu 6 --counters --builds
```

Choose an allowed CPU on a quiet physical core. The timing script pins its
process before starting the children. Omit `--counters` on a machine that
cannot provide four simultaneous, unprivileged user-space hardware events.
Counters must run for their entire enabled interval. Keep all inputs and
runners accessible to that account. Omit `--builds` to skip separate repeated
compiler invocations. The historical experiment also supplied a privately
built earlier-stage compiler using the benchmark driver's `--alternative`
option. The installed compiler has only one selection strategy.

## Inputs and checks

- [The table](../record_reuse/README.md) uses the same checked record program,
  16-slot oracle, C++ implementation, host and trace as the previous study.
  The only source change is the marker on the existing second argument to
  `replace_group/3`. Both versions must pass storage reuse and publication
  checks. Each host call publishes a 48-byte table, two such tables for a
  retained result, or nothing on failure. The call-boundary build keeps
  helpers separate and normally attempts one update. The batch build
  normally attempts eight. Each first-miss workload requests eight attempts
  and fails on the first. A zero-count call checks just the ABI path.
- [A sample](../../../tests/conditional_memory/samples.ebi) selects one of
  two 32-bit channels after checking that five are present. A four-element
  control checks the bypass result. [A second read](../../../tests/conditional_memory/late.ebi)
  uses separate functions, making the load pair visible only after inlining.
  Both use the same frames and oracle.
- [A board](../../../tests/conditional_memory/press.ebi) updates three fields
  of one channel, retaining its identifier and the other channel. Check the
  16-, 32- and 64-bit results independently, ignoring only the two padding
  bytes. The two board modes use the same requests with normal inlining
  (`press`) and explicit helper calls (`call`).
- For every compiler, verify raw IR, external contracts, calls, object and
  linked code before timing. Both builds of each marked Ebi source must
  agree with the old compiler on unmarked IR and objects. A separate
  [linked test](../../../tests/llvm_conditional_memory.py) follows the
  selected addresses and widths, failures and public deliveries. The
  [marker tests](../../../tests/conditional_markers.py) also check public
  signatures and the complete unoptimized instruction stream, apart from
  the private authorization token.
- For each seed, reorder whole independent rows before the clock. Group by
  the eight home-group bits for a batch, or the one tested bit otherwise.
  The placebo groups by a shuffled copy of the signatures with the same
  histogram. The slice and board inputs contain exactly 2,048 true and
  2,048 false outcomes in every permutation, including a predictable
  alternating order. Restore row order and compare all answers and statuses
  with the original oracle. Check the unchanged input after every sweep.

## Measurement

Use Clang 21.1, baseline x86-64, `-O3`, separate compilation and no LTO.
[The shared harness](../record_reuse/measure.py) records every command.
The trace and timing hosts link the same kernel object. A distinct
[counting host](counters.hpp) links it for hardware measurements.
The counters enclose the timed loop and its two clock reads.

Each independently seeded group starts a fresh process for every role in
random order. Preparation, validation, the first call and one full warmup
are outside the measured intervals. Pilot runs use five sweeps of 4,096
rows. Choose one common number of sweeps per workload to target at least
5 ms at the fastest pilot median. Each of 31 timed groups contributes
one paired observation. Hardware counts use the same seeded control jobs
in a separate run with five sweeps per group. The optional compilation
measurement builds into a new directory per invocation and checks the
resulting object against the one used in the study.

Keep every observation. Use the median, unscaled median absolute deviation
and the 10th and 22nd ordered observations. The latter have about 97% nominal
coverage for the median under continuous independent sampling. A paired
time ratio of at least 1.05 against the old compiler, or between compiler
alternatives in either direction, triggers a new 31-group timing pass with
an independent seed. Keep the initial result alongside the retest. Treat
contention on shared machines as an additional source of uncertainty.

`verified.json` records inputs, tool versions, artifact checksums, commands,
linked observations and correctness runs. Each phase has a schedule and
compressed per-group records. `samples.csv.gz` contains group totals.
`results.json` has the paired summaries and environment. If requested,
`compiler-ns.json` has the raw build durations.

## Check the recorded comparison

The checked-in [group totals](samples.csv.gz) also contain a full repeat
on the shared machine and a separate hardware run for the 14 primary table
cases. The driver above collects the 24 ordering controls with `--counters`.
For the primary counter run, the study inserted `begin_perf()` and
`end_perf()` from [the same header](counters.hpp) immediately around
`measure(...)` in [the table host](../record_reuse/host.cpp) for each
non-warmup sweep. It checked both linked batch loops and kernel objects
against the timing builds. The two counter runs each used the original
seeds and orders with five measured sweeps per group. Do not mix their
elapsed times with the timing rounds.

To check the reported overwrite ratios directly from the archived groups,
run this from the repository root. Substitute another case or phase to see
the paired comparison for that input. The independent build measurements
are in [a separate CSV](builds.csv.gz).

```sh
python3 - <<'PY'
import csv, gzip
from statistics import median
with gzip.open('benchmarks/native/conditional_memory/samples.csv.gz', 'rt') as f:
    rows = [r for r in csv.DictReader(f)
            if r['phase'] == 'initial' and r['case'] == 'batch/overwrite']
pairs = []
for i in range(1, 32):
    group = {r['role']: r for r in rows if int(r['round']) == i}
    keys = ('seed', 'input_hash', 'answer_hash', 'sweeps', 'attempts', 'rows')
    assert len({tuple(r[k] for k in keys) for r in group.values()}) == 1
    ns = {role: int(row['elapsed_ns']) for role, row in group.items()}
    pairs.append({role: ns['candidate'] / ns[role] for role in ns})
for other in ('baseline', 'alternative', 'cpp'):
    ratios = sorted(p[other] for p in pairs)
    print(other, median(ratios), ratios[9], ratios[21])
PY
```
