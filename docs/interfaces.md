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

## Comparing a contract across modules

A [checked call](../spec/11-runtime-interop.md#module-contracts) uses the defining module's signature and private aliases. A local function with the same name and a different arity remains available after an `-import`. A caller can use exported type names and must respect the same type, effect and permission checks through source files and through `.ebii` packages.

For example, changing `-spec take(#{id => byte()}) -> ok.` to `-spec take(#{id := byte()}) -> ok.` rules out callers that pass `#{}`. The reverse change also changes the strict contract. Summary comparison retains these field requirements inside aliases and function types. Reordering distinct map constraints preserves their meaning. Native record identity, field order and storage widths remain significant even when a field's readable values have been narrowed.

A generic export inherits [usage requirements](../spec/05-ownership.md#generic-ownership) from the functions it calls. If `relay(S)` passes `{tag, X}` to a private helper requiring a copyable tuple and `X` has type `S`, the summary includes `usage S requires Copy`. Changing the helper can therefore change the exported contract. Rebuild affected packages and their consumers when an earlier summary omits a required capability and the checker reports `E_INTERFACE_CONTRACT`.

An entry such as `owner "mid:relay/1" result.2/2[chosen] from argument 1.1/2` means that the second field of the returned pair tagged `chosen` can carry the first field of argument 1, also a pair. The compiler follows transfers through checked helpers and records every possible source it infers for each result position. A recursive call can contribute several sources. These entries describe ownership already checked in the function body. The native transfer and cleanup checks still run independently.

Rebuild producers and their dependents together when upgrading to `type-origin-format 2`. Import, `--require-interface` and publication alongside a retained dependent compare the same encoding. A unary type application records its constructor and argument alongside its expansion. For example, changing `bind_result:result(i32())` to `bind_redirect:result(i32())` changes the selected `bind/2` even though the alternatives and their layouts are identical. The package envelope versions remain unchanged.

Checked callbacks record their source argument and field, where they are forwarded, the upper bound on calls, and how they are stored or returned. The checker also records [payload requirements and closure ownership](contracts.md#reading-callback-permissions). Switching from the second field of `{left,X}` to the second field of `{right,X}` changes the recorded path. Renaming `X` alone preserves it. The consumer rebuilds the concrete callback and resource checks from the package source. Rebuild producers and clients together when their summaries predate these relations.

**Known limitation.** `--require-interface` can miss a change between differently named type constructors with identical expanded shapes, such as `bind_result:result(i32())` and `bind_redirect:result(i32())`. These constructors can dispatch to different implementations. Inspect the selected constructor and rebuild dependents when changing such a result type.

## Packages and version checks

Both `check` and `build` accept `--emit-interface` and create `<entry-module>.ebii` in the specified output directory. An interface published by `check` alone establishes that the source and contracts passed their checks. A target build may still fail. If the directory already contains that module's native object, ABI report, shared library, or link report, `check --emit-interface` reports `E_OUTPUT_COLLISION`. Use `build --emit-interface` to update them together or choose a different directory.

**The file contains the complete source code for this compilation, including private definitions and all imported headers.** Make sure you can share this material before distributing it. Use a dedicated output directory to avoid mixing these artifacts with files left by earlier builds.

[Rocq verification](../spec/09-proof-erasure.md) rechecks the source in the package. Versions 2 and 3 carry no memory request. Version 4 adds a [mandatory replay request](#memory-replay) when publishing with `--verify-memory` or re-exporting another protected package. The model path must not overwrite a loaded header, source file, or checked interface. It must also leave any `.ebii` retained from a previous batch intact.

The first line of a basic package is `EBI-INTERFACE 2`. The contract version is also 2. Decimal byte counts delimit the entry name, summary, and the filenames and contents under `DEFINITIONS`. The summary records the compiler and contract versions, logical word size, layout ABI, public functions and types, effects, resource permissions, result origins, callback restrictions, generic usage requirements, and proof dependencies. Each checked export and public explicit specialization has an `inferred` line. For example, `inferred "provider:get/0" now=∅ result.call={io} child=∅` means that I/O occurs only when the caller invokes the returned function. Strict comparison accounts for changes in immediate effects, callback dependencies, effects of returned functions, and child process effects. The summary omits diagnostic source locations and IDs assigned during the current analysis.

A batch that requires uninitialized storage, checked buffer inputs, [typed heap objects or update relations](heap-updates.md) starts with `EBI-INTERFACE 3` and retains the base contracts and effects of version 2. The `heap-updates-v1` summary records layouts and updates in the order of declarations, parameters, results, instantiations, and actual operations. Parameters of generic type aliases specify only constraints. Concrete instances have separate entries for identity, width, and alignment. An update summary includes input positions, origins, snapshots, writes the checker can establish, and unchecked calls. The compiler recomputes the summary on load. Reordering record fields without changing the record size, changing the source of an update, or downgrading the v3 header to v2 causes the check to fail. When a rebuild is necessary, update the source modules and affected clients together.

For a generic function that allocates a `cell(A)` internally, the entry `parameter="A" abi=cells-v2` preserves the obligation on the caller. A [client](../tests/update_contracts.py) that selects `A = u64()` records `identity=u64 shape="8" bytes=8 align=8 offsets=[] abi=cells-v2` at its call. Selecting the same definition as a callback for `i16()` creates a separate reference entry with `shape="h"`. The use sites retain these choices even when the argument and result types are scalars. The provider's summary remains independent of the clients. Rebuild all packages containing an older cell descriptor from source.

A checked library can publish a [generic cell operation](../spec/04-numbers-layout.md#cell-layout) and its private helpers without a sample caller. The package includes the source and its storage obligations. No generic cell access is emitted. Each client supplies and checks the full payload type at each use, including uses through statically resolved function references.

`initialization-v1` lists each uninitialized allocation in order and identifies its heap or arena. `buffer-input-v1` lists the parameter positions where a checked export can accept a handle to a partially initialized buffer. You can pass a buffer that is still being filled to a checked helper using the new format. The compiler retraces the actual reads and writes. The runtime retains initialization information for the same handle generation. For older packages without this capability, the entire buffer must be readable after all arguments have been evaluated and before any ownership transfer. If the compiler cannot establish this statically, the runtime checks it before the transfer. The caller handles cleanup on failure. Repackaging an older module preserves this restriction.

**Retaining a v3, v4 or v5 package in the output directory.** If the build recompiles a module in that package, the compiler compares the actual `.ebi` bytes read by the frontend, the `.hrl` headers that the module includes directly or transitively, and copies supplied by imported packages before publication. Even changes to comments or whitespace cause a mismatch. Each copy must include all the headers it depends on. A missing dependency, ambiguous ownership, or conflicting contents block publication. Files with the same name in unrelated modules are unaffected. Regenerate the dependent interfaces and clients together to update them in a single batch. Rebuild in the same output directory. This check does not cover other directories or modules that are already loaded.

For v2 and v3, `--require-interface` checks public contracts. The rules for retaining v2 packages also check contract compatibility. Both allow changes confined to the implementation. The additional v3 file check keeps retained source copies consistent with rebuilt implementations in the same publication directory.

The loader first looks for `.ebi` files. If it finds none, it looks for `.ebii` files in the source and `-I` directories. Definitions inside a package do not trigger further disk searches. When two libraries share a filename, the loader can merge the files only if they are byte-for-byte identical. Different contents trigger `E_INTERFACE_BINDING` before merging, even if the public signatures match.

The consumer reparses and checks all definitions, compares the summaries, and repeats any required Rocq verification. This supports checked private linking, specialization, and proof replay. Checked linking from binaries alone, source authentication, and proof caching across builds are currently unavailable. Use source from trusted providers.

<a id="memory-replay"></a>

## Replaying a checked memory contract

Use the [full Rocq and Iris toolchain](rocq.md) to publish a checked definition and recheck it against the same source.

```sh
ebi=build/ri-iris/ebi
"$ebi" check tests/rocq/local_size.ebi --verify-memory tests/rocq/local_size.memory \
    --emit-interface -o build/reserve
"$ebi" verify tests/rocq/local_size.ebi \
    --require-interface build/reserve/local_size.ebii --dump-core
```

The second command reconstructs the request even without a manifest argument. Look for `rocq verified memory reserve-v1 local_size:reserve/1`. The compiler also checks the cleanup after erasure. Removing the proof tools makes the second command fail.

For a single request, the first line of the package reads `EBI-INTERFACE 4`. The entry name and base summary keep their existing length framing. The next two lines read `PROOF-SEMANTICS 1` and `MEMORY-CONTRACT 1`. Three length-prefixed fields specify the base version (2 or 3), the canonical selection and the binding. The binding includes the operation's position within the function, theorem, word width and scope. The complete source closure follows under `DEFINITIONS`.

Only ordinary or checked exports in the package can be selected. Importing the package from a library search directory, requiring it against source, or re-exporting it all require a fresh check. The compiler resolves new value numbers for the current batch. The [replay tests](../tests/rocq_memory_interfaces.py) demonstrate this by adding callers before the original definition. Identical requests share one verification. Distinct entries are verified together. The compiler rejects conflicting requirements for the same entry. The package cannot supply proof evidence or grant a native guarantee.

A rebuild that retains a protected package must preserve the source and replay requirements for every overlapping module. A full rebuild can move the source operations and add new requirements. It must recheck all earlier template and function pairs. A failed check or attempted downgrade leaves the previous release intact.

### Multiple memory contracts

```sh
"$ebi" check tests/rocq/write_at.ebi tests/rocq/read_at.ebi \
    --verify-memory tests/rocq/write_at.memory --verify-memory tests/rocq/read_at.memory \
    --emit-interface -o build/checked-ranges
"$ebi" verify tests/rocq/write_at.ebi tests/rocq/read_at.ebi \
    --require-interface build/checked-ranges/write_at.ebii --dump-core
```

With at least two distinct selections the package uses `EBI-INTERFACE 5`. The fields through the base version are unchanged. A framed decimal count and that many framed selection and binding pairs precede `DEFINITIONS`. The compiler sorts by the canonical manifest lines. In this example the kernel checks `ebi_memory_read_at_1` and `ebi_memory_write_at_2`. Reversing the two options yields the same declarations. The [batch regression](../tests/rocq_memory_batch.py) also checks mixed allocation and storage templates, multiple uses of one template and a shared dependency.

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

<a id="host-integer"></a>

### Supplying an integer from a native host

With the [proof tools](rocq.md) available, build either original index guard with a synchronous external source.

```sh
build/ri-iris/ebi build tests/repair/cases/precise.ebi \
    --host-integer ext:pos/0 --emit-llvm -o build/guard
```

The host defines `extern "C" uint32_t ebi_host_integer_v1_3_ext_pos_0(__int128 *out)`. Write a signed integer to the live slot on success and return zero. Any other return code causes `abi_mismatch` and leaves the caller's result unwritten. The adapter must return synchronously and cannot retain the slot or unwind through the call. The [native driver](../tests/llvm_host_integer/driver.cpp) exercises both success and failure.

The object exposes `ebi_7_precise_main_0` with a 32-bit atom result. Look up the IDs for `ok` and `bad_index` in the object's `atoms` table. Even though the handwritten header says `0`, only an actual zero selects `ok`. See `host_calls` for the selected symbol and each source site. The compiler checks the external reference and reproduces the generated object and reports before publication. There is no general dynamic foreign-call ABI. This adapter is available for one zero-argument target in a context-free build.
