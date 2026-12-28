# Cross-module calls with LTO and PGO

This benchmark compares six Ebi builds on Linux x86-64. The C++ host calls
[`shipment:quote/2`](shipment.ebi) directly. Its Ebi implementation calls the public
[`freight:fee/2`](freight.ebi) entry. Both modules use scalar arguments and a caller-owned
result slot. Each row below runs once without and once with profile-guided optimization
(PGO).

| Link mode | Ebi options | Objects linked into the host |
|---|---|---|
| Ordinary | `-O3` | Both `.o` files |
| ThinLTO | `-O3 --lto thin` | Both `.lto.obj` files |
| Full LTO | `-O3 --lto full` | `shipment.lto.obj` |

## Run

Use Python 3.10 or later, a native Ebi compiler, Clang 21.1, LLVM 21.1 tools and the
matching compiler-rt profile archive. Set `PROFILE_RT` to the archive path if your
installation keeps it outside Clang's resource directory. From the repository root,
run the following smoke check.

```sh
PROFILE_RT=${PROFILE_RT:-"$(clang++-21 -print-resource-dir)/lib/linux/libclang_rt.profile-x86_64.a"}
python3 -B benchmarks/native/pgo/measure.py \
  --ebi build/native/ebi --cxx clang++-21 \
  --objdump llvm-objdump-21 --profdata llvm-profdata-21 \
  --runtime "$PROFILE_RT" --output build/pgo-comparison --smoke
```

The driver pins itself and its children to the lowest logical CPU in the current
affinity mask. Pass `--pin N` to choose another available CPU. Smoke runs use a
temporary subdirectory of `--output` and clean it up after printing the summary.
For the full run, omit `--smoke` and choose a new or empty output directory. Use
a quiet machine and retain the output directory for each comparison.

| Run | Training calls per link mode | Evaluation calls per build per round | Rounds |
|---|---:|---:|---:|
| Smoke | 32,768 | 65,536 | 2 |
| Full | 1,048,576 | 4,194,304 | 16 |

## What the driver checks

The driver compiles the host once with `-fno-lto`. It checks both modules' ABI
reports and uses the exact LTO object list for each optimized link. For each mode
it builds a separate `--profile-generate` group, links the LLVM profile runtime
with `-Wl,-u,__llvm_profile_runtime` and runs the training workload. It merges the
raw counts with `llvm-profdata`, rebuilds with `--profile-use` and checks the
profile identity, digest and observed functions. Ordinary objects can contain a
private copy of the imported function. Its counts can leave the separately exported
`fee` entry unobserved. See the [profile contract](../../../spec/11-runtime-interop.md#profile-guided-optimization).

The host generates a fresh order for each call. Approximately 31 in 32 orders
contain fewer than 1,024 units and use a flat fee. Larger orders also divide the
unit count by capacity. Different seeds drive training and evaluation. Training
pairs have opposite unit and capacity parity, while evaluation pairs have matching
parity, so the two sets are disjoint.

Each evaluation round shuffles the six builds and gives each a fresh process with
the same input seed and call count. Before timing, the host checks zero capacity on
both sides of the branch, the unchanged result on failure, a null result pointer
and 4,096 warmup calls. The timed loop loads inputs, calls Ebi and stores the
statuses and results. The driver checks the linked disassembly for a direct call
inside a loop between clock reads. After timing, the host checks every result
against an independent calculation. The driver compares row counts, large-order
counts and input and output hashes across each round.

## Read the results

`results.json` records tool paths and versions, CPU information, build and link
commands and wall times, source and artifact sizes and SHA-256 digests, training
records, run order, seeds and raw batch timings. Each mode retains its raw and
indexed profiles, `profile.txt` with counter values, and `plain`, `generate` and
`use` directories with compiler output, the linked executable and `linked.asm`.

The summary reports median nanoseconds per call. The JSON also includes the median
absolute deviation. The paired time ratio is the median of per-round elapsed time
divided by the elapsed time without PGO in the same link mode. A ratio below one
indicates a shorter measured batch. Build and link times cover the selected
executable's Ebi build and host link separately. Host compilation, instrumentation
and training costs have their own records. These measurements describe this
workload and establish no release threshold.
