# Ebi source propositions and Rocq verification

The [RI0 regression suite](../../docs/rocq.md#testing) uses [54 source programs](cases/) and [expectations.json](expectations.json) to pin each program's SHA-256 digest, obligations, diagnostics, and model values. Every case must preserve the original bindings, branch order, and premises. Inference may use normal forms. The proof model must reflect the original proposition.

## M01 source replay

Run these commands from the repository root with a [compiler configured for Rocq](../../tools/rocq/README.md). The second line selects the prover explicitly. The other commands use the compiler defaults. Set `EBI_ROCQ` and `EBI_ROCQCHK` to specify absolute paths to the tools.

```sh
EBI="$PWD/build/ri-pure/ebi"
python3 -B tests/verification/check.py "$EBI" --prover rocq --quick
python3 -B tests/verification/check.py "$EBI" --jobs 3 --out build/m01-rocq
python3 -B tests/verification/recheck.py build/m01-rocq
```

`--out` requires a new directory and saves the source files, Rocq models, standard output, diagnostics, and `report.json`. Without this option, the script uses only a temporary directory.

| Scope | Expected results for each normalization cache setting |
|---|---|
| `--quick` | `plus_r` and `plus_auto` pass, including the model value checks. The compiler rejects `plus_l`, `one`, `at_mul`, `at_mul_total`, `prem_nm`, and `prem_mn` at the expected locations. |
| Full suite | 22 cases pass and 32 are rejected. The suite compares 92 original obligations and 34 diagnostic locations. It also checks that `--model` returns `42` for 7 total `main/0` functions. |

[check.py](check.py) independently maps declarations to the original programs and the fixed set of expected goals. It checks each entry against `--dump-core` and `--emit-rocq`. Cases with `fin(N) | fin(M)` must preserve both branches of the disjunction in definitions and at call sites. The compiler must reject an explicit request to prove `0 + N = N` by reflexivity at the original operation. On success, the script checks total functions, proof declarations, source locations, line numbers, and empty axiom lists. On failure, it still checks the original propositions, operator locations, and diagnostics. Unrelated errors or leftover evidence of success fail the test. Both cache settings must produce identical model contents and evidence.

[recheck.py](recheck.py) rechecks a complete saved run offline. Add `--baseline DIR` to compare verdicts, evidence, and 108 models against another complete run. Recompilation and kernel rechecking are still required.

## Source verification, native publication, and failure regressions

These commands use the full Iris toolchain and a configuration with the native runtime enabled by default. Adjust the first three lines if you installed the tools elsewhere.

```sh
EBI="$PWD/build/ri-iris/ebi"
export EBI_ROCQ="$PWD/build/rocq/bin/rocq"
export EBI_ROCQCHK="$PWD/build/rocq/bin/rocqchk"
python3 -B tests/verification/milestone.py "$EBI" --out build/first-evidence
build/ri-iris/test_rocq_memory --kernel build/first-evidence/cleanup
python3 -B tests/verification/audit.py "$EBI"
python3 -B tests/verification/audit.py "$EBI" --iris
python3 -B tests/rocq_reserve.py "$EBI" --out build/reserve-proof
ctest --preset iris -R '^(iris_llvm_reserve|iris_storage|iris_cell_replace|rocq_publication|rocq_erasure)$'
```

- [milestone.py](milestone.py) saves commands, source files, models, audit modules, kernel reports, original obligations, diagnostics, hashes of published artifacts, and timings for four arithmetic cases and two capacity cases. The output directory must have identical contents before and after a failure.
- [audit.py](audit.py) replaces artifacts, functions, theorems, assumptions, or reports between tool invocations. It also simulates tool failures and timeouts. With `--iris`, it weakens the capacity contract to a proposition that always holds. The compiler must reject it at the allocation site.
- [rocq_reserve.py](../rocq_reserve.py) checks the requested size, return value, cleanup on success, failure paths, and publication rollback. [rocq_native.py](../rocq_native.py) links the generated objects separately against the production and test runtimes. Under the same quota, the host observes differences in capacity, injects a one-time allocation failure, and confirms that other live data and the quota remain intact.
- [rocq_storage.py](../rocq_storage.py) compares the memory model, operation locations, and native ABI. Use `--replace` to select whole-value replacement cases. Source proofs and LLVM link checks each retain their own scope. With the native resource runtime disabled, the capacity and storage tests use `--proof-only` to skip the object and execution checks that require that runtime.
- [rocq_publication.py](../rocq_publication.py) covers conflicts and failures when publishing models, `.ebii` files, objects, and ABI reports together. [rocq_erasure.py](../rocq_erasure.py) checks that side effects survive erasure and verifies the order in which the native host actually receives messages.

## Independent mathematical models

In [Counterexamples.v](Counterexamples.v), `Bounds` checks counterexamples to using a single branch's upper bound, and `UnionChecks` checks disjunctive membership conditions. These two independent verification runs count separately. All 22 calls to `Print Assumptions` should report that the declarations are closed. `rocqchk` should list no axioms. Only the independent tests for invalid reflexivity proofs and illegal calls use `Fail`.

```sh
python3 -B tests/verification/models.py pure
python3 -B tests/verification/models.py iris
python3 -B tests/verification/models.py storage
```
