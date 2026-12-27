# Separate compilation and resource transfers

The [library](../tests/drop_cases/packet.ebi) provides `packet:encode/1`, which transfers ownership of a buffer on success. The [caller](../examples/consumer/packet_client.ebi) passes ownership to `ebi_mem:freeze/1` and exposes only the resulting binary.

Run these commands from the project root with `ebi` on your `PATH`. The first command packages only the checked interface. The second uses it from a different source directory.

```sh
ebi check tests/drop_cases/packet.ebi --emit-interface -o build/library
ebi check examples/consumer/packet_client.ebi -I build/library --dump-core
ebi check tests/drop_cases/packet.ebi --require-interface build/library/packet.ebii
```

To produce native objects, use a build of `ebi` with the native runtime enabled. These commands publish `packet.ebii` together with the native object, then pass the package file explicitly when building the client.

```sh
ebi build tests/drop_cases/packet.ebi --emit-interface -o build/native-library
ebi build examples/consumer/packet_client.ebi build/native-library/packet.ebii -o build/client
cat build/client/packet_client.abi.json
```

The `build/client` directory contains `packet.o`, `packet_client.o`, and their corresponding `.abi.json` files. The checked package includes the source, so this build regenerates the dependency. Link the host against both objects from this batch and a compatible native runtime. Do not add `build/native-library/packet.o` to the link.

Following the [ABI contract](../spec/11-runtime-interop.md), select the `packet_client:main/0` entry with `visibility` set to `external` in the report. Supply a result slot and an execution context. On success, the returned binary should contain the three bytes `45 42 49` in hexadecimal, equivalent to `<<69,66,73>>`. When finished, call `ebi_rt_v1_release_binary` as specified by `payload.release`.

## Exporting functions

- The declaration `-export_ebi([encode/1]).` in [packet.ebi](../tests/drop_cases/packet.ebi) allows the compiler to generate a private implementation in the checked client. The native ABI report gives `encode/1` a `visibility` of `internal` and its result an `ownership` of `transferred`. The host must not call it directly. A handwritten `.hrl` file cannot grant resource permissions.
- In the same example, `encode_binary/1` and `preview/1` use `-export`. Both are `external` when `packet` is the entry module. The host supplies an input binary as a byte pointer and a length and must keep the data valid for the duration of the call. Implementations imported into `packet_client` are for internal use only.
- `--require-interface` checks the current definitions against a previous summary. Equivalent ways of spelling a permission produce the same contract. Even if the return type stays the same, changing the origin of an owner, how a callback is retained, or the required permissions can trigger `E_INTERFACE_CONTRACT`. The diagnostic shows the first pair of differing lines side by side.
- `--dump-core` shows bindings, origins, and permission events. Add `--dump-runtime` to inspect ownership transfers, branches, and exceptional exits.

## Packages and version checks

Both `check` and `build` accept `--emit-interface` and create `<entry-module>.ebii` in the specified output directory. An interface published by `check` alone establishes that the source and contracts passed their checks. A target build may still fail. If the directory already contains that module's native object, ABI report, shared library, or link report, `check --emit-interface` reports `E_OUTPUT_COLLISION`. Use `build --emit-interface` to update them together or choose a different directory.

**The file contains the complete source code for this compilation, including private definitions and all imported headers.** Make sure you can share this material before distributing it. Use a dedicated output directory to avoid mixing these artifacts with files left by earlier builds.

[Rocq verification](../spec/09-proof-erasure.md) rechecks the source in the package. Neither v2 nor v3 currently carries memory proofs. The compiler refuses to publish when `--verify-memory` and `--emit-interface` are used together. The model path must not overwrite a loaded header, source file, or checked interface. It must also leave any `.ebii` retained from a previous batch intact.

The first line of a basic package is `EBI-INTERFACE 2`. The contract version is also 2. Decimal byte counts delimit the entry name, summary, and the filenames and contents under `DEFINITIONS`. The summary records the compiler and contract versions, logical word size, layout ABI, public functions and types, effects, resource permissions, result origins, callback restrictions, generic usage requirements, and proof dependencies. Each checked export and public explicit specialization has an `inferred` line. For example, `inferred "provider:get/0" now=∅ result.call={io} child=∅` means that I/O occurs only when the caller invokes the returned function. Strict comparison accounts for changes in immediate effects, callback dependencies, effects of returned functions, and child process effects. The summary omits diagnostic source locations and IDs assigned during the current analysis.

A batch that requires uninitialized storage, checked buffer inputs, [typed heap objects or update relations](heap-updates.md) starts with `EBI-INTERFACE 3` and retains the base contracts and effects of version 2. The `heap-updates-v1` summary records layouts and updates in the order of declarations, parameters, results, instantiations, and actual operations. Parameters of generic type aliases specify only constraints. Concrete instances have separate entries for identity, width, and alignment. An update summary includes input positions, origins, snapshots, writes the checker can establish, and unchecked calls. The compiler recomputes the summary on load. Reordering record fields without changing the record size, changing the source of an update, or downgrading the v3 header to v2 causes the check to fail. When a rebuild is necessary, update the source modules and affected clients together.

`initialization-v1` lists each uninitialized allocation in order and identifies its heap or arena. `buffer-input-v1` lists the parameter positions where a checked export can accept a handle to a partially initialized buffer. You can pass a buffer that is still being filled to a checked helper using the new format. The compiler retraces the actual reads and writes. The runtime retains initialization information for the same handle generation. For older packages without this capability, the entire buffer must be readable after all arguments have been evaluated and before any ownership transfer. If the compiler cannot establish this statically, the runtime checks it before the transfer. The caller handles cleanup on failure. Repackaging an older module preserves this restriction.

**Retaining a v3 package in the output directory.** If the build recompiles a module in that package, the compiler compares the actual `.ebi` bytes read by the frontend, the `.hrl` headers that the module includes directly or transitively, and copies supplied by imported packages before publication. Even changes to comments or whitespace cause a mismatch. Each copy must include all the headers it depends on. A missing dependency, ambiguous ownership, or conflicting contents block publication. Files with the same name in unrelated modules are unaffected. Regenerate the dependent interfaces and clients together to update them in a single batch. Rebuild in the same output directory. This check does not cover other directories or modules that are already loaded.

Used alone, `--require-interface` checks public contracts. The rules for retaining v2 packages also check contract compatibility. Both allow changes confined to the implementation. The additional v3 file check keeps retained source copies consistent with rebuilt implementations in the same publication directory.

The loader first looks for `.ebi` files. If it finds none, it looks for `.ebii` files in the source and `-I` directories. Definitions inside a package do not trigger further disk searches. When two libraries share a filename, the loader can merge the files only if they are byte-for-byte identical. Different contents trigger `E_INTERFACE_BINDING` before merging, even if the public signatures match.

The consumer reparses and checks all definitions, compares the summaries, and repeats any required Rocq verification. This supports checked private linking, specialization, and proof replay. Checked linking from binaries alone, source authentication, and proof caching across builds are currently unavailable. Use source from trusted providers.

## Upgrading from v1

The old format lacks inference results. Importing a v1 package or comparing it with `--require-interface` produces `E_INTERFACE`. Keep the old compiler and its complete set of artifacts. Rebuild the library and all its clients in an empty directory. This example uses `packet` and `packet_client`.

```sh
ebi check tests/drop_cases/packet.ebi --emit-interface -o build/v2/library
ebi check examples/consumer/packet_client.ebi build/v2/library/packet.ebii --emit-interface -o build/v2/client
ebi build examples/consumer/packet_client.ebi build/v2/library/packet.ebii --emit-interface -o build/v2/client
```

Switch everything over together once the new interface imports successfully, the native build succeeds, and the host passes its acceptance tests. If the upgrade fails, keep using the complete previous batch.

During publication, the compiler holds a lock while comparing checked packages retained in the output root. Conflicting public types, layouts, function contracts, or logical ABIs for the same module trigger `E_INTERFACE_CONTRACT` and leave the old artifacts intact. The compiler performs this check even when rebuilding a single module. A standalone `.o` file has no checked contract to compare, and the scan excludes other directories. Rebuild all dependencies in one batch before publication.

<a id="transfer-cost"></a>

## Cost of a direct transfer

Reuse `build/library/packet.ebii` from the first `check` command. Build [relay.ebi](../examples/consumer/relay.ebi) with a toolchain that has the native runtime enabled.

```sh
ebi build examples/consumer/relay.ebi -I build/library --allocation-report -o build/relay
cat build/relay/relay.allocation.json
```

`deliver/1` declares `zero_alloc`. Under `transfers`, find the entry with `module` set to `relay` and `function` set to `deliver`. Cross-check it against `relay.abi.json` from the same batch.

| Field | Evidence in this example |
|---|---|
| `input`, `destructor_inputs` | `1` and `[]`. The function returns its first argument directly and has no other inputs to destroy. |
| `evidence` | `LLVM IR before/after and x86-64 ELF`. The compiler checked the IR before and after optimization and the machine code. |
| `transfer` | The counts for `gc_heap_words`, `native_allocations`, and `payload_bytes_copied` are all 0 for the transfer itself. |
| `whole_function` | All three counts are also 0 for the entire `deliver/1` function in this example. They exclude its caller, `main/0`. |

The function body may bind the same input directly to fresh variables, as in `deliver(B) -> X = B, Y = X, Y.` If the variable on the left is already bound, the match can fail. This rule then cannot eliminate the exceptional path. If another input requires destruction, costs in `whole_function` may be `null`. Treat these costs as unknown. When a mandatory contract lacks the required evidence, the build must fail before publication. The [direct transfer tests](../tests/transfers.py) cover input transfers, destruction, and allocation failures.

## Handwritten headers and external values

A return type in a handwritten `.hrl` provides only a hint about ordinary type compatibility. Even when the header declares the return value of `ext:pos/0` as the constant `0`, check the actual value before using it as an index.

```erlang
case ext:pos() of
    I when is_integer(I), I >= 0, I < 1 -> index([ok], I);
    _ -> bad_index
end
```

The guard establishes a fact only about this evaluation. Aliases, checked functions that forward the value directly, and fixed field projections can preserve that evidence. If you replace `index([ok], I)` with `index([ok], ext:pos())`, the second call needs its own check. Trace the value's origin with `--dump-core` and see the [external value tests](../tests/origins.py).

Values placed in tuples, lists, vectors, or maps must still satisfy the declared index bounds individually. For example, the list in `{ok,[N]}` has length one, but its element fails to satisfy `ebi:fin(N)`. In `#{key => I, K => J}`, if `K` might equal `key`, both values must meet the requirements for that field. Checking only `I` cannot guarantee which value a later read will return. See the [field projection tests](../tests/fin_projections.py) for more examples.
