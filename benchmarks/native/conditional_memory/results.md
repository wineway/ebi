# Conditional address selection on one shared host

**Ebi uses C, the post-optimization pass.** B ran before LLVM's default
pipeline. Both use the developer's [explicit opt-in](../../../spec/10-library.md#unpredictable)
and require a stable checked decision, valid addresses and identical effects.
Neither changes the call ABI. Unmarked sources on both compilers reproduced
the old compiler's original IR, optimized IR and objects for all four modules
with both inlining settings. The two marked builds started from the same IR.

- **Eight table updates.** B and C produced identical objects with inlining.
  On random overwrites C took 0.694 times the old time and 1.059 times
  the C++ time. Branch misses fell from 0.562 to 0.0004 per attempted update.
  Grouping rows by their eight decisions reduced the gain. Shuffling the
  labels before grouping restored it.
- **Ordinary reads.** The two calls in [late](../../../tests/conditional_memory/late.ebi)
  become a load pair only after inlining. C reduced the initial median
  time ratio to 0.787 against the old compiler. B was at 1.021. C also
  matched the simplified guard and `if` cases in the [marker tests](../../../tests/conditional_memory/markers.ebi).
- **A wrong prediction by the developer.** The [sample](../../../tests/conditional_memory/samples.ebi)
  had exactly half true inputs in each order. C helped on shuffled data
  but cost about 4% on grouped and alternating inputs. B cost 11–12% on
  those predictable inputs in the initial run. Both strategies added
  addressing instructions where there were few misses to remove. No
  profile-based override was used.
- **A limitation of C.** With `--no-inline`, B merged the private writer's
  two nested success trees before simplification. C retained the original
  object and lost that advantage. The C/B overwrite ratio was 1.077, then
  1.061 on retest. In the [board](../../../tests/conditional_memory/press.ebi)
  test, selecting the three store addresses still leaves an unmarked
  channel read. Removing the write branch did not remove the main source
  of misses. A mark never promises branch-free machine code.

B selected an original guarded index or carried the correct address through
each successful predecessor. Clang 21.1.8 also moved from a pointer PHI
to a pointer select in SimplifyCFG, then to offsets 0 and 24 in InstCombine
for the C++ table writer. That example describes one shape. C also sees
pairs that do not exist until after inlining. C requires 390 fewer net
lines of implementation across the five differing backend files, including
379 in the matcher and transformer. This removes B's separate proofs for
paired checks and nested status trees. The late-read coverage, predictable
controls and simpler implementation favored C. Only C ships.

## Reading the measurements

[Method and commands](README.md) · [Group totals](samples.csv.gz) · [Build observations](builds.csv.gz) · [Confirmation](confirmation.csv.gz)

O is unmarked Ebi at `be2f98b4863a245b4d28b1c1f821a16a0657e727`,
B is the experimental early pass, C is the selected late pass and C++
is the hand-written reference. The CSV roles are `baseline`, `alternative`,
`candidate` and `cpp` respectively. Each time ratio is the median of 31
within-group ratios. Parentheses give the unscaled median absolute
deviation. Brackets give the 10th and 22nd ordered ratios, about 97%
nominal coverage per comparison for independent continuous observations.

Linux x86-64, Intel i7-11700T, microcode 0x66, Clang and LLVM 21.1.8,
Python 3.14.4 and Release `no-gc`. The kernels used baseline x86-64
`-O3` and no LTO. In the original study, four ten-second surveys found no core with both
logical CPUs below 10% utilization. The last survey selected the
least busy pair. Those runs used CPU 6 with sibling 14 and
`intel_pstate` powersave at 800–4500 MHz. Sibling utilization during
initial timings, targeted retests and the independent full repeat was
93%, 67% and 32%. All samples were kept. Shared resources, frequency
and timing correlation limit precision. Dedicated-host release
performance remains unmeasured.

## Elapsed time

Initial times are ns per attempted table update, or per host call for
the zero-count ABI control and every non-table example. Rows with
`batch` normally make eight attempts and `boundary` one. Both early
failures request eight and stop on the first. The ordered table controls
use `overwrite` for the batch and `single` for the explicit calls.
`guard` takes the short-slice bypass. Ratios below one favor the numerator.

| Case | C ns | C++ ns | C/O | B/O | C/B | C/C++ | Full repeat C/O | Confirm C/O |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| batch/abi | 9.52 | 11.83 | 0.993 (0.024) [0.970, 1.009] | 0.998 | 0.990 | 0.798 | 1.006 | 1.006 |
| batch/cross | 16.80 | 15.51 | 0.934 (0.022) [0.925, 0.956] | 0.932 | 1.015 | 1.091 | 0.871 | 0.860 |
| batch/early | 18.05 | 17.44 | 0.987 (0.031) [0.962, 1.016] | 0.974 | 1.009 | 1.038 | 0.978 | 0.975 |
| batch/full | 13.21 | 12.19 | 0.760 (0.016) [0.746, 0.771] | 0.759 | 1.009 | 1.089 | 0.697 | 0.689 |
| batch/mixed | 13.95 | 13.34 | 0.824 (0.018) [0.806, 0.836] | 0.809 | 1.000 | 1.044 | 0.713 | 0.714 |
| batch/overwrite | 13.29 | 12.45 | 0.694 (0.014) [0.687, 0.708] | 0.690 | 1.010 | 1.059 | 0.622 | 0.612 |
| batch/retained | 19.70 | 14.52 | 1.012 (0.028) [0.997, 1.035] | 1.004 | 1.012 | 1.351 | 0.999 | 1.001 |
| boundary/abi | 9.65 | 11.79 | 1.006 (0.017) [0.996, 1.018] | 0.994 | 1.007 | 0.815 | 1.009 | 0.999 |
| boundary/cross | 74.19 | 55.52 | 0.997 (0.019) [0.976, 1.007] | 0.945 | 1.055 | 1.302 | 1.003 | 1.009 |
| boundary/early | 55.23 | 45.85 | 1.001 (0.017) [0.989, 1.008] | 0.990 | 1.008 | 1.196 | 0.985 | 0.995 |
| boundary/full | 54.06 | 45.41 | 0.987 (0.019) [0.969, 0.999] | 0.986 | 0.995 | 1.196 | 1.003 | 0.996 |
| boundary/mixed | 62.76 | 47.75 | 1.002 (0.013) [0.996, 1.015] | 0.946 | 1.056 | 1.312 | 1.000 | 1.003 |
| boundary/overwrite | 61.08 | 43.09 | 1.000 (0.013) [0.990, 1.024] | 0.934 | 1.077 | 1.406 | 1.001 | 0.992 |
| boundary/retained | 81.00 | 46.26 | 1.013 (0.020) [0.995, 1.030] | 1.014 | 0.996 | 1.726 | 0.992 | 0.996 |
| call/alternating | 24.35 | 22.63 | 1.011 (0.011) [1.002, 1.017] | 1.004 | 1.005 | 1.066 | 0.999 | 1.002 |
| call/grouped | 24.22 | 22.79 | 1.008 (0.019) [0.995, 1.021] | 0.995 | 1.007 | 1.064 | 0.991 | 1.016 |
| call/original | 27.18 | 23.14 | 1.027 (0.012) [1.019, 1.051] | 1.027 | 1.001 | 1.197 | 1.028 | 1.024 |
| call/placebo | 27.72 | 22.98 | 1.037 (0.016) [1.023, 1.048] | 1.033 | 1.003 | 1.197 | 1.034 | 1.032 |
| early/original | 18.56 | 17.26 | 0.990 (0.017) [0.976, 1.001] | 0.978 | 1.009 | 1.054 | 0.979 | 0.980 |
| guard/original | 5.31 | 5.11 | 0.856 (0.017) [0.847, 0.877] | 0.957 | 0.896 | 1.049 | 0.889 | 0.881 |
| late/alternating | 5.89 | 5.56 | 1.041 (0.017) [1.031, 1.058] | 1.032 | 1.022 | 1.037 | 1.026 | 1.036 |
| late/grouped | 5.85 | 5.51 | 1.049 (0.028) [1.031, 1.073] | 1.022 | 1.036 | 1.063 | 1.041 | 1.035 |
| late/original | 5.85 | 6.83 | 0.787 (0.018) [0.770, 0.804] | 1.021 | 0.766 | 0.852 | 0.649 | 0.613 |
| late/placebo | 5.86 | 7.19 | 0.769 (0.020) [0.745, 0.782] | 1.028 | 0.752 | 0.811 | 0.627 | 0.591 |
| overwrite/grouped | 13.03 | 11.91 | 0.918 (0.024) [0.896, 0.931] | 0.925 | 0.989 | 1.098 | 0.902 | 0.903 |
| overwrite/original | 13.24 | 12.22 | 0.686 (0.020) [0.669, 0.705] | 0.680 | 1.000 | 1.081 | 0.612 | 0.603 |
| overwrite/placebo | 13.14 | 11.98 | 0.691 (0.025) [0.673, 0.708] | 0.692 | 0.989 | 1.079 | 0.622 | 0.606 |
| press/alternating | 7.49 | 12.83 | 0.999 (0.016) [0.994, 1.014] | 1.011 | 0.993 | 0.584 | 0.990 | 1.003 |
| press/grouped | 7.43 | 12.89 | 1.003 (0.019) [0.990, 1.021] | 1.000 | 1.006 | 0.582 | 0.990 | 0.998 |
| press/original | 8.46 | 13.06 | 0.995 (0.019) [0.987, 1.013] | 1.023 | 0.963 | 0.648 | 0.996 | 0.991 |
| press/placebo | 8.49 | 12.82 | 1.002 (0.028) [0.977, 1.026] | 1.007 | 0.992 | 0.660 | 1.002 | 0.991 |
| sample/alternating | 6.04 | 5.79 | 1.039 (0.021) [1.026, 1.053] | 1.112 | 0.936 | 1.050 | 1.038 | 1.018 |
| sample/grouped | 6.00 | 5.83 | 1.039 (0.023) [1.021, 1.053] | 1.123 | 0.928 | 1.031 | 1.023 | 1.035 |
| sample/original | 5.98 | 5.88 | 0.776 (0.023) [0.754, 0.790] | 0.825 | 0.934 | 1.025 | 0.641 | 0.597 |
| sample/placebo | 5.99 | 5.84 | 0.785 (0.021) [0.768, 0.803] | 0.839 | 0.942 | 1.035 | 0.621 | 0.603 |
| single/grouped | 56.29 | 42.09 | 0.995 (0.020) [0.980, 1.009] | 0.995 | 1.006 | 1.334 | 0.995 | 0.991 |
| single/original | 60.31 | 42.23 | 0.998 (0.021) [0.986, 1.019] | 0.930 | 1.073 | 1.420 | 0.998 | 0.994 |
| single/placebo | 61.47 | 41.96 | 0.996 (0.017) [0.986, 1.013] | 0.929 | 1.077 | 1.433 | 0.993 | 1.001 |

## Independent retests

C/O checks for a regression against the previous compiler. B/O, C/B
and B/C compare the experimental alternatives. Any initial median
of at least 1.05 in those four directions triggered 31 independent
groups. All twelve cases are below. There was no C/O trigger. The largest initial C/O median, 1.049 on `late/grouped`,
had an interval spanning 1.05. The separate full repeat had no new
trigger. Intervals spanning 1.05 cannot establish a 5% regression.

| Case | C/O | B/O | C/B |
| --- | ---: | ---: | ---: |
| boundary/cross | 1.004 (0.021) [0.991, 1.017] | 0.932 (0.032) [0.907, 0.951] | 1.075 (0.041) [1.057, 1.115] |
| boundary/mixed | 1.006 (0.022) [0.988, 1.023] | 0.952 (0.013) [0.941, 0.961] | 1.059 (0.032) [1.039, 1.085] |
| boundary/overwrite | 0.993 (0.017) [0.982, 1.002] | 0.930 (0.039) [0.897, 0.959] | 1.061 (0.029) [1.045, 1.089] |
| guard/original | 0.872 (0.026) [0.853, 0.891] | 0.962 (0.026) [0.941, 0.980] | 0.911 (0.029) [0.884, 0.928] |
| late/original | 0.712 (0.068) [0.644, 0.762] | 1.007 (0.044) [0.963, 1.035] | 0.691 (0.039) [0.658, 0.719] |
| late/placebo | 0.717 (0.069) [0.629, 0.753] | 1.003 (0.035) [0.977, 1.022] | 0.684 (0.049) [0.645, 0.733] |
| sample/alternating | 1.039 (0.027) [1.013, 1.059] | 1.117 (0.028) [1.093, 1.145] | 0.919 (0.027) [0.904, 0.944] |
| sample/grouped | 1.036 (0.029) [1.020, 1.051] | 1.142 (0.037) [1.114, 1.163] | 0.916 (0.025) [0.896, 0.933] |
| sample/original | 0.728 (0.085) [0.606, 0.772] | 0.779 (0.082) [0.666, 0.820] | 0.938 (0.021) [0.921, 0.948] |
| sample/placebo | 0.725 (0.072) [0.639, 0.747] | 0.766 (0.076) [0.702, 0.817] | 0.929 (0.035) [0.910, 0.957] |
| single/original | 1.002 (0.016) [0.985, 1.009] | 0.937 (0.027) [0.920, 0.955] | 1.075 (0.040) [1.031, 1.091] |
| single/placebo | 0.999 (0.022) [0.982, 1.017] | 0.942 (0.024) [0.929, 0.961] | 1.062 (0.027) [1.050, 1.076] |

### Quieter confirmation with the final compilers

After the final source check, the original 38 schedules ran once more
on CPU 12, preserving all inputs, answers, role orders and sweep counts.
CPU 12 and sibling 4 were at 0.5% and 0% in the ten-second check.
Sibling utilization during this run was 0.072%. This is a separate
same-input check on a shared machine. The final two columns of the
[elapsed-time table](#elapsed-time) show the independent repeat and
same-input confirmation separately.

For `batch/overwrite`, C/O was 0.612 (0.008) [0.605, 0.618] and C/C++
was 1.050 (0.028) [1.024, 1.064]. The late read had C/O 0.613.
No C/O median reached 1.05. The predictable sample was still slower
with the marker. Under `--no-inline`, `boundary/cross` reached
C/B 1.143 [1.130, 1.155], reinforcing B's advantage there.

The gap to C++ varied across runs. On `batch/retained` the C/C++
median was 1.351 initially, 1.086 in the independent repeat and
1.072 in confirmation. The same comparison to O stayed within 2%.
The shared host limits how precisely we can estimate the gap.

The only new comparison to cross the 1.05 investigation line was
`press/placebo`. Here C/B was 1.052 (0.041) [1.010, 1.064], after
0.992 initially and 1.023 in the independent repeat. A separate
31-group retest using seed 502549 measured 1.044 (0.031)
[1.020, 1.065] and C/O 1.016 (0.042) [0.982, 1.040].
The two latest intervals for C/B both include 1.05. A smaller
advantage for B is plausible, but a 5% disadvantage for C remains
unconfirmed.

## Machine work

A separate user-space hardware counter run used the same seeds, rows,
role order and kernel objects, five sweeps per process. Each pinned
group recorded cycles, instructions, branches and misses without
multiplexing or migration. Totals include the host loop and two clock
reads. The primary table run placed the counter calls around each
non-warmup measured loop and verified identical loop instructions and
linked kernel bytes. The other cases used the [ordering host](order.cpp).
Sibling utilization was 79% in the primary counter run and 92% for
the ordering controls. For example, the original-order overwrite
control measured 0.573 misses for O and 0.0003 for C per attempt.
The same attempt and call denominators apply. Values are medians.

| Case | Instructions C / C++ | Branches C / C++ | Misses O / B / C / C++ |
| --- | ---: | ---: | ---: |
| batch/abi | 44.06 / 50.06 | 6.01 / 6.01 | 0.00137 / 0.00132 / 0.00132 / 0.00137 |
| batch/cross | 122.48 / 110.16 | 11.80 / 11.80 | 0.11588 / 0.05159 / 0.05220 / 0.05073 |
| batch/early | 127.04 / 123.73 | 12.07 / 14.07 | 0.06006 / 0.06460 / 0.06504 / 0.06060 |
| batch/full | 92.88 / 86.34 | 9.38 / 9.63 | 0.44672 / 0.00867 / 0.00866 / 0.00842 |
| batch/mixed | 99.96 / 92.28 | 9.77 / 9.77 | 0.34919 / 0.01501 / 0.01528 / 0.01492 |
| batch/overwrite | 94.76 / 87.63 | 9.75 / 9.75 | 0.56231 / 0.00037 / 0.00037 / 0.00030 |
| batch/retained | 108.82 / 95.13 | 8.44 / 9.75 | 0.50786 / 0.50411 / 0.50776 / 0.00033 |
| boundary/abi | 44.06 / 50.06 | 6.01 / 6.01 | 0.00137 / 0.00132 / 0.00132 / 0.00142 |
| boundary/cross | 418.01 / 338.91 | 57.16 / 53.11 | 0.54536 / 0.05381 / 0.54448 / 0.05308 |
| boundary/early | 327.28 / 267.15 | 44.20 / 43.14 | 0.07021 / 0.07056 / 0.06938 / 0.06860 |
| boundary/full | 327.25 / 267.12 | 44.20 / 43.14 | 0.06802 / 0.06895 / 0.06885 / 0.06577 |
| boundary/mixed | 353.80 / 285.78 | 48.05 / 45.54 | 0.51216 / 0.01558 / 0.50962 / 0.01514 |
| boundary/overwrite | 341.06 / 265.06 | 47.01 / 42.01 | 0.50229 / 0.00176 / 0.50220 / 0.00161 |
| boundary/retained | 418.06 / 284.06 | 49.51 / 43.01 | 0.49956 / 0.50015 / 0.50044 / 0.00156 |
| call/alternating | 144.06 / 137.06 | 13.51 / 12.01 | 0.00156 / 0.00166 / 0.00146 / 0.00132 |
| call/grouped | 144.06 / 137.06 | 13.51 / 12.01 | 0.00190 / 0.00195 / 0.00186 / 0.00127 |
| call/original | 144.06 / 137.06 | 13.51 / 12.01 | 0.44248 / 0.50000 / 0.49805 / 0.00137 |
| call/placebo | 144.06 / 137.06 | 13.51 / 12.01 | 0.43853 / 0.49995 / 0.50024 / 0.00127 |
| early/original | 127.04 / 123.73 | 12.07 / 14.07 | 0.06069 / 0.06460 / 0.06504 / 0.06108 |
| guard/original | 40.06 / 37.06 | 7.01 / 7.01 | 0.00132 / 0.00122 / 0.00122 / 0.00137 |
| late/alternating | 43.06 / 38.56 | 8.01 / 8.51 | 0.00132 / 0.00117 / 0.00117 / 0.00127 |
| late/grouped | 43.06 / 38.56 | 8.01 / 8.51 | 0.00181 / 0.00171 / 0.00122 / 0.00166 |
| late/original | 43.06 / 38.56 | 8.01 / 8.51 | 0.38247 / 0.38643 / 0.00112 / 0.36011 |
| late/placebo | 43.06 / 38.56 | 8.01 / 8.51 | 0.38379 / 0.38174 / 0.00122 / 0.36748 |
| overwrite/grouped | 94.76 / 87.63 | 9.75 / 9.75 | 0.07310 / 0.00033 / 0.00031 / 0.00028 |
| overwrite/original | 94.76 / 87.63 | 9.75 / 9.75 | 0.57289 / 0.00034 / 0.00032 / 0.00026 |
| overwrite/placebo | 94.76 / 87.63 | 9.75 / 9.75 | 0.57577 / 0.00031 / 0.00031 / 0.00030 |
| press/alternating | 52.06 / 67.06 | 5.51 / 4.01 | 0.00132 / 0.00137 / 0.00132 / 0.00137 |
| press/grouped | 52.06 / 67.06 | 5.51 / 4.01 | 0.00176 / 0.00171 / 0.00171 / 0.00127 |
| press/original | 52.06 / 67.06 | 5.51 / 4.01 | 0.34419 / 0.33418 / 0.33789 / 0.00127 |
| press/placebo | 52.06 / 67.06 | 5.51 / 4.01 | 0.33423 / 0.33052 / 0.33472 / 0.00142 |
| sample/alternating | 43.06 / 41.06 | 8.01 / 8.01 | 0.00132 / 0.00122 / 0.00127 / 0.00127 |
| sample/grouped | 43.06 / 41.06 | 8.01 / 8.01 | 0.00181 / 0.00122 / 0.00132 / 0.00127 |
| sample/original | 43.06 / 41.06 | 8.01 / 8.01 | 0.38149 / 0.00122 / 0.00122 / 0.00122 |
| sample/placebo | 43.06 / 41.06 | 8.01 / 8.01 | 0.38125 / 0.00127 / 0.00122 / 0.00122 |
| single/grouped | 341.06 / 265.06 | 47.01 / 42.01 | 0.00210 / 0.00181 / 0.00229 / 0.00156 |
| single/original | 341.06 / 265.06 | 47.01 / 42.01 | 0.50264 / 0.00161 / 0.50254 / 0.00161 |
| single/placebo | 341.06 / 265.06 | 47.01 / 42.01 | 0.49912 / 0.00176 / 0.49858 / 0.00181 |

A separate linked trace of one batch overwrite counted 763 instructions
for O, 747 for B and C, and 690 for C++. The three Ebi versions read
784 bytes, wrote 648 and used 144 bytes of peak stack. Each overwrite
touched one 8-byte value field and published 48 bytes once on success.
The mixed trace alternated 8- and 24-byte updates. Failure left the result
untouched. The trace excludes the measurement loop and clock calls.

## Build cost

The first 31 paired build rounds timed complete fresh compiler
invocations, including artifact checks. Each object matched the one
used in the execution study. Both build studies ran on CPU 12. Sibling
CPU 4 was busy for less than 0.1% in each study.
Object sizes below count the module's `.text`, which can include other
entries. C++ implements the timed entries, so module sizes are descriptive.

| Mode and module | Bytes O / B / C / C++ | Compile ms O / B / C / C++ | C/B |
| --- | ---: | ---: | ---: |
| batch/reuse | 2352 / 2334 / 2334 / 840 | 90.13 / 89.34 / 89.72 / 40.86 | 1.002 (0.011) [0.997, 1.009] |
| batch/samples | 833 / 836 / 853 / 108 | 21.86 / 33.20 / 33.24 / 22.37 | 1.002 (0.014) [0.992, 1.012] |
| batch/late | 113 / 113 / 117 / 104 | 12.72 / 15.89 / 15.89 / 22.89 | 0.997 (0.011) [0.992, 1.008] |
| batch/press | 399 / 531 / 399 / 460 | 33.57 / 34.86 / 33.99 / 32.34 | 0.973 (0.009) [0.966, 0.978] |
| boundary/reuse | 2612 / 2628 / 2612 / 1374 | 71.07 / 71.76 / 71.07 / 39.76 | 0.991 (0.004) [0.988, 0.993] |
| boundary/samples | 817 / 820 / 837 / 108 | 21.64 / 32.57 / 32.54 / 22.33 | 0.998 (0.009) [0.993, 1.005] |
| boundary/late | 179 / 179 / 179 / 104 | 13.44 / 17.13 / 17.04 / 22.87 | 0.999 (0.011) [0.989, 1.008] |
| boundary/press | 695 / 707 / 689 / 721 | 35.81 / 37.02 / 36.26 / 32.72 | 0.975 (0.009) [0.968, 0.978] |

A second 31-round build study used both marked and unmarked input with
each new compiler. Unmarked C/O medians ranged from 0.992 to 1.005.
The marked/unmarked C medians were 1.509–1.516 for `samples` and
1.248–1.282 for `late`. For `press` and `reuse` they were 1.002–1.011.

A structural ABI audit cannot verify the marked source use. Ebi therefore
[regenerates the requested artifacts](../../../spec/11-runtime-interop.md#conditional-memory-access)
independently before publication. File-open traces of all 40 combinations
confirmed two object emissions for marked reads and one for the ordinary
unmarked reads. Both store programs already required two emissions with
or without a marker. There was no additional third emission. These are
end-to-end costs, including verification and system noise.

## Identities

A final change checks the original marked Boolean when LLVM merges guards.
Both updated compilers reproduced all 48 linked programs, 93 objects and
100 LLVM IR files byte for byte. The elapsed and hardware-counter rows
therefore apply to those same programs. Both build studies used the final
tools. The final C tool matched the production Release executable.

The table lists SHA-256 digests. The first B and C tools produced the
timed programs. The final B and C tools independently reproduced them.

| Build | SHA-256 |
| --- | --- |
| O | `e6e2f8adbacd2811da4a4aff53e258be07a08a8ab8b7cc45b771eb585891ec29` |
| First B | `7368f21835ba5a513eccca8e2cabde3dc1b964f55d52105e662e0a59ec078a25` |
| Final B | `f0d93cde070950ed469030e006bb40323bf94ebc240a63bdb84a53d418be8bad` |
| First C | `f01a90ca69b09fe5871badc343743d83a273d5c41c2947889367e744b67923b1` |
| Final C | `5ef7e47e810991c0b5dab22d30130c4964fbee3e3d9c66b0c811e0217b2286fe` |
| O table | `95540e224052047d3beabbd600389273f08c3997af2fd9746f25bc59bff6e8b8` |
| B and C table | `6fd40642d5c8f09ef985f189c3c5333d610a1a6109b931a44a0fa5a0f096eaaf` |
| C++ table | `74c47bb0e7c9fbd220e63eb1afe9ef9c5c69619f7ce361249f8125629db83615` |

The compressed CSV files use decimal nanoseconds. For runtime samples,
join roles on phase, case and round, checking seed and both hashes.
Use `elapsed_ns` divided by sweeps and by attempts, substituting rows
when attempts are zero. Divide hardware counts by those same factors.
Only `initial`, `retest` and `extra` are elapsed-time phases. The two
counter phases are separate. The timing schedule seeds are 501823,
502549 and 503299. The build schedule seeds are 75931 and 174013.
Build role labels in the second study use O as `old` and the unmarked
versions of B and C as `B-plain` and `C-plain` respectively.

The separate `confirmation.csv.gz` contains 4,712 `confirmation` and
124 `recheck` rows. For the first group, join `case`, `round`, `order`
and `role` to the `initial` rows in `samples.csv.gz` for the seed, input
and answer hashes, counts and sweep lengths. The independent
`press/placebo` retest includes its own values in those columns.
Both phases record total elapsed nanoseconds across the timed sweeps.
