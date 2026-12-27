# Four native benchmarks and semantic comparisons

This page covers the fixed V1.1 reference suite and the checks on Ebi's native semantics. See the [LLVM AOT comparison](native/README.md) for target artifacts, separate Rocq tests, and instructions for paired measurements with C++.

## Standalone C++ reference

The suite recreates the four input sets from `ebi-native-review-probes` using the performance methodology and original experiments. Python 3.10 or later can generate the expected answers independently. On Linux x86-64 System V, a C++20 program also runs the cases. These checks establish the reference answers and logical work for each case. The Ebi AOT artifacts, final instructions, timings, and allocations require separate verification under V1.5–V1.8.

Run these commands from the repository root. Use a new directory for `--emit`.

```sh
python3 -B benchmarks/verify.py --emit build/reference --report build/reference/report.json
cmp build/reference/expected.txt build/reference/actual.txt
python3 -B benchmarks/verify.py --cxx g++-15
ctest --preset clang -R '^benchmark_reference$'
```

The default compiler is `CXX` if set, otherwise `clang++-21`. The reference kernels use `-O3 -fno-fast-math -ffp-contract=off`. The script compiles a second version with `EBI_REFERENCE_TRACE`, compares the answers from both versions, and checks the counts. It exits with a nonzero status if the compiler is missing or any result differs. For data alone, use `python3 -B benchmarks/verify.py --fixtures-only --emit build/fixtures`. This run does not count as a successful C++ check.

## Fixed data and units of work

Starting from seed `0xeb115`, `vectors.py` generates variable inputs using `(1664525 × x + 1013904223) mod 2³²`. Each case occupies one ASCII line with unsigned decimal integers, single spaces, and an LF terminator. The files `names.txt`, `input.txt`, and `expected.txt` match the original package byte for byte. Their SHA-256 digests are fixed in `verify.py`. Every run checks all 379 rows, including the final newline.

| Input format | Expected result and checks | Denominator |
|---|---|---|
| `layout` × 1 | `24 8 0 8 16 20 22` gives the struct size, alignment, and five field offsets. The stride is 24. The C++ function takes a const reference and returns an unsigned 128-bit integer | One layout query |
| `order id price quantity flags side` × 38 | The five fields have types u64, u64, u32, u16, and u8 in order. Widen the operands, compute price × quantity, and report the high and low 64 bits | Per order |
| `sum n x…` × 39 | Widen each u32 before accumulating into a u64. Integer arithmetic verifies the sufficient length bound of 4294967297 without allocating a huge array | For nonempty input, n elements and 4n useful bytes. For empty input, one call |
| `dot n m x… y…` × 289 | Raw binary32 bits. Compare lengths, then check both arrays for finite values in order. Starting from positive zero, round each multiplication and addition separately to nearest, ties to even. Stop at the first error and report `length`, `nonfinite`, or `badarith` | For a successful nonempty input, n pairs of elements. For empty input or an error, one call |
| `parse cap len b…` × 12 | Check `header`, `limit`, and `truncated` in that order. On success, return `ok 2 payload_length consumed_length remaining_length` and check that the view points to offset 2 in the original input | Per frame. Paths that read only the header exclude payload length from bandwidth calculations |

Python represents finite binary32 values in units of 2⁻¹⁴⁹ and exact products in units of 2⁻²⁹⁸. It uses integer division for both rounding decisions. Hand-picked edge cases cover subnormals, negative zero, rounding ties, and counterexamples to reassociation and fusion. The error names are specific to the test protocol.

Additional checks have separate counts. In `batch.txt`, `batch 38` precedes all the orders above in their original order. Processing one at a time gives `41329693245 1679081825437976895` as the high and low halves of the sum modulo 2¹²⁸. Twelve malformed inputs exercise out-of-range values for each of the five fields, negative numbers, count mismatches, invalid bytes, and unknown commands. These cases check only the C++ driver's input boundary.

## Reports and evidence

The `--report` option writes JSON in the `ebi.reference.v1` format. CTest writes `benchmark-reference.json` in the build directory.

- `status` is `fixtures-only`, `passed`, or `failed`. On failure, `error` gives the reason. The `build` section records the compiler, target, options, source paths and hashes, and sizes and hashes of both executables.
- Each row in `cases` corresponds to one row of the original data. The report lists `batch` separately. Each row records the operation, path, expected and actual answers, unit, denominator, and two measures of work. The generator supplies `expected_work` and the instrumented C++ program supplies `observed_work`. The corresponding `trace.txt` lists the counts of floating-point values checked, multiplications, additions, and header bytes read, in that order. These counts distinguish overflow during multiplication from overflow during accumulation in the dot product.
- `ebi.cost_evidence` stays `unknown`. Unmeasured fields use `null`. The reference counts describe logical operations only. They cannot establish the number of instructions executed after optimization, the actual amount copied, or Ebi's allocation costs. Identical view pointers also cannot establish that no copy occurred along the way.

Before [timing the two implementations](native/README.md), confirm that the final artifacts on both sides perform the same work. Keep data generation, instrumentation, the text protocol, and external validation outside the timed region. Report the kernel, entry checks, wrappers, FFI, snapshots, and end-to-end service separately. For each result, retain the version, source, path, artifact stage, raw samples, unit, and denominator. Distinguish proofs, upper bounds, measurements, and unknowns. Use only the fixed optimized C++ build for external comparisons with Ebi. The paired median threshold of 1.05 triggers a regression investigation only when comparing Ebi versions.

## Check native Ebi semantics

[`llvm_aot`](../tests/llvm_aot.py) compiles the four modules in [`ebi/`](ebi/) at both `-O0` and `-O3`, then links and calls the native objects. Each optimization level must match all 379 rows and the additional batch checksum. The script `verify.py` generates the fixed inputs and expected answers. The native entry points receive only the inputs. See [machine numbers and checked conversions](../docs/numbers.md) for the arithmetic rules.

```sh
cmake --preset llvm
cmake --build --preset llvm -j 2
ctest --preset llvm -R '^(benchmark_reference|llvm_aot)$'
```

- For `bench_order:value/1`, the checks compare the offsets of all five fields, size, alignment, and stride across Typed Core, the native ABI, and the host struct. For the batch, the host calls the same entry point once per order and computes the checksum modulo 2¹²⁸. Native records store neither the tag nor the field count. Before conversion, [host input checks](native/controls.py) reject incorrect tags, missing fields, and out-of-range values in any of the five fields, including `side`, which the multiplication does not use. This prevents truncation when passing arguments.
- `bench_sum:sum/1` reads complete u32 elements from a nonzero offset. The host rejects an incomplete three-byte input before converting the length to an element count. `bench_f32:dot/2` checks lengths before inspecting the floating-point bits. On failure, the test checks for `length`, `nonfinite`, or `badarith` and confirms that the result slot is unchanged. On success, it compares the binary32 answer bit for bit.
- `bench_parse:parse/2` is available only to checked callers. Through a hidden entry point, the test checks the start address, contents, length, and remainder of the view, then repeats the check at a nonzero starting offset. The host rejects negative capacities before converting to `usize`. A returned pointer equal to the source address plus 2 establishes only that the delivered view points into the original storage. The full cost of copying still requires independent tracking.

Each successful run writes an `ebi.aot.v1` report to `build/llvm/aot-evidence/results.json`. Both `builds.O0` and `builds.O3` contain the complete answers, comparison results against C++, and hashes of the source, Core, IR, objects, and reports. Tool versions, commands, and input hashes accompany the report. `expected_work` describes the logical work. The uninstrumented native kernels leave `observed_work` as `null`. See [paired native measurements](native/README.md) for timing results.
