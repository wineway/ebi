# Sharing conditional byte offsets

Both Ebi compilers build the **same marked source**. P is `c50f0ce`, N adds
checked positive and negative displacements, and C is the existing C++ reference.
The [earlier unmarked comparison](../results.md) answers a different question.

The second table probe can now use its control-byte index again for the
key read. On this machine the linked eight-update cross-group path saves
56 instructions and 32 bytes each of stack reads and writes. Its median
time falls by 0.9%. The mixed update benefits more, while failing on the
first update takes 1.8% longer. Nearby code can also slow down after relinking.

## Batch results

Each time is the median ns per attempted update, including the failed
attempt in a full table. Early failure stops at one. The zero-count row
uses ns per call. Ratios are medians of paired totals, with the 10th and
22nd ordered values out of 31. MAD is the unscaled deviation of N/P.

| Input | P | N | C | N/P [interval] | MAD | N/C [interval] |
| --- | ---: | ---: | ---: | --- | ---: | --- |
| Overwrite | 4.482 | 4.527 | 4.294 | 1.0115 [0.9965, 1.0180] | 0.0165 | 1.0598 [1.0388, 1.0676] |
| Mixed | 4.746 | 4.674 | 4.668 | 0.9827 [0.9704, 0.9938] | 0.0132 | 0.9967 [0.9886, 1.0101] |
| Cross-group | 5.880 | 5.820 | 5.386 | 0.9910 [0.9858, 0.9987] | 0.0080 | 1.0868 [1.0747, 1.0949] |
| Full | 4.655 | 4.642 | 4.267 | 1.0005 [0.9935, 1.0087] | 0.0098 | 1.0940 [1.0795, 1.0998] |
| Retain old table | 7.435 | 7.411 | 6.886 | 0.9998 [0.9893, 1.0130] | 0.0180 | 1.0725 [1.0617, 1.0856] |
| Early failure | 6.515 | 6.637 | 6.418 | 1.0182 [1.0026, 1.0333] | 0.0192 | 1.0421 [1.0247, 1.0485] |
| Zero count | 3.982 | 4.012 | 4.985 | 1.0087 [0.9770, 1.0269] | 0.0317 | 0.7975 [0.7881, 0.8123] |

The linked trace uses the first row at seed 2882 and counts from kernel
entry through return, including descendants, saves and spills. R/W counts
**bytes per call**. The hardware columns are separate 31-group medians
per attempt across all 4,096 rows, including the host loop and clock reads.

| Input | Trace instructions P → N | Trace R/W P → N | Hardware instructions P → N | Cycles P → N | Branch misses P → N |
| --- | ---: | ---: | ---: | ---: | ---: |
| Overwrite | 747 → 715 | 784/648 → 784/648 | 94.76 → 90.76 | 19.75 → 19.95 | 0.00017 → 0.00018 |
| Mixed | 787 → 747 | 816/712 → 816/712 | 99.96 → 94.91 | 21.08 → 20.53 | 0.01468 → 0.01477 |
| Cross-group | 963 → 907 | 880/680 → 848/648 | 122.48 → 115.29 | 26.15 → 25.57 | 0.04880 → 0.04700 |
| Full | 731 → 704 | 728/592 → 728/592 | 92.88 → 89.47 | 20.49 → 20.35 | 0.00844 → 0.00836 |
| Retain old table | 860 → 860 | 816/788 → 816/788 | 108.82 → 108.82 | 33.04 → 32.99 | 0.49512 → 0.49053 |
| Early failure | 115 → 116 | 168/144 → 168/144 | 127.04 → 127.73 | 28.04 → 28.47 | 0.06519 → 0.06479 |

The table object's `.text` shrinks from 2,334 to 2,277 bytes. C uses 840.
Every cross-group hit drops from 105 to 98 updater instructions. The
second control and key reads now use `[base + index]` and
`[base + index + 8]`. The extra key address choice and a 4-byte spill
and reload disappear. A first miss tests the groups but skips that key
read on the traced path. Setting up the index replaces one `lea` with
a `mov` and an extra zeroing `xor`. No additional bytes are touched.

On overwrite, sharing removes two address calculations, a test and a
conditional move per hit. The final value still depends on the matching
lane and its masked update. The measurements do not isolate the reason
for the residual time difference. Ebi retains the old version through
a separate path with no applicable conversion. The table objects and
linked hosts with `--no-inline` were byte-identical for P and N.

## Diagnostics and regressions

The [first experiment](positive.csv.gz) could only add displacements.
It slowed mixed updates to 1.0275× P [1.0087, 1.0532]. When the selected
value comes first, N can address the two preceding fields by subtracting
16 and 8 bytes. The mixed trace falls from 759 instructions for that
earlier design (A) to 747 for N. In [two four-way comparisons](diagnostic.csv.gz)
N/A on mixed updates was 0.949 and 0.956. Only N ships.

| N/P, separate paired runs | First [interval] | Second [interval] |
| --- | --- | --- |
| Mixed | 0.9789 [0.9666, 0.9839] | 0.9819 [0.9634, 0.9906] |
| Cross-group | 0.9955 [0.9821, 1.0016] | 0.9929 [0.9894, 0.9973] |
| Overwrite | 1.0051 [0.9984, 1.0192] | 1.0087 [1.0004, 1.0208] |
| Early failure | 1.0192 [1.0004, 1.0437] | 1.0281 [1.0154, 1.0343] |

Slower first failures recurred in both runs. The primary overwrite
interval includes parity. A separately linked ordering host measured
1.029× for random overwrites, 1.041× for grouped and 1.035× for shuffled
groups. Its different call site precludes attributing these changes to
the instruction count alone.

All seven cases reaching the 1.05 retest threshold used unchanged reader
objects. Moving the table's shorter machine code moved the reader and
wrapper entry points by 48 bytes. The table below gives normal-link N/P
and the independent retest. The last column is a separate [layout control](layout.csv.gz).
Linking `reuse.o` last held the actual instructions and addresses of the
ordinary functions and their wrappers fixed between P and N.

| Input | Original | Retest | Fixed positions, two runs |
| --- | ---: | ---: | ---: |
| Sample random | 1.0960 | 1.1112 | 1.0015, 0.9930 |
| Sample grouped | 1.0875 | 1.0721 | 0.9951, 0.9940 |
| Sample alternating | 1.0883 | 1.0973 | 1.0015, 1.0031 |
| Sample shuffled groups | 1.0951 | 1.1102 | 1.0053, 1.0013 |
| Inlined read random | 1.0586 | 1.0428 | 1.0132, 1.0044 |
| Inlined read grouped | 1.0574 | 1.0602 | 1.0077, 0.9987 |
| Inlined read shuffled groups | 1.0578 | 1.0479 | 1.0009, 0.9953 |

This implicates code placement in the observed regressions. It does not
predict a specific alignment on other links. The non-table board update
was near parity for random and predictable inputs. Its explicit helper
uses one selected channel index for three field widths in the final IR.
LLVM already achieved the same machine code on this target.

## Reproduce and check

Use the [same host, inputs and checks](../README.md#inputs-and-checks)
with two Release `no-gc` compilers, LLVM and Clang 21.1.8, x86-64, `-O3`,
separate objects and no LTO. Supply a fresh output directory. The
[preparation script](prepare.py) also checks signature and pre-optimization
IR identity for the marked sources, and byte equality of the C++ controls.

The optional `--baseline-commit` labels the baseline with a full lowercase
Git object ID. It defaults to the original `c50f0ce` revision. The driver
uses the binaries supplied on the command line and records their hashes.
Verify the source revision and compiler build separately before pairing.

```sh
python3 -B benchmarks/native/conditional_memory/shared/prepare.py \
    --baseline /path/to/c50f0ce/build/no-gc/ebi --ebi build/no-gc/ebi \
    --output build/shared-offsets
python3 -B benchmarks/native/conditional_memory/time_pairs.py build/shared-offsets \
    --cpu 11 --counters
```

The shared i7-11700T host used CPU 11 after a ten-second idle check.
Sibling 3 was idle during primary timing. The two diagnostics used CPU 3
on the same core. Frequency was not fixed. These are shared-host
observations. For each seed, separate processes ran in randomized order
on the same input, outside preparation and validation. Each group used
the same number of sweeps for every compiler. The 38 initial cases and
seven retests used the [existing protocol](../README.md#measurement).
The separate [counter run](../README.md#check-the-recorded-comparison)
used five sweeps. No group was dropped.

The [paired totals](pairs.csv.gz) cover the table batch, two direct-call
controls, ordered overwrites, ordinary readers and board, and every
retest. Each row records the seed, input and result hashes, run order,
sweeps, units per sweep and total elapsed nanoseconds. Lowercase p and n
denote the alternate link in the layout control. The [hardware totals](events.csv.gz)
use the same batch seeds. Divide counts by `units * sweeps`.

```sh
python3 - <<'PY'
import csv, gzip, statistics
with gzip.open("benchmarks/native/conditional_memory/shared/pairs.csv.gz", "rt") as f:
    rows = [r for r in csv.DictReader(f) if r["case"] == "batch/cross"]
assert len(rows) == 31
ratios = sorted(int(r["N_ns"]) / int(r["P_ns"]) for r in rows)
print(ratios[15], ratios[9], ratios[21])
print(statistics.median(abs(x - ratios[15]) for x in ratios))
PY
```

The measured batch object SHA-256 prefixes are `6fd40642d5c8` for P,
`748fff29da3a` for N and `74c47bb0e7c9` for C. The addition-only
experiment used `785257de686c`. These identify this run on this toolchain.

Both diagnostics reused the primary sweep counts and the initial and
retest schedules. The table jobs shuffled P, A, C, N within each group.
The reader jobs shuffled P, N, p, n. The shuffle used Python
`Random(403117 + phase_seed).sample(roles, k=4)` in schedule order over
the six table cases and twelve reader cases, with phase seeds 501823
and 502549. The fixed-position control linked `shared.o samples.o late.o
press.o order.o reuse.o` with `-fno-lto -no-pie -Wl,-z,now`. Disassembly
confirmed identical reader and wrapper addresses and instructions within
each fixed-position pair.
