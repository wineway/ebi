# Shortening a Boolean dependency in a conditional address

On random overwrites the new compiler saved two executed instructions
and eight bytes each of stack reads and writes per update on this host.
In two dedicated runs it cut elapsed time by 2.7%. The C++ updater still
led by about 3%. Code placement affects these small differences.

**E** is Ebi at `f512220`, with [shared offsets](../shared/README.md).
**T** adds the [checked integer identity](../../../../spec/11-runtime-interop.md#conditional-memory-access).
Both compile the same explicitly marked inputs. **C** uses the unchanged
[C++ reference](../../record_reuse/reference.cpp). For earlier measurements
against unmarked Ebi see the [original comparison](../results.md).

## Where the time goes

A failed first probe can require a second group. An integer choice on
that path needs two opposite bits derived from one hash. Keeping both
available extended a live range even on a first-probe hit. At a verified
address decision, if both inputs are defined complementary bits, the
compiler can retain the later projection and XOR it with zero or one.
The operation stays where the original choice was. There is no new
permission to convert a branch or evaluate either operand earlier.

On the traced hit, E and T execute the same updater instructions except
for E's `push rbp` and `pop rbp`. T and C each save five registers.
The Ebi updater shrank from 453 to 445 bytes and the object text from
2,277 to 2,269 bytes. Applying the same change to the initial IR
experiment reproduced T's linked images byte for byte.

Both updaters multiply the byte key by the same hash constant. T uses
an arithmetic sign shift and mask for the first control-word address.
C uses a test and conditional move. T extracts the group bit early,
sets the tag bit, narrows, then broadcasts the byte. C masks the tag,
broadcasts and adds the high bits. Both test control matches before the
candidate key word, take the lowest matching lane and merge one byte.
For the value word, T selects 16 or 40 and C selects 0 or 24 with a
16-byte memory displacement. C's caller supplies a zero-extended key.
These are remaining differences, with no measured split of their costs.

On the observed hit path without the return, LLVM 21's Rocket Lake
model gives E/T/C reciprocal throughput of 15.3/14.5/14.3 cycles per
block including saves. Excluding saves it gives 10.8/10.8/10.3, with
single-iteration timelines of 35/35/34 cycles. This straight-line model
does not predict real branch, cache or call behavior.

## Paired measurements

The dedicated `product` series exercised all seven original
[workloads](../../record_reuse/README.md#what-each-call-does) on both
timing seeds. The table shows the first run's medians in ns per attempted
update, including the failing attempt, or per call for zero count.
Intervals use ranks 10 and 22 out of 31 ratios of paired totals.
The last two columns give independent repeat medians.

| Input | E | T | C | T/E [interval] | T/C [interval] | Repeat T/E | Repeat T/C |
| --- | ---: | ---: | ---: | --- | --- | ---: | ---: |
| Overwrite | 4.591 | 4.454 | 4.291 | 0.9725 [0.9569, 0.9982] | 1.0354 [1.0139, 1.0540] | 0.9727 | 1.0316 |
| Mixed | 4.725 | 4.653 | 4.693 | 0.9867 [0.9691, 1.0092] | 0.9947 [0.9706, 1.0176] | 0.9931 | 0.9923 |
| Cross-group | 5.902 | 5.587 | 5.368 | 0.9434 [0.9129, 0.9725] | 1.0327 [1.0057, 1.0522] | 0.9471 | 1.0250 |
| Full | 4.764 | 4.500 | 4.312 | 0.9422 [0.9299, 0.9618] | 1.0353 [1.0169, 1.0570] | 0.9445 | 1.0262 |
| Retain old table | 7.443 | 7.422 | 6.903 | 0.9959 [0.9814, 1.0088] | 1.0734 [1.0528, 1.0970] | 0.9895 | 1.0744 |
| Early failure | 6.703 | 6.546 | 6.404 | 0.9722 [0.9572, 0.9782] | 1.0148 [1.0001, 1.0345] | 0.9644 | 0.9926 |
| Zero count | 4.031 | 3.982 | 5.027 | 0.9858 [0.9617, 1.0101] | 0.7816 [0.7735, 0.8047] | 1.0105 | 0.8057 |

On overwrite E/C was 1.0665 and 1.0611. The repeat intervals
were [0.9598, 0.9936] for T/E and [1.0221, 1.0435] for T/C.
The separate `primary` run used the common 38-case pilot on the same
batch binaries. No T/E median reached the 1.05 rerun threshold.

| Primary batch input | E | T | C | T/E [interval] | T/C [interval] |
| --- | ---: | ---: | ---: | --- | --- |
| Overwrite | 4.536 | 4.443 | 4.290 | 0.9856 [0.9638, 0.9989] | 1.0414 [1.0221, 1.0556] |
| Mixed | 4.708 | 4.642 | 4.740 | 0.9958 [0.9712, 1.0107] | 0.9786 [0.9638, 1.0039] |
| Cross-group | 5.889 | 5.556 | 5.393 | 0.9432 [0.9299, 0.9579] | 1.0175 [1.0102, 1.0399] |
| Full | 4.646 | 4.453 | 4.343 | 0.9625 [0.9437, 0.9741] | 1.0391 [1.0095, 1.0597] |
| Retain old table | 7.388 | 7.417 | 6.899 | 1.0061 [0.9914, 1.0252] | 1.0677 [1.0510, 1.0867] |

The `--no-inline` boundary objects were identical, with overwrite
T/E 1.0022 [0.9800, 1.0248]. That single-call result uses a different
workload from the eight-update batch.

The linked trace covers one whole kernel call at row zero of seed 2882,
including descendants and stack traffic. R/W counts bytes. Hardware
medians per attempt include the host loop and clock reads across 4,096
rows. The two measurements therefore have different boundaries.

| Input | Trace instructions E → T | Trace R/W E → T | Cycles E / T / C | Hardware instructions E / T / C |
| --- | ---: | --- | --- | --- |
| Overwrite | 715 → 699 | 784/648 → 720/584 | 20.05 / 19.24 / 18.78 | 90.76 / 88.76 / 87.63 |
| Mixed | 747 → 731 | 816/712 → 752/648 | 20.56 / 20.12 / 20.27 | 94.91 / 92.91 / 92.28 |
| Cross-group | 907 → 875 | 848/648 → 784/584 | 25.62 / 24.09 / 23.61 | 115.29 / 111.29 / 110.16 |
| Full | 704 → 686 | 728/592 → 664/528 | 20.40 / 19.24 / 18.84 | 89.47 / 87.22 / 86.34 |
| Retain old table | 860 → 860 | 816/788 → 816/788 | 32.94 / 32.90 / 30.19 | 108.82 / 108.82 / 95.13 |
| Early failure | 116 → 112 | 168/144 → 160/136 | 28.48 / 27.41 / 27.19 | 127.73 / 123.73 / 123.73 |

Overwrite had 9.75 hardware branches and fewer than 0.0002 misses per
attempt in all three builds. The independent old-table result still
takes its separate path with about 0.49 misses per attempt in E and T.
It does not use this updater.

## Attribution and controls

These controls used private copies with the same input and result checks.
The compiler contains no placement, instruction or benchmark overrides.

* `transfer` held the outer loop fixed and substituted an updater at each
  original code location (`f` for E, `n` for C). The two letters identify
  caller and updater. Z is E's caller with both byte arguments explicitly
  zero-extended for either callee. ZEf/ZCf was 1.0623 and 1.0583.
  CEf/CCf was 1.0668 and 1.0615. With the updater fixed, ZEf/CEf was
  0.9953 and 0.9999. The second location agreed. This places most of the
  original difference in the updater and its interaction with the caller.
* `refine` restored the extra save and restore around T (S). With identical
  entry addresses T/S was 0.9801 and 0.9753. Moving S one byte earlier
  (SP) aligned the body instructions. T/SP was then 0.9998 [0.9884, 1.0087]
  and 0.9968 [0.9839, 1.0017]. Moving T one byte later (TP) against S
  also gave intervals containing parity. Removing the pair alone cannot
  explain the entire speedup.
* `positions` copied unchanged updater bytes to each 16-byte phase of a
  64-byte region. Only the call displacement changed in the caller.
  Summing the four times per group before taking the ratio gave overwrite
  T/E 0.9753 [0.9645, 0.9820] and 0.9759 [0.9685, 0.9790]. At +48 alone,
  T/E was 1.0014 and 0.9975. Neither interval excludes parity.
* `forms` retained the earlier bit (`present`) or later bit (`inverted`,
  the released representation). The earlier bit gave mixed `present/E` of 1.0162
  and 1.0090. The other trials delayed that earlier projection
  (`xor+early`) or scaled it for the first address (`xor+scale`). In
  `refine`, delaying T's sign extraction within its block until the first
  comparison (`late`) made mixed updates 2.56% and 2.14% slower. Neither
  moving it before the first address (`before`) nor to the terminator
  (`end`) established a general improvement.

## Non-table and build checks

The [stereo slice reader](../../../../tests/conditional_memory/stereo.ebi)
selects the second or fifth sample. Its caller bytes and entry addresses
match across builds. With a fixed high bit and randomized channel order,
T/E was 0.9637 [0.9448, 0.9936] and 0.9485 [0.9344, 0.9841].
Grouped input gave 0.9664 [0.9449, 1.0003] and 0.9620 [0.9347, 0.9767].
Hardware instructions fell from 73.06 to 72.06 per call. The `phase`
control varies the high bit independently. The `bypass` mode skips the
changed fallback but also ran faster, so control flow and layout inside
the reader still matter.

The `matched` series checks unchanged neighboring objects. In the usual
link order, shrinking the updater shifted their entry addresses by 16
bytes. The random sample control gave T/E 0.9325 and 0.9195. Placing
the unchanged objects and callers first held their addresses fixed and
gave TQ/EQ 1.0128 and 1.0011. This apparent improvement disappears at
matched addresses.

The [build records](builds.csv.gz) pair 31 complete compiler invocations
per input, including validation, in fresh directories. The marked batch
took 96.78 ms for E and 96.60 ms for T, T/E 0.9974 [0.9879, 1.0129].
All eight build intervals included parity. The two forms produce identical
checked signatures and pre-optimization LLVM input.

## Reproduce and audit

Use two Release `no-gc` compilers and the [same measurement protocol](../README.md#measurement).
The label identifies the supplied baseline. Verify its revision and
binary separately. Use fresh destinations and a quiet physical core.

```sh
study=benchmarks/native/conditional_memory
python3 -B "$study/shared/prepare.py" --baseline "$E" --ebi "$T" \
    --baseline-commit f51222048d560f8c822e4a47564474869a0132c4 --output build/address-study
python3 -B "$study/time_pairs.py" build/address-study --cpu 7 --counters --builds
python3 -B "$study/schedule/stereo.py" --baseline "$E" --ebi "$T" \
    --output build/stereo-study --cpu 10 --counters
```

This shared i7-11700T host ran LLVM and Clang 21.1.8, Linux x86-64,
`-O3` and separate objects without LTO. The `product` series used the
previous pilot lengths, paired both seeds independently and shuffled
roles with seed offset 760837. The `primary` series used fresh pilot
lengths. CPU 10's sibling was 0.11% busy during each product timing run.
CPU 7's sibling was 0.08% busy during primary timing but occupied during
a later counter run. The separate product counters below use CPU 10.
No rounds were removed. Frequency and activity elsewhere on the machine
were uncontrolled.

[Elapsed totals](elapsed.csv.gz) store one row per randomized group.
Read `order` and `elapsed_ns` as matching space-separated lists. Divide
by `sweeps * units` for ns per attempt or call. The separate synchronized
[hardware totals](events.csv.gz) cover product and stereo. Join on
series, cell and round of the initial phase and divide by `5 * units`.
Each phase uses 31 independently seeded groups. The interval has about
97% nominal coverage under independent sampling. It cannot account for
systematic host effects.

```sh
python3 - <<'PY'
import csv, gzip, statistics
source = "benchmarks/native/conditional_memory/schedule/elapsed.csv.gz"
with gzip.open(source, "rt") as f:
    rows = [r for r in csv.DictReader(f) if (r["series"], r["cell"], r["phase"])
            == ("product", "batch/overwrite", "initial")]
pairs = [dict(zip(r["order"].split(), map(int, r["elapsed_ns"].split()))) for r in rows]
assert len(pairs) == 31
ratios = sorted(r["T"] / r["E"] for r in pairs)
print(ratios[15], ratios[9], ratios[21], statistics.median(abs(v - ratios[15]) for v in ratios))
PY
```
