# Local record update observations

This experiment measures a private 16-slot table on one shared host.
It checks every result against an independent slot model. It cannot
establish dedicated-machine release performance or predict map growth,
rehashing, persistent snapshots or service latency.

See the [method and commands](README.md), [compiler samples](pairs.csv)
and [separate C++ diagnostic](diagnostic.csv). Recompute the comparisons
with `pairs.py --rescore` and `diagnose.py --rescore`. Each bracket spans the
10th and 22nd ordered observations from 31 matched process groups,
with 97.055% nominal coverage under continuous iid sampling.
Parentheses give the unscaled median absolute deviation. Interval coverage
is per comparison. Process interference and correlation can affect it.

## Conditions

- Linux x86-64, Intel Core i7-11700T, microcode `0x66`. One thread per
  process pinned to CPU 15, sibling 7, first touch on NUMA node 0.
  The `intel_pstate` powersave policy permitted 800–4500 MHz. Project
  builds paused during sampling. The machine and SMT pair were shared.
- Clang and LLVM 21.1.8, Python 3.14.4, Ebi Release `no-gc`. Kernels
  target baseline x86-64 at `-O3` with no LTO. Each used the same
  timing host object and a separate common trace host object.
- O is Ebi `f25a79be1579bc063dcff2718bad7f4ca9e37592`. N is the candidate
  in the named run. C is unmodified C++. P is the extra Ebi control
  preceding the change in helper placement. Both P objects and linked
  hosts matched `pilot6` byte for byte.
- Rates count attempts, including failures, except `abi` which counts
  calls. A `full` boundary call attempts one missing key. A `full` batch
  completes seven internal updates and fails on the eighth. Both `early`
  controls request eight operations and stop at the first miss. No
  failure writes any public output. A successful `retained` call returns
  96 bytes and every other successful call returns 48.
- The five-sweep calibration, first call and warm-up are excluded.
  Every initial or repeat table row represents 31 matched process
  groups with 4,096 rows per sweep. Ratios use within-group
  time totals before taking medians. Dividing the displayed absolute
  medians can produce a different number.

## Final comparison

On these inputs the final paired batch medians ranged from 0.7560
to 0.8870 of O across the five main workloads. Relative to P, they
ranged from 0.8229 to 0.9561. The C++ medians remained lower for
all five. In particular, overwrite took 8.262 ns per attempt in N
and 4.857 ns in C, with a paired N/C time ratio of 1.7068.
The trace and helper experiment below examine that gap.

No final N/O or N/P median reached the 1.05 retest threshold. The
immediate batch miss still had a higher N/O median, 1.0311, with
an interval extending above 1.05. The preceding run on identical
objects reached 1.0509 and the independent retest yielded 1.0306.
The size of this regression remains uncertain. In boundary mode the
N/O intervals for the full-table and retained cases include one. P and N use byte-identical
objects in boundary mode. The resulting N/P ratios provide a check on
run-to-run variability.

| Mode and workload | ns per unit (O / N / C) | M units/s (O / N / C) | N/O time [interval] (MAD) | N/C time [interval] (MAD) | N/P time [interval] (MAD) |
| --- | --- | --- | --- | --- | --- |
| boundary/overwrite | 26.973 / 24.396 / 19.560 | 37.1 / 41.0 / 51.1 | 0.8989 [0.8915, 0.9098] (0.0132) | 1.2446 [1.2283, 1.2784] (0.0382) | 1.0006 [0.9760, 1.0356] (0.0337) |
| boundary/mixed | 27.013 / 23.936 / 22.115 | 37.0 / 41.8 / 45.2 | 0.9074 [0.8872, 0.9287] (0.0275) | 1.0897 [1.0781, 1.1056] (0.0238) | 1.0093 [0.9920, 1.0290] (0.0293) |
| boundary/cross | 31.489 / 28.875 / 23.454 | 31.8 / 34.6 / 42.6 | 0.9146 [0.9092, 0.9298] (0.0152) | 1.2273 [1.2136, 1.2578] (0.0311) | 1.0075 [0.9853, 1.0227] (0.0244) |
| boundary/full | 19.493 / 20.249 / 19.375 | 51.3 / 49.4 / 51.6 | 1.0190 [0.9972, 1.0401] (0.0245) | 1.0416 [1.0235, 1.0614] (0.0214) | 0.9960 [0.9766, 1.0174] (0.0331) |
| boundary/retained | 31.446 / 31.585 / 19.668 | 31.8 / 31.7 / 50.8 | 1.0018 [0.9837, 1.0226] (0.0281) | 1.5796 [1.5652, 1.6212] (0.0416) | 1.0058 [0.9746, 1.0197] (0.0312) |
| boundary/abi | 5.146 / 4.520 / 5.701 | 194.3 / 221.2 / 175.4 | 0.8814 [0.8663, 0.8929] (0.0172) | 0.7929 [0.7701, 0.8106] (0.0228) | 0.9945 [0.9686, 1.0138] (0.0287) |
| boundary/early | 19.134 / 19.936 / 18.735 | 52.3 / 50.2 / 53.4 | 1.0225 [1.0110, 1.0349] (0.0142) | 1.0438 [1.0274, 1.0539] (0.0183) | 0.9891 [0.9760, 1.0141] (0.0250) |
| batch/overwrite | 10.283 / 8.262 / 4.857 | 97.2 / 121.0 / 205.9 | 0.8029 [0.7728, 0.8179] (0.0301) | 1.7068 [1.6977, 1.7193] (0.0140) | 0.9172 [0.9010, 0.9299] (0.0271) |
| batch/mixed | 9.030 / 7.320 / 5.256 | 110.7 / 136.6 / 190.3 | 0.8023 [0.7861, 0.8096] (0.0161) | 1.4171 [1.3792, 1.4422] (0.0486) | 0.9348 [0.9067, 0.9651] (0.0322) |
| batch/cross | 8.565 / 7.690 / 5.867 | 116.8 / 130.0 / 170.5 | 0.8870 [0.8728, 0.9077] (0.0238) | 1.2653 [1.2431, 1.3075] (0.0375) | 0.9561 [0.9312, 0.9844] (0.0284) |
| batch/full | 10.270 / 7.502 / 4.882 | 97.4 / 133.3 / 204.8 | 0.7604 [0.7530, 0.7717] (0.0139) | 1.5732 [1.5460, 1.6112] (0.0380) | 0.9178 [0.8929, 0.9453] (0.0310) |
| batch/retained | 10.860 / 8.264 / 7.727 | 92.1 / 121.0 / 129.4 | 0.7560 [0.7438, 0.7753] (0.0323) | 1.0757 [1.0491, 1.1007] (0.0276) | 0.8229 [0.7998, 0.8378] (0.0231) |
| batch/abi | 5.023 / 4.387 / 5.740 | 199.1 / 228.0 / 174.2 | 0.8764 [0.8594, 0.8929] (0.0231) | 0.8033 [0.7570, 0.8196] (0.0266) | 0.6840 [0.6730, 0.6944] (0.0176) |
| batch/early | 7.231 / 7.519 / 7.186 | 138.3 / 133.0 / 139.2 | 1.0311 [1.0250, 1.0549] (0.0238) | 1.0483 [1.0247, 1.0676] (0.0285) | 0.8249 [0.7943, 0.8583] (0.0384) |

## What the linked code did

Each number below is for one executed trace, seed 2882. The order is
O / N / C. Parentheses after the workload give the requested count.
The extra eight-turn boundary trace starts with an insertion. Input
generation and verification occur outside the traced region. Counts
run from the first entry instruction through its return and include
helper calls, implicit stack traffic and spills. Stack peaks include
any touched red zone. The traces count addressable update-result
stores separately from final publication. The scalar retained loop
has no such slot, so that component is unavailable. Direct internal
bytes are a lower bound for whole 48-byte transfers seen by tracing
register moves, excluding public publication. They overlap total
memory traffic and must not be added to it.

| Mode and path | Instructions | Read B | Write B | Direct internal B | Update stores B | Peak stack B | Output B |
| --- | --- | --- | --- | --- | --- | --- | --- |
| boundary/overwrite (1) | 350 / 330 / 254 | 637 / 604 / 456 | 684 / 584 / 444 | 96 / 48 / 48 | 48 / 8 / 8 | 688 / 576 / 336 | 48 |
| boundary/mixed hit (1) | 350 / 330 / 254 | 637 / 604 / 456 | 684 / 584 / 444 | 96 / 48 / 48 | 48 / 8 / 8 | 688 / 576 / 336 | 48 |
| boundary/cross (1) | 426 / 406 / 327 | 769 / 736 / 568 | 788 / 688 / 536 | 96 / 48 / 48 | 48 / 8 / 8 | 688 / 576 / 336 | 48 |
| boundary/full (1) | 313 / 315 / 255 | 527 / 567 / 464 | 492 / 528 / 424 | 0 / 48 / 48 | 0 / 0 / 0 | 688 / 576 / 336 | 0 |
| boundary/retained (1) | 408 / 408 / 273 | 829 / 829 / 600 | 876 / 876 / 588 | 96 / 96 / 144 | 48 / 48 / 8 | 848 / 848 / 384 | 96 |
| boundary/abi (0) | 40 / 33 / 39 | 104 / 96 / 144 | 96 / 88 / 136 | 0 / 0 / 48 | 0 / 0 / 0 | 152 / 88 / 88 | 48 |
| boundary/early (8) | 313 / 315 / 255 | 527 / 567 / 464 | 492 / 528 / 424 | 0 / 48 / 48 | 0 / 0 / 0 | 688 / 576 / 336 | 0 |
| boundary/mixed insert (1) | 371 / 355 / 295 | 682 / 649 / 532 | 709 / 625 / 512 | 96 / 48 / 48 | 48 / 24 / 24 | 688 / 576 / 336 | 48 |
| boundary/mixed (8) | 2641 / 2439 / 1902 | 4884 / 4004 / 2944 | 4900 / 3884 / 2872 | 768 / 48 / 48 | 384 / 128 / 128 | 688 / 576 / 336 | 48 |
| batch/overwrite (8) | 999 / 763 / 690 | 1400 / 784 / 720 | 1312 / 648 / 584 | 384 / 48 / 48 | 384 / 64 / 64 | 208 / 144 / 136 | 48 |
| batch/mixed (8) | 1009 / 801 / 726 | 1368 / 816 / 752 | 1312 / 712 / 648 | 384 / 48 / 48 | 384 / 128 / 128 | 208 / 144 / 136 | 48 |
| batch/cross (8) | 1207 / 979 / 866 | 1504 / 880 / 784 | 1352 / 680 / 584 | 384 / 48 / 48 | 384 / 64 / 64 | 213 / 148 / 136 | 48 |
| batch/full (8) | 958 / 746 / 679 | 1309 / 728 / 664 | 1173 / 592 / 528 | 336 / 48 / 48 | 336 / 56 / 56 | 213 / 144 / 136 | 0 |
| batch/retained (8) | 1132 / 860 / 750 | 1760 / 816 / 1200 | 1840 / 788 / 1064 | 384 / 0 / 480 | 384 / scalar / 64 | 368 / 228 / 184 | 96 |
| batch/abi (0) | 40 / 33 / 39 | 104 / 96 / 144 | 96 / 88 / 136 | 0 / 0 / 48 | 0 / 0 / 0 | 152 / 88 / 88 | 48 |
| batch/early (8) | 114 / 116 / 112 | 133 / 168 / 160 | 109 / 144 / 136 | 0 / 48 / 48 | 0 / 0 / 0 | 213 / 144 / 136 | 0 |

On eight overwrites, N and C each call an updater eight times and
write 64 bytes to their working table. N executes 73 more instructions,
72 inside the updater. Six saved registers versus five explain 16
additional pushes and pops and 64 extra bytes in each traffic direction.
The trace also shows 32 more effective-address calculations and eight
more jumps. N selects separate store blocks for the two groups. C uses
a selected offset of 0 or 24 in indexed addresses. On the mixed trace
the helper accounts for 74 of 75 additional instructions. These counts
do not establish branch miss rates, cache behavior or cycles per
instruction.

The immediate batch miss still costs a complete private snapshot in
N. Its 168 read and 144 written bytes include the snapshot and spills,
with zero update-result stores and zero public output. O reads 133
and writes 109 bytes. Zero-count N instead reads the input and
publishes it directly. The six additional instructions on C's zero
path copy and reload three 16-byte chunks of temporary state.

### Cost outside steady updates

Build times below are individual process wall observations, including
startup. Compilation produces the object without extra diagnostic IR.
Linking includes the common timing host. The timed kernels use fixed-size
stack state, caller-owned output and no GC or native heap allocation.
Linked checks reject unresolved allocator or runtime references.
Host vectors and tracing infrastructure are outside the update timer.

| Mode and kernel | Object B | Text B | Compile ms | Link ms | Object SHA-256 prefix |
| --- | --- | --- | --- | --- | --- |
| boundary/candidate | 4624 | 2612 | 77.31 | 46.24 | 82733c5fc70eb0c0 |
| boundary/cpp | 3992 | 1374 | 43.97 | 42.01 | 926d1de68a703702 |
| boundary/baseline | 3568 | 2404 | 40.64 | 43.86 | 59b6a24ba432369f |
| boundary/pre_policy | 4624 | 2612 | 75.15 | 41.18 | 82733c5fc70eb0c0 |
| batch/candidate | 3328 | 2352 | 99.44 | 50.79 | 95540e224052047d |
| batch/cpp | 2128 | 840 | 48.31 | 43.14 | 74c47bb0e7c9fbd2 |
| batch/baseline | 2296 | 1632 | 44.80 | 47.47 | 9962992ec7060bfa |
| batch/pre_policy | 3024 | 2051 | 85.12 | 43.91 | 5da6f2ca9b015454 |

The following table shows process medians in the final series
in O / N / C order. Preparation generates recipes. Initialization fills
the input tables. The oracle computes reference answers and digests.
The first-call column measures one initial call in nanoseconds, including
timer overhead. Warm-up is one sweep. Verification is the cumulative
cost of checking the first call, warm-up and all steady sweeps.

| Mode and workload | Sweeps | Prepare µs | Initialize µs | Oracle µs | First ns | Warm-up µs | Verify µs |
| --- | --- | --- | --- | --- | --- | --- | --- |
| boundary/overwrite | 66 | 536 / 550 / 535 | 291 / 287 / 282 | 642 / 675 / 634 | 557 / 474 / 323 | 115 / 101 / 83 | 1841 / 1854 / 1890 |
| boundary/mixed | 64 | 528 / 570 / 533 | 282 / 285 / 281 | 626 / 651 / 625 | 577 / 466 / 324 | 110 / 98 / 89 | 1788 / 1788 / 1783 |
| boundary/cross | 61 | 568 / 572 / 571 | 481 / 495 / 485 | 636 / 642 / 645 | 563 / 484 / 356 | 128 / 117 / 94 | 1702 / 1724 / 1713 |
| boundary/full | 75 | 639 / 619 / 660 | 542 / 554 / 579 | 621 / 629 / 621 | 474 / 405 / 352 | 80 / 84 / 76 | 2054 / 2046 / 2081 |
| boundary/retained | 72 | 543 / 544 / 542 | 280 / 287 / 280 | 634 / 640 / 662 | 520 / 500 / 305 | 128 / 133 / 80 | 1999 / 2005 / 1978 |
| boundary/abi | 320 | 547 / 517 / 508 | 289 / 297 / 278 | 614 / 637 / 607 | 124 / 119 / 116 | 21 / 19 / 23 | 8962 / 8905 / 8877 |
| boundary/early | 74 | 784 / 797 / 817 | 555 / 564 / 575 | 614 / 606 / 608 | 462 / 420 / 328 | 79 / 79 / 77 | 1972 / 2000 / 1992 |
| batch/overwrite | 36 | 714 / 723 / 701 | 280 / 281 / 276 | 1011 / 973 / 982 | 313 / 335 / 220 | 342 / 301 / 162 | 1011 / 1013 / 1024 |
| batch/mixed | 34 | 769 / 734 / 710 | 274 / 267 / 268 | 1038 / 981 / 1007 | 399 / 386 / 260 | 300 / 264 / 178 | 971 / 940 / 955 |
| batch/cross | 30 | 822 / 796 / 829 | 470 / 474 / 453 | 1048 / 998 / 980 | 338 / 326 / 242 | 308 / 245 / 201 | 856 / 848 / 849 |
| batch/full | 37 | 798 / 797 / 841 | 550 / 586 / 562 | 1057 / 1077 / 1112 | 342 / 357 / 252 | 333 / 281 / 171 | 1036 / 1044 / 1048 |
| batch/retained | 22 | 707 / 718 / 683 | 261 / 268 / 263 | 984 / 999 / 1008 | 318 / 353 / 286 | 354 / 298 / 248 | 615 / 621 / 626 |
| batch/abi | 310 | 533 / 524 / 517 | 291 / 281 / 285 | 620 / 604 / 610 | 125 / 118 / 115 | 21 / 18 / 23 | 8524 / 8438 / 8571 |
| batch/early | 188 | 809 / 828 / 808 | 566 / 552 / 548 | 669 / 622 / 624 | 216 / 260 / 162 | 31 / 31 / 32 | 5220 / 5153 / 5157 |

## Isolating the C++ helper boundary

This separate randomized experiment uses the `pilot6` Ebi object, before
the integrated call placement change. Here E denotes that object, C the
unchanged C++ control, R a C++ variant with `put` inlined and `locate`
returning fields in registers, and P a C++ variant with the same helper
choice but an explicit result pointer. The public six-word input, status,
complete outputs, hash and probe logic are unchanged. Each successful
eight-update batch makes eight `put` calls in C or eight `locate` calls
in E, R and P. E also calls `remember` once for the retained case. The
driver records source diffs and checks the executed return convention
in both C++ variants.

All columns following the timing ratios give the observed trace counts in
E / C / R / P order. Full trial data and counts remain separate from the
main compiler comparisons.

| Workload | R/C | P/R | P/C | E/P | E/C |
| --- | --- | --- | --- | --- | --- |
| overwrite | 0.9879 [0.9587, 1.0301] (0.0422) | 1.1069 [1.0920, 1.1432] (0.0363) | 1.1053 [1.0913, 1.1323] (0.0270) | 1.7053 [1.6525, 1.7201] (0.0528) | 1.8836 [1.8536, 1.9375] (0.0624) |
| mixed | 1.0390 [1.0061, 1.0676] (0.0339) | 1.0928 [1.0580, 1.1582] (0.0701) | 1.1445 [1.1086, 1.1868] (0.0507) | 1.3158 [1.2909, 1.3752] (0.0446) | 1.5157 [1.4810, 1.5579] (0.0573) |
| cross | 1.0794 [1.0573, 1.1241] (0.0386) | 1.0404 [1.0274, 1.0890] (0.0485) | 1.1698 [1.1372, 1.1849] (0.0411) | 1.1589 [1.1334, 1.1840] (0.0358) | 1.3541 [1.2913, 1.3865] (0.0737) |
| full | 1.0043 [0.9693, 1.0665] (0.0515) | 1.0772 [1.0401, 1.0912] (0.0335) | 1.0767 [1.0441, 1.1046] (0.0367) | 1.6116 [1.5685, 1.6447] (0.0506) | 1.7472 [1.7145, 1.7911] (0.0738) |
| retained | 1.0373 [1.0121, 1.0710] (0.0362) | 1.0509 [1.0336, 1.0990] (0.0480) | 1.1059 [1.0580, 1.1444] (0.0504) | 1.1791 [1.1479, 1.2277] (0.0528) | 1.3145 [1.2994, 1.3578] (0.0433) |
| early | 0.9897 [0.9768, 1.0368] (0.0306) | 1.0638 [1.0347, 1.0953] (0.0371) | 1.0633 [1.0466, 1.0792] (0.0221) | 1.1744 [1.1477, 1.1967] (0.0327) | 1.2511 [1.2066, 1.2712] (0.0408) |
| abi | 1.0357 [1.0222, 1.0541] (0.0206) | 1.0095 [0.9876, 1.0264] (0.0240) | 1.0534 [1.0179, 1.0818] (0.0365) | 1.0903 [1.0809, 1.1362] (0.0341) | 1.1517 [1.1229, 1.1801] (0.0444) |

| Workload | Instructions | Reads B | Writes B | Peak stack B |
| --- | --- | --- | --- | --- |
| overwrite | 845 / 690 / 733 / 813 | 872 / 720 / 640 / 784 | 816 / 584 / 504 / 648 | 224 / 136 / 152 / 176 |
| mixed | 895 / 726 / 809 / 889 | 968 / 752 / 672 / 816 | 952 / 648 / 568 / 712 | 224 / 136 / 152 / 176 |
| cross | 1069 / 866 / 941 / 1021 | 936 / 784 / 704 / 848 | 848 / 584 / 504 / 648 | 224 / 136 / 152 / 176 |
| full | 825 / 679 / 720 / 799 | 815 / 664 / 572 / 715 | 752 / 528 / 448 / 592 | 224 / 136 / 152 / 176 |
| retained | 1129 / 750 / 793 / 873 | 1388 / 1200 / 1120 / 1264 | 1584 / 1064 / 984 / 1128 | 352 / 184 / 216 / 240 |
| early | 139 / 112 / 118 / 127 | 185 / 160 / 152 / 169 | 210 / 136 / 140 / 158 | 224 / 136 / 152 / 176 |
| abi | 52 / 39 / 42 / 42 | 152 / 144 / 160 / 160 | 144 / 136 / 152 / 152 | 168 / 88 / 120 / 136 |

On overwrite, changing which helper remains a call gives an R/C interval
containing one. The pointer-result version adds 80 executed instructions
and 144 bytes in each traffic direction to the register version. P/R is
1.1069 [1.0920, 1.1432], while E/P remains 1.7053 [1.6525, 1.7201].
The result convention explains part of the observed difference. These
experiments also change register allocation, instruction scheduling and
code layout, so the ratios cannot assign time to individual instructions.
The independent official comparison always uses the original C++ source.

## Development observations

Each run retains all its own samples. `pilot4` used an eager snapshot.
The zero-count batch wrote 96 additional stack bytes before the first
count test compared with O. The first miss read all 48 input bytes,
where O read only 16 control bytes. The boundary zero control triggered
a retest as did both optimized controls. The boundary first miss also
triggered a retest but its second interval fell below 1.05.

`pilot5` stopped before timing. Its inlined benchmark reverted to the
ordinary object, byte-identical to O. The preflight rejected it as a
candidate. `pilot6` used a direct zero return. Its optimized zero path
still spilled five scalar fields and the output address. Neither path
constructed a working table on zero. `pilot7` kept the private updater
as the call, allowing the lookup inside it to be inlined. Its compiler,
benchmark sources and all eight linked kernel objects, hosts and trace
executables were byte-identical to the final series. Each series used
fresh processes, the same seeded jobs and a separate excluded pilot.

The following rows show each pilot threshold crossing and independent
repeat. Full workload statistics for all development runs, including
every paired interval and throughput, can be regenerated from the CSV.

| Run | Workload | N/O initial | N/O retest | N/C initial | N/C retest |
| --- | --- | --- | --- | --- | --- |
| pilot4 | boundary/abi | 1.1398 [1.1162, 1.1671] (0.0356) | 1.1371 [1.1202, 1.1506] (0.0226) | 1.0337 [1.0159, 1.0603] (0.0262) | 1.0286 [1.0130, 1.0440] (0.0167) |
| pilot4 | boundary/early | 1.0515 [1.0117, 1.0676] (0.0403) | 1.0325 [1.0256, 1.0427] (0.0109) | 1.0554 [1.0287, 1.0976] (0.0422) | 1.0635 [1.0421, 1.0727] (0.0170) |
| pilot4 | batch/abi | 1.5159 [1.4963, 1.5741] (0.0395) | 1.5341 [1.5020, 1.5622] (0.0577) | 1.3920 [1.3696, 1.4549] (0.0524) | 1.3737 [1.3415, 1.4103] (0.0440) |
| pilot4 | batch/early | 1.2230 [1.1983, 1.2507] (0.0293) | 1.2514 [1.2206, 1.2745] (0.0340) | 1.2319 [1.2152, 1.2574] (0.0256) | 1.2692 [1.2484, 1.3003] (0.0314) |
| pilot6 | batch/abi | 1.2719 [1.2418, 1.2913] (0.0326) | 1.3083 [1.2580, 1.3260] (0.0370) | 1.1559 [1.1390, 1.1828] (0.0306) | 1.1645 [1.1348, 1.1857] (0.0329) |
| pilot6 | batch/early | 1.2322 [1.2104, 1.2513] (0.0245) | 1.2439 [1.2096, 1.2678] (0.0376) | 1.2439 [1.2354, 1.2762] (0.0309) | 1.2732 [1.2195, 1.2837] (0.0537) |
| pilot7 | batch/early | 1.0509 [1.0174, 1.0662] (0.0335) | 1.0306 [1.0071, 1.0723] (0.0418) | 1.0321 [1.0077, 1.0604] (0.0381) | 1.0455 [1.0111, 1.0742] (0.0430) |

### Last pilot on the final objects

| Mode and workload | ns per unit (O / N / C) | M units/s (O / N / C) | N/O time [interval] (MAD) | N/C time [interval] (MAD) | N/P time [interval] (MAD) |
| --- | --- | --- | --- | --- | --- |
| boundary/overwrite | 24.195 / 21.448 / 17.355 | 41.3 / 46.6 / 57.6 | 0.8886 [0.8687, 0.9128] (0.0300) | 1.2235 [1.2019, 1.2674] (0.0439) | 0.9992 [0.9764, 1.0185] (0.0261) |
| boundary/mixed | 25.424 / 22.056 / 20.110 | 39.3 / 45.3 / 49.7 | 0.8832 [0.8541, 0.9052] (0.0372) | 1.0938 [1.0780, 1.1165] (0.0266) | 0.9913 [0.9511, 1.0095] (0.0341) |
| boundary/cross | 28.478 / 26.620 / 21.547 | 35.1 / 37.6 / 46.4 | 0.9333 [0.8947, 0.9503] (0.0233) | 1.2379 [1.2006, 1.2553] (0.0422) | 1.0067 [0.9583, 1.0321] (0.0382) |
| boundary/full | 17.991 / 18.379 / 17.509 | 55.6 / 54.4 / 57.1 | 1.0267 [1.0016, 1.0520] (0.0318) | 1.0379 [1.0029, 1.0858] (0.0478) | 1.0077 [0.9883, 1.0284] (0.0338) |
| boundary/retained | 28.686 / 28.672 / 18.650 | 34.9 / 34.9 / 53.6 | 1.0028 [0.9806, 1.0269] (0.0450) | 1.5384 [1.4738, 1.6070] (0.0816) | 1.0079 [0.9933, 1.0443] (0.0476) |
| boundary/abi | 4.639 / 4.100 / 5.138 | 215.6 / 243.9 / 194.6 | 0.8729 [0.8529, 0.9031] (0.0310) | 0.8015 [0.7865, 0.8172] (0.0183) | 0.9840 [0.9640, 1.0071] (0.0258) |
| boundary/early | 18.098 / 18.551 / 17.511 | 55.3 / 53.9 / 57.1 | 1.0268 [0.9997, 1.0672] (0.0468) | 1.0549 [1.0171, 1.0915] (0.0437) | 1.0028 [0.9866, 1.0318] (0.0308) |
| batch/overwrite | 9.488 / 7.493 / 4.383 | 105.4 / 133.5 / 228.2 | 0.7877 [0.7687, 0.8071] (0.0242) | 1.7072 [1.6542, 1.7624] (0.0587) | 0.9179 [0.8981, 0.9451] (0.0343) |
| batch/mixed | 8.545 / 6.846 / 4.847 | 117.0 / 146.1 / 206.3 | 0.7867 [0.7674, 0.8156] (0.0259) | 1.4217 [1.3995, 1.4588] (0.0612) | 0.9405 [0.9147, 0.9705] (0.0411) |
| batch/cross | 8.000 / 6.933 / 5.484 | 125.0 / 144.2 / 182.4 | 0.8997 [0.8563, 0.9169] (0.0430) | 1.2778 [1.2539, 1.2991] (0.0265) | 0.9588 [0.9444, 0.9792] (0.0230) |
| batch/full | 9.099 / 6.922 / 4.404 | 109.9 / 144.5 / 227.1 | 0.7624 [0.7425, 0.7770] (0.0236) | 1.5899 [1.5549, 1.6426] (0.0628) | 0.9023 [0.8862, 0.9095] (0.0206) |
| batch/retained | 10.199 / 7.696 / 7.113 | 98.0 / 129.9 / 140.6 | 0.7529 [0.7356, 0.7668] (0.0190) | 1.0972 [1.0369, 1.1120] (0.0481) | 0.8197 [0.8062, 0.8520] (0.0311) |
| batch/abi | 4.721 / 4.082 / 5.131 | 211.8 / 245.0 / 194.9 | 0.8692 [0.8511, 0.8955] (0.0322) | 0.7910 [0.7815, 0.8103] (0.0208) | 0.6831 [0.6607, 0.7014] (0.0290) |
| batch/early | 6.617 / 6.903 / 6.633 | 151.1 / 144.9 / 150.8 | 1.0509 [1.0174, 1.0662] (0.0335) | 1.0321 [1.0077, 1.0604] (0.0381) | 0.8156 [0.7940, 0.8551] (0.0405) |
| batch/early retest | 6.586 / 6.875 / 6.569 | 151.8 / 145.5 / 152.2 | 1.0306 [1.0071, 1.0723] (0.0418) | 1.0455 [1.0111, 1.0742] (0.0430) | 0.8272 [0.8069, 0.8547] (0.0403) |

## Reproduction and identities

Use the [reproduction commands](README.md) with the ordinary compiler
built from commit `f25a79b`. The final comparison also supplied
`--pre-policy build/rs05-evidence/ebi-prepolicy`. The optional compiler
is a local build of the verified source just before helper placement.
Its two benchmark objects match `pilot6`, including all byte offsets.
The archived `build/rs05-evidence/prepolicy.patch` has SHA-256
`8fb3776ea75c1082d1a3965c523a5b7d007e4a5aca07c61be16b03b7439c3d85`.
To reproduce the intermediate, apply that patch with `git apply`
in a fresh copy of the final sources and use the same `no-gc` build.
The only changed files are `src/llvm/record_reuse_ir.hpp` and
`src/llvm/record_reuse_lower.cpp`, before the introduction of
`planLoopInlining`. The ordinary three-way run requires only the
committed sources and baseline.

The final and pre-policy source identities below hash the C-locale
sorted `sha256sum` listing for `CMakeLists.txt`, `CMakePresets.json`
and regular files under `include`, `src`, `cmake` and `tools`.

- production (271 files) `7845c7649acbbd96dd8777b6429753587a13deabf49de223d2e3992ca8490778`
- prepolicy.production (271 files) `292b0f9d5cee3664b5c10ebc174d6dccf31d80f211d26bcc3ab0c76c74975c9f`

The final series ran from 17:41:04 to 17:41:35 UTC on 2026-12-29.
The exact measurement commands used paths relative to the repository root.

```sh
python3 -B benchmarks/native/record_reuse/measure.py \
  --ebi build/rs05-evidence/ebi-final --baseline build/rs05-evidence/ebi-base \
  --pre-policy build/rs05-evidence/ebi-prepolicy --output build/rs05-benchmark/final
python3 -B benchmarks/native/record_reuse/pairs.py --cpu 15 --output build/rs05-benchmark/final
```

The local evidence directory is `build/rs05-benchmark/`. Each named
archive contains the corresponding raw capture directory, including
the executable and linked checks. The complete comparisons include
source snapshots, the generated Ebi source, IR, objects, disassembly,
register traces, per-sweep JSONL and tool and host details. The
rejected build preserves its diagnostic and object hashes. SHA-256
identities follow.

| Build or file | SHA-256 |
| --- | --- |
| ebi-base | 7520304232c69482af508c9d0a35fd63a963580d558f2e8277f136e2fc5c37bb |
| ebi-trial4 | 4b05f8162e3a72a9f9e129bbfabfdf9feb9cb1d65e9502893150a1e5df1f3112 |
| ebi-trial5 | 2a5b99580edaa190fb5d0fa4824f0d47c388a88d350ee87e536e268e7de6125d |
| ebi-trial6 | ba4dbafbf28a5f8c3a89f6f396b62f909655c07892cd18f03b34d10fd45eda48 |
| ebi-prepolicy | 10fd157d8f761512ddbbf165b31ab62ca13d0b351bec73427694571da4a13907 |
| ebi-final | e6e2f8adbacd2811da4a4aff53e258be07a08a8ab8b7cc45b771eb585891ec29 |
| pilot4.tar.gz | 49c1ffdb6212d623364de3770d90244ef3af556f88520f435e4f5087cf667f18 |
| pilot5.tar.gz | 4b9d1f180aeb40bd132593dd59f2855c4ba409e33a790ae115c3cbd60f52f07b |
| pilot6.tar.gz | 1c5c5074fc9e63c371112e8762eed8ff2e581bb7402d2c8a757feb752a1ed272 |
| pilot7.tar.gz | 4478632b21769ea7439cafcb2f9dc7da3e6c11bf8b4478f7d10197fdfa2b5fde |
| final.tar.gz | cd602ef4e8d7f95102985050946c986e7f0c6db2e7b019b9041822902d254f45 |
| diagnostic-run.tar.gz | 821766976f7c9f689d6969cfa2e0cbfc14400224ffcc160bb773464c1efe678f |
| pairs.csv | a4180effaebf00c0daf9f979a2f42113415f9eb0c1afed901896f93ef72c300d |
| diagnostic.csv | d59ac3eb73daeb0ed94def2fece0da142ada6f2cc9050aa642028fce8138cff6 |
