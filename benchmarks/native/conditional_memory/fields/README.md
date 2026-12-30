# Ordered reads and field joins

[Returning two versions](../../record_reuse/reuse.ebi.in) took about **29% less
time** than the previous marked Ebi build on the primary eight-update input.
The hot loop now selects previously computed values. The first update reads
only the chosen fields. On an unrelated slice workload, grouping rows by the
same Boolean made conversion **14–17% slower**. Mark a decision only after
checking representative input orders.

## What changed

**E** is the no-GC compiler at `7cfa316db68d85229c8d1296d2aee8d804e64467`.
**T** includes ordered reads and field joins. **C** is the same Clang 21
[C++ reference](../../record_reuse/reference.cpp) throughout. Both Ebi
compilers consume identical, explicitly marked sources. The table driver
[marks one actual argument](../compare.py) in `put/3` from
[`live.ebi`](../../../../tests/record_reuse/live.ebi).

```erlang
replace_group(T, ebi:unpredictable(Which =:= 1), Next)
```

All calls to that private parameter opt in. No signature, argument or ABI
changes. The original unmarked source still uses ordinary LLVM optimization.
The marker leaves the decision to opt in with the developer. The compiler
checks legality independently of profile weights and adds no cost threshold.

In this build the original helper is inlined into `remember/5`. LLVM peels one
iteration. Each side of its marked branch reads six words, in different
orders, to deliver old and updated values. T pairs reads by access order,
selects an address for each pair, and uses the actual incoming value for
each result field. The next iterations have six scalar PHIs. They can select
between already available values without extra loads. The
[contract](../../../../spec/11-runtime-interop.md#conditional-memory-access)
requires evidence for the decision through every observed copy. Failed
updates still publish nothing. Success returns the penultimate and final
table in that order.

Here `batch` denotes optimized, separately compiled objects. The timing host
calls `previous/4` once per row in `batch/retained`. Each call has eight
random hits drawn from eight occupied keys across both groups. It is distinct
from `batch/4`, which returns only the latest version. The other sample
modules are compiled separately and linked into the host. Compiling those
modules together in one Ebi invocation changes the existing record-reuse
prerequisites, including the single-module check. The six-module control
did not expose this table shape. Neither did `-O2` with its loop-carried
storage, nor `-O3 --no-inline` with separate helpers. The mixed-width
[`tracks.ebi`](../../../../tests/conditional_memory/tracks.ebi) read group
converted at both optimization levels with or without inlining.

## Paired timings

The primary run covers 38 workloads with 31 randomized groups of 4,096
rows each. The host initializes input, checks every result and restores
input order outside the clock. Each timed sweep includes the calls and
writing the results. For every group, divide the sum of T's timed sweeps
by the corresponding E or C total. Report the median of those 31 ratios.
The 10th and 22nd ordered ratios give conservative 95% intervals. Separate
medians of absolute times need not divide to the paired ratio. Smaller
ratios are faster. No primary median T/E reached the predeclared 1.05
repeat threshold. Independent repeats below include the slow controls.

| Retained experiment | T/E or indicated change vs E | Independent repeat | Change vs C, first and repeat |
|---|---|---|---|
| Primary T | 0.707 [0.681, 0.743] | — | 0.759 [0.710, 0.771] |
| First group of reads only | 0.944 [0.933, 0.953] | 0.939 [0.933, 0.953] | 1.013, 1.015 |
| Loop PHIs only | 0.754 [0.748, 0.767] | 0.755 [0.749, 0.765] | 0.817, 0.817 |
| Both | 0.709 [0.706, 0.716] | 0.712 [0.704, 0.719] | 0.761, 0.765 |

The last three rows are diagnostics on copies of the optimized IR. The
unaltered control reproduced E's object. Applying both changes reproduced
T's object byte for byte, including the linked timing, trace and probe
images. There are no compiler options for the partial variants. Most of
the saving came from the repeated decision, with a further improvement
when the first update used selected addresses.

In the separate one-update `boundary/retained` control, E and T with
`--no-inline` produced byte-identical objects and timing hosts.
T/E was 1.005 [0.923, 1.069]. T/C was 1.564 [1.537, 1.647] against
the C++ build with `REUSE_NO_INLINE`. The eight-update saving requires
the inlined shape above and does not extend to this control.

### Linked paths and processor counters

| Per attempted update, primary retained | E | T | C |
|---|---:|---:|---:|
| Time in ns, median | 19.42 | 15.06 | 20.54 |
| Cycles | 32.86 | 23.10 | 30.21 |
| Instructions | 108.82 | 112.88 | 95.13 |
| Branches | 8.44 | 6.25 | 9.75 |
| Branch misses | 0.48757 | 0.00020 | 0.00018 |
| Whole table object `.text`, bytes | 2,269 | 2,301 | 840 |

The counter host runs five separate measured sweeps. Counters include
loop and call costs. On this processor the gain coincided with fewer
branch misses despite extra instructions. The E and T `remember` bodies
grew from 1,508 to 1,545 bytes at the same entry address. A separate
[linked trace](../../record_reuse/costs.py) of the whole call on row 0,
seed 2882, observed 860 → 892 instructions and 816 → 874 bytes read,
788 → 820 bytes written including stack traffic. Both read 88 bytes
from the input across all reads and published exactly 96 bytes. These
are byte counts over one trace, distinct from the processor counters.

### Unrelated placement effects

The later private updater moved by 32 bytes without a change to its body.
A diagnostic placed it before `remember` in both IR copies and checked
the resulting linked addresses and instructions. EQ and TQ denote those
two layout controls. Each pair below gives two independent rounds. Input
ordering and the C++ reference stay the same.

| Workload | Normal T/E | Matched positions TQ/EQ | Normal T/C |
|---|---|---|---|
| Retained | 0.706, 0.712 | 0.710, 0.714 | 0.761, 0.764 |
| Overwrite | 0.980, 0.986 | 1.001, 1.002 | 1.001, 0.992 |
| Mixed | 1.025, 1.023 | 1.002, 1.006 | 1.016, 1.014 |
| Cross-group hit | 1.026, 1.034 | 1.001, 0.998 | 1.049, 1.050 |
| Last update fails | 0.988, 0.987 | 0.991, 0.989 | 1.012, 1.016 |
| First update fails | 1.036, 1.033 | 0.999, 1.011 | 1.048, 1.053 |
| Zero count | 1.003, 1.008 | 0.988, 1.001 | 0.806, 0.801 |

For example, the overwrite trace kept 699 instructions and the same
720 bytes read and 584 written. The normal T/C intervals were
[0.984, 1.011] and [0.986, 1.008]. The layout control attributes no
general overwrite speedup to this change. Results for nearby functions
can move in either direction without changes in their code.

## Predictable and unpredictable inputs

The [supplemental driver](driver.cpp) permutes complete rows without
changing their contents. The selected side is balanced in every case,
including the predictable ones. The placebo groups rows by independently
shuffled labels. The clock excludes permutations and verification.
The table uses `previous/4` throughout this experiment. Each successful
row first chooses a home group. All its keys hit that group, unlike the
independent group choices of the primary retained workload. The early
case fails on the first attempted update in a full table.

| T/E, initial and repeat | Random | Grouped | Alternating | Placebo |
|---|---|---|---|---|
| Table, one hit | 0.982, 0.982 | 1.060, 1.047 | 1.045, 1.038 | 0.994, 0.983 |
| Table, eight hits in one group | 0.961, 0.951 | 1.018, 1.012 | 1.006, 1.003 | 0.973, 0.947 |
| Table, first update fails | 1.056, 1.038 | 1.032, 1.046 | 1.040, 1.031 | 1.041, 1.045 |
| Slice, three reads | 0.756, 0.752 | 1.167, 1.146 | 1.147, 1.177 | 0.732, 0.746 |
| Slice, length guard fails | 1.003, 0.987 | 1.004, 0.991 | 0.988, 0.999 | 0.989, 0.984 |

For a single grouped table hit, T/E intervals were [1.040, 1.073] and
[1.040, 1.056]. T incurred about 199 instructions per attempt against
179 with E. With eight hits in one group, both grouped and alternating
intervals included parity. The random first-error intervals were
[1.024, 1.072] and [1.029, 1.059]. Both versions executed about 117
instructions per attempt on this input. The failure path skips the
conditional reads. Those timings cannot isolate the cost of a particular
instruction or demonstrate extra work before failure.

The `track/3` driver verifies every slice result against its inputs.
The function grew from 216 to 232 bytes at the same linked entry
address. Both versions check lengths first. In the successful path,
the optimized IR has three loads of 32, 16 and 32 bits in sequence.
The first and last results exchange their roles on one side.

| Slice, per row | Instructions E → T | Branch misses E → T | T/E intervals, initial and repeat |
|---|---:|---:|---|
| Random | 70.56 → 79.06 | 0.3115 → 0.0011 | [0.733, 0.784], [0.736, 0.764] |
| Grouped | 70.56 → 79.06 | 0.0017 → 0.0011 | [1.133, 1.220], [1.128, 1.180] |
| Alternating | 70.56 → 79.06 | 0.0012 → 0.0012 | [1.125, 1.187], [1.124, 1.196] |

For predictable rows the extra address and result selections bought
little or no reduction in misses. Mislabeling such a test can cost time.
Using a profile does not revoke the opt-in. Counters, extra blocks or
copies whose provenance is unclear can still leave real branches in place.

## Build cost and reproduction

Wall times include a complete compiler invocation and output verification
in the compiler. The harness checks each emitted object separately.
For the 31 paired primary builds of marked `reuse.ebi`, E and T medians
were 112.16 and 112.20 ms with inlining (T/E 0.999), 90.12 and 90.00 ms
with `--no-inline` (1.005). A separate series interleaved the same sources
with and without the marker. It measured the following times.

| Single input, `-O3` | E ms | T ms | T/E and interval |
|---|---:|---:|---|
| Unmarked table | 110.87 | 110.76 | 1.001 [0.992, 1.008] |
| Marked table | 110.51 | 110.58 | 1.000 [0.991, 1.007] |
| Unmarked slices | 20.47 | 20.41 | 0.994 [0.980, 1.012] |
| Marked slices | 29.50 | 29.96 | 1.014 [1.005, 1.025] |

The final compiler took 1.4% longer on marked slices in this run. We
measured builds on CPU 14 after checking that the final compiler reproduced
all 12 measured Ebi executables byte for byte. Compare versions within
each row. Both compilers already replay marked
artifacts at publication. For these two unmarked files their outputs
matched byte for byte, including the object and LLVM snapshots.

Build both no-GC compilers with the same LLVM toolchain. Set `E` and
`T` to their executable paths, `CPU` to an available logical processor
with a quiet sibling, and choose unused output directories. The baseline
commit argument records provenance. It neither checks out a revision
nor establishes the compiler's identity. Verify the compiler digests
and use the same source and host for both roles.

```sh
study=benchmarks/native/conditional_memory
python3 -B "$study/shared/prepare.py" --baseline "$E" --ebi "$T" \
    --baseline-commit 7cfa316db68d85229c8d1296d2aee8d804e64467 --output build/fields
python3 -B "$study/time_pairs.py" build/fields --cpu "$CPU" --counters --builds
python3 -B "$study/fields/paired.py" --primary build/fields \
    --output build/fields-order --cpu "$CPU" --counters
"$T" build build/fields/reuse.ebi -O3 --emit-llvm --opt-report \
    --allocation-report -o build/fields-ir
```

The last line produces the marked table snapshots used to inspect
`remember`. [The original table](../../record_reuse/reuse.ebi.in) is a
template. Use the generated source in the example command. The timing
and processor measurements ran separately on a shared Linux x86-64
i7-11700T with LLVM and Clang 21.1.8. The primary timing used CPU 15,
with 4.23% busy time on its sibling. The two order studies used CPU 6
with 0.24% and 0.16% sibling activity. CPU frequency and other host
activity varied. These estimates apply to the observed builds and inputs.

- [Elapsed observations](elapsed.csv.gz) contain paired sums in ns in
  `order` sequence, with the seed and input and result hashes. Divide
  each sum by `sweeps * units` for time per attempt, or per row when
  no attempts execute. `primary` covers all 38 cells. `trial` holds the
  two partial conversions and their controls. `equal-batch` includes
  both layouts. `ordered` covers the two input-order trials.
  `matched` controls the placement of separately compiled nearby helpers.
- [Event counts](events.csv.gz) are totals over five sweeps, keyed by
  series, cell, round and role of the initial trial. Divide by five times
  the associated unit count. Enabled and running times in ns agree.
- [Build observations](builds.csv.gz) give wall time in ns for every role
  and paired sample. `single-plain` and `single-marked` are the separate
  build series.

Recompute paired estimates with Python from the repository root.

```sh
python3 - <<'PY'
import collections, csv, gzip
groups = collections.defaultdict(list)
with gzip.open('benchmarks/native/conditional_memory/fields/elapsed.csv.gz', 'rt') as f:
    for row in csv.DictReader(f):
        ns = dict(zip(row['order'].split(), map(int, row['elapsed_ns'].split())))
        for num, den in [('T', 'E'), ('T', 'C'), ('TQ', 'EQ'), ('peel', 'E'), ('body', 'E')]:
            if num in ns and den in ns:
                groups[row['series'], row['phase'], row['cell'], num, den].append(ns[num] / ns[den])
for key, pairs in sorted(groups.items()):
    assert len(pairs) == 31
    pairs.sort()
    print(*key, pairs[15], pairs[9], pairs[21])
PY
```
