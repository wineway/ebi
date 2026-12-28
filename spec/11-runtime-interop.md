# 11 LLVM AOT, runtime, and interoperability contracts

[Specification](README.md) · [Previous — Library interfaces](10-library.md) · [Next — Grammar index](12-grammar.md)

This chapter draws on `approved-plan.md`, section 1 (lines 5–11), section 2 (lines 537–569), section 3 (lines 922–944), section 4 (lines 957–1032, 1085–1102), section 5 (lines 1329–1523), and section 6 (lines 1643–1661, 1683–1702). LLVM AOT is the only code generation backend. The V1.5 prototype, the V1.8 delivery targets, and the V3 standalone runtime have separate acceptance criteria. A target can claim only the capabilities supported by its actual implementation, ABI, and evidence.

## Source checks, builds, and host execution

`check`, `verify`, and `build` first run the same static checks and complete [Rocq verification](09-proof-erasure.md#rocq-iris) as needed. After proof erasure, `build` generates LLVM IR from the same read-only runtime representation, lays out data for the target, generates machine code, and verifies the artifacts. Passing the front-end checks alone does not establish that a program is ready for native delivery. If the compiler lacks a required capability, supporting evidence, or a compatible runtime, it must identify the target, the reason, and the relevant source locations. It must preserve numeric semantics, keep objects that require stack allocation on the stack, and uphold the full contract.

| Command or option | Requirements |
|---|---|
| `check` | Check the source program and imported contracts. `check --emit-interface -o DIR` can publish a checked interface separately without generating native object files. |
| `verify` | Report verification results after checking the program. `--model` can compute [model values for supported total functions](09-proof-erasure.md#model). |
| `build` | By default, publish each module's relocatable ELF `.o` and `.abi.json` directly to `out/`. `-o DIR` selects another output directory. `--emit-interface` can also emit `.ebii` in the same build. |
| `-I DIR`, `--require-interface FILE` | The first option adds a search path for source files, `.ebii`, and `.hrl`. The second rechecks public contracts against the specified `.ebii`. |
| `--backend llvm`, `--llvm-target linux-x86_64` | Select the default backend and the currently registered target explicitly. Reject other names. |
| `-O0` through `-O3` | Select one optimization level. The default is `-O2`. For a given ABI, preserve argument and result representations and observable semantics. |
| `--cpu native`, `--cpu dispatch` | Use features of the matching local host, or select a [version of a verified integer reduction](#cpu-dispatch) at execution time. The default remains baseline x86-64. |
| `--cpu-limit baseline`, `--cpu-limit avx2`, `--cpu-limit avx512` | Set the highest version to generate with `--cpu dispatch`. The default limit is `avx512`. The limit cannot enable a feature that the execution environment lacks. |
| `--profile-generate`, `--profile-use FILE` | Train and apply [profile-guided optimization](#profile-guided-optimization). |
| `--lto thin`, `--lto full` | Build [link-time optimized host objects](#link-time-optimization-for-ordinary-host-objects) for a group of modules. |
| `--no-gc-budget N` | Supply a positive decimal instruction budget for each [fixed-layout host entry](#fixed-layout-entry-contracts) requiring `no_gc`. Reject a missing, insufficient or unused budget. |
| `--emit-llvm`, `--emit-asm` | The first option also saves LLVM IR before and after optimization (`.before.ll` and `.ll`). The second also saves assembly (`.s`). |
| `--link-runtime FILE` | Request [controlled linking and a trial load before publication](#updates). The applicable target, module, and runtime requirements must be met. |
| `--verify-only` | Recheck an existing build in place. Specify `--link-runtime`, `--lto`, `--profile-generate` or `--profile-use` with the same inputs and options used for publication. Accept this flag once, on `build` only. |
| `--standalone` | With `--link-runtime FILE`, build a [standalone executable](#standalone-execution) for the entry module. |
| `--host-integer MODULE:FUNCTION/0` | Select one synchronous [host integer import](#host-integer) explicitly for the current native build. |

If the output directory already contains a native object, ABI report, shared library, or link report for the same module, `check --emit-interface` must report `E_OUTPUT_COLLISION` and preserve the previous batch. Use `build --emit-interface` to update the interface and native artifacts together, or publish the interface separately to another directory.

The host selects externally available symbols from the `.abi.json` files in the same batch and links the object files and any required runtime. The current native ABI uses System V x86-64. Each entry point returns an `i32` status code. The caller supplies a result slot. If `resource_context` is true, the caller must pass a compatible execution context for its exclusive use immediately after the result slot. Arguments follow in declaration order. The host interprets the status using `status`, `atoms`, and the entry point's return convention. It may read the payload only on the corresponding success path. Resumable waits must follow the applicable resumption protocol. The caller must supply valid memory that remains live for the required duration. The result slot must not overlap input storage. Checking value ranges cannot replace checks on address validity and the execution environment.

**Observable consistency.** Compare executions of the same source across optimization levels, scalar and vector implementations, and different legal stack paths. For deterministic programs, hold the inputs, logical word size, observable layout assumptions, logical quotas, available stack space, external responses, and controllable fault points constant. Return values, exception classes and reasons, observable events, explicit allocation rules, and the number and order of cleanup operations must all agree. Concurrent programs may follow different schedules. They must still preserve message ordering, selective receive, process isolation, yielding, and exit semantics. Differences in physical memory pressure can change allocation outcomes. The specified failure results, rollback, and cleanup rules still apply.

### CPU dispatch

The first Linux x86-64 profile accepts relocatable builds without a process context at `-O2` or `-O3` with loop versioning enabled. The batch must contain a verified unsigned reduction whose safe length bound is at least 64. Use the same checked reduction as the ordinary build, including the original path for nonzero initial values and inputs beyond the proven bound. A different name or argument order cannot change eligibility. Keep all other functions, including strict floating-point operations, on the baseline target. Reject incompatible options and preserve the previous batch on failure.

A reduction of fewer than 64 elements takes the baseline path without reading or initializing the dispatch cache. For longer inputs, a private dispatcher selects once per reduction call outside the loop. The short and long paths must forward the same result slot, slice, initial index and accumulator. The short call can inline the baseline computation when inlining is enabled. Keep separate implementations for the longer path. All callers of the loaded module must have a common, stable set of available CPU features. On first use check the execution CPU, OS support for extended register state, and the configured limit. A missing prerequisite selects a lower version. Never execute XGETBV without OSXSAVE. AVX2 requires SSE3, SSSE3, SSE4.1, SSE4.2, POPCNT, XSAVE, OSXSAVE, AVX, AVX2 and enabled XMM and YMM state. AVX-512 additionally requires FMA, F16C, AVX-512F and enabled opmask, high ZMM and upper register state. Concurrent calls must observe the same selection. No instruction from an unselected version may be required to run the baseline.

For each module with eligible loops, the ABI and optimization reports include `cpu_dispatch`. Its `minimum_length` gives the dispatch threshold in elements and `limit` names the ceiling. The field `kernels` lists each original `symbol` and the generated `baseline`, `avx2` and `avx512` symbols up to that ceiling. Its `selector` names an additional host query with signature `uint32_t selector(void)`. The query returns the shared runtime choice for inputs at or above the threshold, numbered 0, 1 and 2 respectively. It has no Ebi source binding. The ABI for calling an Ebi entry and the rules for input lifetimes, result slots, bounds and overflow remain unchanged.

### Link-time optimization for ordinary host objects

The first link-time optimization (LTO) profile accepts `--lto thin` and `--lto full` for a Linux x86-64 object build with a baseline entry at `-O2` or `-O3`. Supply at least two modules and a real cross-module call to an ordinary public scalar entry in the same batch. Every imported symbol must have exactly one compatible definition. Context-dependent code, host adapters, additional target contracts and unchecked external calls are outside this profile. Reject an unsupported request before publication.

Each module retains its independently linkable ordinary `.o` and supplies a separate LLVM bitcode input named `.lto.bc`. A cross-module call in this input resolves through a declaration with the same calling convention and representation as the defining module. Run LLVM ThinLTO on these independent inputs to produce one `.lto.obj` per module. Full LTO combines them into one `.lto.obj` named after the entry module. The optimized objects use the same Linux x86-64 relocatable ELF format. The host links exactly the optimized object list in the ABI report or the complete set of ordinary objects. Combining both sets duplicates definitions.

Every member's ABI report identifies the mode, bitcode inputs, optimized object list and resolved imports. Verify the exported symbol set and the closure of native references across those objects. Reproduce the entire batch from compiler-owned inputs before it becomes visible. Rebuild all members together when changing code, switching modes or returning to ordinary objects. A failed replacement preserves the previous set. Repeat a build with `--verify-only` to check the published objects, bitcode and reports against an independent build without loading or changing them. This profile makes no claim about code already loaded by a host.

### Rebuilding a batch with another compiler build

A read-only check compares the complete requested artifacts. This includes the unoptimized IR when requested, optimized IR, bitcode, native objects and reports. A compiler built with a different host C++ compiler must reproduce the same bytes to accept the batch. The emitter fixes the order of instruction creation for range checks, views, process frames and dispatch. It must preserve source evaluation, failure and cleanup order. A change in the host compiler's argument evaluation order must not change these paths.

The comparison assumes the same Ebi sources, paths, target, LLVM version, options and applicable proof and profile inputs. It does not establish compatibility across toolchain versions or grant missing runtime capabilities. A mismatch leaves the original batch intact.

### CPU dispatch in an LTO group

A group using `--lto thin` or `--lto full` may also request `--cpu dispatch` and a dispatch ceiling. Apply the same prerequisites to the original reduction. Only a reduction defined in its owning module can supply a dispatch site in this group. Retain its public query and all eligible implementations, including after cross-module inlining. The `lto.selectors` list gives the public queries in module name order. A private copy from another module cannot authorize an additional query. The dispatcher, imported scalar code and strict floating-point operations must remain usable on the baseline CPU.

A supported call chain can reduce a read-only slice locally and pass the resulting integer to an ordinary scalar entry from another module. This optimization grants no additional permissions to pass borrowed slices across public entry boundaries. The optimized group may also use [profile-guided optimization](#profile-guided-optimization). `--cpu native` remains unavailable with LTO.

### Profile-guided optimization

A baseline Linux x86-64 host can request IR instrumentation at `-O2` or `-O3` using `--profile-generate`. Link the generated objects with the matching LLVM profile runtime, train them using a separate workload and merge the raw data with `llvm-profdata`. Rebuild the same sources with `--profile-use FILE` to optimize using the indexed profile. The two options are mutually exclusive. Ordinary builds instrument their `.o` files. When using LTO, train and measure the optimized `.lto.obj` group. The accompanying ordinary objects remain independent of the profile.

Bind profile records to the compiler and target, checked source snapshot, optimization settings and link mode. Changing the profile path or requesting additional diagnostic output does not change training identity. A complete profile must describe all expected functions with matching control-flow hashes and counter dimensions. Reject missing, stale, mixed or incomplete inputs. Do not infer that an unobserved path is impossible. Retain boundary checks, error behavior and all public symbols. The profile excludes process and host adapters, `--cpu native` and additional hard target contracts.

Ordinary, ThinLTO and full LTO builds can combine `--cpu dispatch` with either profile mode. Generate the dispatch sites and eligible versions before instrumentation. Bind the profile to the dispatch options and ceiling. Match the complete set of records, including the selector and zero-count versions. Reject profiles from another ceiling, link mode or dispatch configuration. The machine used for training does not determine the CPU features available when the program runs.

Training and optimized code must preserve the baseline path, version isolation, run-time CPU and operating system checks, strict floating-point behavior and checked fallbacks. Instrumentation may inhibit vectorization during training. A profile must never authorize instructions on an unsupported path. When using LTO, apply the counters only to the optimized group and keep the independently linkable ordinary objects unchanged.

Each ABI report identifies the training or use stage, link mode, input identity and function records. On use, also report the profile digest and coverage. Apply the captured profile bytes consistently throughout the build and independent reproduction. A read-only replay with `--verify-only` checks the same artifacts against the current inputs. Profile counts are optimization hints. They cannot discharge proof obligations or work budgets.

### Standalone execution

The initial standalone profile supports baseline Linux x86-64 and a matching production runtime. The entry module must export `main/0` to native callers. The supported results are signed or unsigned machine integers through 128 bits, finite machine floats, booleans and single literal atoms. Reject unsupported representations, host imports, incompatible targets and unresolved mandatory update guarantees before publication. Ordinary object builds and shared images retain their existing rules.

The compiler publishes `M.run` and `M.link.json` with the complete object and ABI batch. The executable contains its entry adapter, startup code and Ebi runtime. Only the system loader and system libraries are needed to start it. Record input identities, object and executable hashes, the runtime and startup identities, the selected entry, ELF dependencies, and the actual loaded libraries for the build environment. Reproduce the private image and validate it before publication. Dependency inspection must not invoke source code. `--verify-only` must never execute a submitted image. Check executable permissions as well as file contents. Incomplete batches, inconsistent dependencies and failed checks leave the previous publication intact.

The launcher provides the initial [system fiber](#fiber-affinity), process context, resources, mailbox and stack. That fiber drives the first call, all resumptions and final cleanup. A yield returns control to the scheduler. A pending receive preserves its original deadline and selection order. A saved continuation may be cancelled before resumption. Previously completed sends, writes and releases are never repeated. Cleanup on every exit must return live resources, pending continuations and stack usage to zero. The scheduler may only select native stack intervals that meet the same headroom and nonpreemption conditions as other native calls.

A normal exit prints the value on one line and returns 0. Read the result slot only after success. An uncaught exception reports the native status on standard error and returns 1. Cancellation returns 2. Invalid launcher arguments return 64 and a launcher failure returns 70. Diagnostics and optional resource statistics stay separate from the program's standard output. The initial scheduler is cooperative. Programs using `spawn/1` follow the additional [process group rules](#cooperative-process-groups).

### Layout verification

The compiler resolves [layout queries](04-numbers-layout.md) using the target ABI. It must check the logical word size of `usize` and `isize`, the LLVM data layout, how arguments are actually passed, and the artifact reports. The current target has a 64-bit logical word size.

| Use of `sizeof`, `alignof`, and `offsetof` | Acceptance criteria |
|---|---|
| Proofs, internal addressing, or selection of equivalent machine representations | Identify the types, fields, layouts, and ABI on which the use depends. Check addressing constants and proof assumptions. Changes to the internal representation must preserve the same logical object and fields. |
| Return values, reachable branches, exceptions, messages, serialization, observable allocation, or cleanup | Optimization must preserve the observable results of the relevant queries. Treat a use as observable if its purpose cannot be determined. |
| Specialization, optimization, effective contracts, or accepted inputs | A layout change invalidates the affected caches, callers, and proofs. Recheck all affected instances. Do not bind an implementation until it has been checked. |

For example, a naturally aligned [`#sample{}`](04-numbers-layout.md#cell-layout) record occupies 8 bytes. If an imported declaration counts only the 5 bytes occupied by the two fields and omits padding, reject it before relying on it. The diagnostic should give the query location, its use, the ABI, and any available concrete values.

## Entry points and visibility

A function cannot declare both `-export` and `-export_ebi`. Both require a `-spec` and use the same signature rules to determine resource permissions. `native` specifies the calling convention for a computational entry point separately.

| Entry point | Boundary requirements |
|---|---|
| `-export` external native entry point | The host follows the published ABI. The boundary code checks tags, shapes, all required fields, lengths, and numeric values according to the representation. It then establishes valid views for this call, converts the arguments, and writes the result. Reject the native build if the external representation cannot be verified. |
| `-export_ebi` checked entry point | Allow only checked Ebi calls with compatible contracts. This entry can satisfy the export requirement of a generic behavior. This entry must be inaccessible through host symbol lookup, unchecked dynamic calls or function values, and forged `.hrl` files. |
| Checked computational entry point | Check numeric formats, layouts, permissions, the calling convention, and direct call targets for the selected target. Closures that require an environment retain their captures and permissions. Never treat such closures as function pointers that require no environment. |

Reject an external export and recommend a checked interface if the host would have to supply a borrow, unique owner, local result slot, or proven pure callback that the boundary cannot verify. The same rule applies if the host would have to supply a static instance that has yet to be determined. Never expose hidden slots, native addresses, or noncopyable closures. `packet:encode/1` returns an independent buffer and is available only to checked callers. `packet:encode_binary/1` makes an ordinary result available after explicitly freezing the buffer. See the [complete example](10-library.md).

<a id="variant-abi"></a>

### Private representations and reachable code

The target may specialize private calls for a known callback or [variant layout](04-numbers-layout.md#variants). Keep each instance distinct and preserve all reachable definitions, ordinary exports, requested checked entries and functions with mandatory target requirements. A checked export alone need not produce a publicly callable symbol. Source checking and proof obligations still apply to definitions that need no machine code.

The existing native Result convention uses a caller-provided result slot and a status code. Only success permits reading the slot. Preserve user errors, command results, exceptions and waiting states separately. Private representations cannot change exported interfaces. Reject a combination that requires an unsupported continuation or boundary representation.

Every optimization must preserve evaluation count and order, earlier completed operations, active owners, borrows, cleanup on every exit, tail positions and live values across suspension. Verify representation choices using independent inputs, with and without inlining where appropriate. Compare extra calls, storage and decisions with a direct implementation using the same ABI.

<a id="numeric-union-abi"></a>

### Numeric union ABI on Linux x86-64

The ordinary LLVM calling convention represents [closed numeric unions](04-numbers-layout.md#numeric-union) spanning two or more of the following representations. Each tag is independent of the order of the alternatives in the source. The ABI report records the admitted tags, their domains, the significant widths and the storage layout.

| Tag | Value | Significant bits |
|---|---|---|
| 0 | Integer | A common integer width of 8, 16, 32, 64 or 128 bits |
| 1 | Binary64 | 64 |
| 2 | Binary32 | 32 |

Use the existing integer ABI bounds, including the signed 128-bit boundary of `integer()` in `number()`. The common integer representation is signed when a negative value is possible. Check membership in the declared integer alternatives, including gaps between intervals. Reject an unrepresentable domain. Preserve floating precision and the sign of zero. A requested representation that would require an implicit floating conversion remains unsupported.

Let `W` be the largest significant width. Each numeric union argument occupies two consecutive arguments, an unsigned byte tag followed by an unsigned `W`-bit payload. The low bits hold the integer's two's-complement or unsigned encoding, or the floating-point bit pattern. Any unused high bits must be zero. Validate even unused public inputs. A tag outside the declared alternatives, nonzero unused bits or an integer outside the declared domain gives `BadArgument`. A nonfinite floating value gives `Nonfinite`. Interpret only the active alternative.

The caller owns a result slot of two `W`-bit words aligned like the payload. Store the payload at byte zero and the tag at byte `W / 8`. Set the remaining bytes to zero. The function still returns its ordinary status separately. Only success writes the slot. This also applies to the successful payload of a Result. A callee that fails, raises or returns an error cannot publish a partial result. Preserve the same encoding across private calls, specialization, imported checked definitions and compatible tail transfers. Existing constraints on records, dependent arguments, waiting calls and mandatory entry contracts continue to apply.

### A native entry point with boundary checks

```erlang
-module(order).
-export([value/1]).
-record(order, {id       :: u64(),
                price    :: u64(),
                quantity :: u32(),
                flags    :: u16(),
                side     :: u8()}).
-layout(order, native).
-check({value/1, [native, zero_alloc]}).

-spec value(borrow(#order{})) -> u128().
value(#order{quantity = Q, price = P}) -> P * Q.
```

This example illustrates a contract that satisfies both `native` and `zero_alloc`. Under the source semantics, `order:value({order,7,125,4,0,1})` returns 500. When constructing the argument from dynamic data, the host adapter must first check the tag and all five fields, including `flags` and `side`, which the computation never reads. For example, the adapter should reject `side = 256` before conversion to `u8()`. For a fixed-layout argument, the host directly supplies record storage that meets the ABI. The entry point checks the field constraints it can verify and establishes a valid read-only borrow for the duration of the call. Even the product of the maximum price and maximum quantity must fit exactly in `u128()`. See the [layout contract](04-numbers-layout.md) for field order and offsets. If even one mandatory requirement cannot be verified, the target must reject the build.

`native` does not by itself prohibit runtime services. `zero_alloc` constrains the checked function and its reachable calls. Account separately for boxing and conversion in the host adapter. If the constrained function actually runs through a wrapper, include the relevant costs. Moving internal operations into the wrapper must never let them escape verification. Passing a copyable by-value parameter by address at the machine level leaves its public permissions unchanged.

### Fixed-layout entry contracts

The profile for ordinary exports covers baseline Linux x86-64 computations without a process context. Parameters can be machine integers, machine floats, booleans and flat native records of machine integers and floats. Results are scalars. Require the actual ABI to agree with the checked signature. A host that constructs records still validates all logical fields before conversion. A pointer to a packed byte sequence or an arbitrary host term cannot stand in for a validated record. When comparing the validated entry and a dynamic host adapter, report direct calls and conversion plus execution separately. Both paths must call the actual generated entry and produce identical results for the same valid data.

An entry may call private scalar helpers directly. It may also call an ordinary export from another module in the same build when the entry object contains its own private implementation. Resolve each source target by module and runtime function key. Require the complete reachable graph to qualify and be acyclic before inlining. Each helper takes and returns scalars. A shared helper requires no independent contract declaration.

Every surviving call must resolve to a local definition inside the entry object, including calls from copied helpers. Verify that definition before and after optimization and in the emitted object. Inlining and internal calling convention changes are allowed. Reject calls to other public entries of the object, checked exports, unresolved definitions, runtime helpers, indirect calls and replaceable targets. A guarantee for a private copy does not apply to the separately published public symbol.

The compiler checks the original and optimized IR, the fixed machine frames and every exit of the emitted functions. Restrict the profile to acyclic computations with no dynamic storage, unverified helpers or external transfers of control. Report only requested and implied requirements. The separate transfer and stack profiles retain their own rules. Reproduce the object and reports before publication.

For `no_gc`, the host supplies the instruction budget it reserves per invocation. For each retained function, count every decoded instruction in its acyclic body once, including checks and error branches. Add the full callee bound at each machine call site, including direct tail transfers. Count repeated calls separately, even on mutually exclusive paths. The machine call graph must be acyclic. Reject an upper bound that overflows an unsigned 64-bit integer. The `machine_bodies` array in each entry report gives the reachable symbols, instruction counts, fixed frame sizes and callee names in machine order with duplicates. The entry's `frame_bytes` describes its own frame. The `instruction_bound` covers the entire reachable computation. Reject paths whose work cannot be bounded this way. The budget is expressed in target instructions, independent of wall time, hardware cycles, object byte count and the scheduler's separate work estimates. A host adapter outside the entry is responsible for its own allocation and scheduling constraints. No additional budget is required for `native`, `zero_alloc` or `no_alloc` alone.

<a id="module-contracts"></a>

### Separate compilation and external calls

Once an Ebi call resolves to a visible definition, check it against the same contract whether it is local, qualified by a module, or introduced by `-import`. Resolve the signature and its aliases in the defining module. Loading the definition from source or from a checked interface must preserve its parameter and result types, [effects](07-functions-effects.md#inference), [permissions and result origins](05-ownership.md). In particular, moving a call across modules cannot turn a borrowed value into an owner, erase the effects of the call, or allow a caller to reuse a consumed binding.

The contract must distinguish every [aggregate field requirement](02-types.md#aggregate-consistency), including inside an exported alias or callback. A function accepting `#{id => byte()}` can take `#{}`. One accepting `#{id := byte()}` cannot. A result that promises the required field also gives its caller a stronger guarantee. Changing either requirement in either direction changes the strict contract. Use the same comparison for an imported summary, `--require-interface`, and a retained interface during publication. Reject a mismatch before replacing any outputs.

Preserve an explicit [layout declaration](04-numbers-layout.md#cell-layout) at each position that uses it. A native record carries its declaring module, identity, layout and ordered storage fields even when a refinement narrows the values a caller can read. An ordinary tuple with the same logical fields cannot establish that identity. Compare map constraints by key, retain the order of positional fields and distinguish quoted atoms such as `'1'` from integer literals.

For each returned owner, preserve the possible sources at its result position. Identify tuple positions by field number, arity and any known tag. Follow checked calls back to their actual arguments, including through private helpers. For example, returning `{A,B}` and returning `{B,A}` transfer the same set of owners but give the caller different field origins. The summary uses parameter positions and excludes local binding names. It grants no additional access to the resources.

New summaries identify the type and ownership encoding with `type-origin-format 1`. A comparison based only on a saved summary requires the current encoding. An older spelling may match a different type even when the text is identical. Reject an unversioned or incompatible summary in `--require-interface` and when checking a retained dependency during publication. Importing embedded definitions continues to require a fresh check and an exact match for the entire recomputed contract. Keep all existing initialization and proof requirements for legacy packages.

The normalized export contract should be visible alongside the source signature. It should specify the read-only default, explicit permissions, inferred results, provenance by branch and field, borrow lifetimes, return regions, callback invocation and retention, captures, effects, termination, generic constraints, cleanup responsibilities, and versions. `--dump-core` should show the corresponding bindings and instances. Interfaces remain compatible when a change in shorthand leaves the normalized contract unchanged. If a change confined to the body introduces an unauthorized write, reject it at the definition. Changes in provenance, callback contracts, or other contract details require rechecking affected callers even when the `-spec` text is identical.

A handwritten `.hrl` can support ordinary data compatibility and diagnostics. It cannot prove purity, create a unique owner, guarantee that a borrow is never retained, guarantee a valid local reference, authorize removal of defensive branches, or grant access to a checked entry point. Only checked code and audited built-in interfaces may access restricted resources directly. A native FFI must also verify the ABI, field offsets, writable regions, pointer retention, exceptions, and allocation effects. The build or link must fail if a compatible native implementation or calling convention is missing.

<a id="host-integer"></a>

### Synchronous integer imports

For a single external zero-argument call target, `build --host-integer M:F/0` selects the `host-integer-v1` adapter. The target must actually be used and both names must be ordinary unquoted identifiers. A host provides `uint32_t ebi_host_integer_v1_N_M_F_0(__int128 *out)` with external C linkage, where `N` is the length of `M` in bytes. The host may have observable effects. It must return synchronously without unwinding or retaining the slot. On status zero it must write a signed 128-bit integer. Any other status signals an ABI failure. Do not read the slot on failure or interpret the status as a user atom, a wait or an ownership transfer. This initial adapter is restricted to context-free batches. It cannot select a local definition, enter checked code, or be combined with runtime linking.

Keep the header's output as an untrusted term through source and proof checks. The adapter establishes only the runtime integer representation. Even when a header claims a singleton, execute each source call separately and apply the guards to the value they examined. Report the host symbol, ABI, source and call site. Check the allowed external reference and reproduce the object before publication. Unselected externals remain unsupported.

A private total list lookup can specialize on a finite, explicit list of scalar values. Validate the head and tail patterns, positive-index guard, predecessor and recursive target. Evaluate every element and then the index, once each in source order. Check the bounds before selecting the element. A scalar atom result can be returned as the 32-bit identifier in the artifact's atom table. This supplies no general-purpose atom input or dynamic list ABI.

<a id="effect-interface"></a>

### Effect contracts in checked interfaces

Checked interface v2 records a normalized [effect summary](07-functions-effects.md#inference) for each function and instance. It includes `now`, parameter dependencies, function values passed to symbolic callbacks and their latent effects, paths to returned functions, `child`, and unknown states. Sort entries by stable identity, parameter index, and field index. Exclude source locations, pointers, temporary IDs, and diagnostic chains. Recheck the packaged source and contract on import. If the signature stays the same but the current operations or the effects of a returned function change, strict comparison must identify the function, field, and difference (`E_INTERFACE_CONTRACT`). Version 1 lacks effect evidence. Report `E_INTERFACE` and rebuild the producer and its dependents from source.

Contract versions and normalized summaries determine which dependencies to invalidate, including specializations, inlined code, and cached copies. Rebuild and check the entire batch before publication. Preserve the previous batch on failure. A rollback must restore matching compiler and interface versions. When replacing a single module, reject the replacement before publication if a checked package retained in the batch would conflict with the module's new public contract (including types, layouts, signatures, callbacks, and inferred effects) or its logical ABI. Identify the dependencies that need rebuilding. Effect summaries are never passed as extra arguments to native entry points.

<a id="proof-interface"></a>

### Rocq verification, interfaces, and publication

`--prover rocq` explicitly selects the default prover. The [verification interface](09-proof-erasure.md#rocq-iris) determines which proofs are accepted. `EBI_ROCQ` and `EBI_ROCQCHK` specify the paths to the Rocq compiler and the kernel checker, respectively. Tool versions and dependencies must be checked even when paths are set explicitly.

| Option | Requirements |
|---|---|
| `--emit-rocq FILE.v` | Export the model to a file with the `.v` extension. The file must neither overwrite an input nor conflict with a target artifact. Publish a model in the dedicated output directory with the entire batch. |
| `--verify-memory FILE` | The controlled manifest may only select an existing contract template and bind it to a specific entry point and source operation. It cannot inject assumptions, lemmas, or prover text. Omitting the manifest cannot waive a proof required by a checked interface or another mandatory guarantee. |
| `--dump-core`, `--dump-runtime` | The first option preserves the original obligation IDs and source locations and lists proof declarations, the scope of the evidence, and dependencies. The second shows operations after erasure. Reports distinguish requested contracts, covered entry points and branches, and actual verification results. |

**Experimental RI5 manifest.** `--verify-memory FILE` reads one line of the form `reserve-v1 module:function/1 line:column`, for example `reserve-v1 local_size:reserve/1 6:10`. The module and function names are unquoted atoms. Line and column numbers start at 1 and point to the `ebi_mem:alloc/1` call. The manifest must contain no actual capacity, cleanup conclusions, or extra commands. The template checks [a single allocation and exit](09-proof-erasure.md#memory-proof). Reject mismatches, duplicate entries, and unmodeled operations. Neither the base v2 format nor the v3 resource extension can store proofs. When a verified memory request accompanies `--emit-interface`, publish the [applicable replay requests](#memory-interface).

**Experimental TH5 and SU5 manifests.** The same option can select `cell-swap-v1 module:function/2 line:column`, `cell-replace-v1 module:function/2 line:column`, `write-v1 module:function/2 line:column`, or `encode-v1 module:function/1 line:column`. The line and column point to `ebi_heap:alloc/1`, `ebi_heap:store/2`, `ebi_mem:write/3`, or `ebi_mem:alloc/1`, respectively. Each verification covers only the selected entry point and the single-process operations modeled by the template. It uses the actual inputs, bindings, layouts, and cleanup plan. Check the result of lowering and reject unknown operations or stale evidence. These findings about source semantics alone cannot certify `in_place`, `no_copy`, or `no_alloc`.

**Dynamic offset writes.** `write-at-v1 module:function/3 line:column` selects the `ebi_mem:write/3` call in an entry of type `(unique(buffer()), u64(), binary()) -> buffer()`. The body checks `ok` and returns the same owner. Verify the offset, input data, and owner against the original arguments at both the source and erased operations. This template certifies source behavior with `runtime=unbound`. A controlled [update build](#updates) can independently establish `in_place` or `no_copy` for this dynamic operation. It must match the same source proof, the actual offset operand, both versions of the IR, the native object and the production runtime binding. A constant-offset proof cannot stand in for this template.

**Exclusive borrowed writes.** `write-mut-v1 module:function/3 line:column` selects the direct return of `ebi_mem:write(B, Offset, Data)` by a checked `(borrow_mut(buffer()), u64(), binary()) -> ok | {error,bounds}` function. Check both the [borrowed write contract](09-proof-erasure.md#exclusive-borrowed-writes) and the actual object after return, bounds failure and a storage fault. The owner remains responsible for release. This contract is `runtime=unbound` and grants no native optimization guarantee.

**Interface laws.** Record each requested [interface law group](09-proof-erasure.md#interface-laws) as a `laws-v1` entry in the defining module's summary. Require the same request when comparing interfaces and replay it from the embedded implementation and derived operations on import. A package contains no transferable proof of lawfulness. A plain implementation may not stand in for one requiring a law check.

<a id="memory-interface"></a>

**Checked memory interfaces.** A checked package that requires replay of exactly one memory contract uses `EBI-INTERFACE 4`. Preserve the v2 effects and any v3 storage summary. Record their underlying format, proof semantics version 1, memory contract version 1, the canonical manifest selection, binding within the selected function, and the complete definitions and dependencies. The selected function must be an ordinary or checked export of a module in the package. A global value number can change when embedding a module. Replay uses a function-local operation position and the current run's identities. No success flag, tactic, checked object or native promise crosses this boundary.

Importing the package, requiring it against source or re-exporting it repeats the contract checks, including the actual runtime erasure and cleanup, even when the command line has no manifest. Identical requests share one verification. Reject incompatible requests for the same entry before publication. An explicit selection cannot override an imported request. A retained package covering a rebuilt definition requires matching inputs, summaries and applicable replay. Replacing a protected package requires fresh proof of the same template for the same exported function. Reject silent downgrades. Any change to the operation's location must be rechecked when rebuilding the whole package. Parse the existing envelope and embedded source inventory even on replacement. Changing a header alone cannot turn a protected package into a legacy one. A retained selection must use canonical coordinates and the correct arity, identify a module in that package and occur only once per function. Reject unreadable conflicting packages without modifying the old batch.

Repeat `--verify-memory FILE` to select more entries. Each file still selects exactly one operation. Combine these selections with all required and imported contracts, in ascending byte order of the canonical selection lines. Deduplicate identical requests only after checking their bindings. With two or more distinct selections use `EBI-INTERFACE 5`. Keep the v4 prefix fields through the base version. Then write the count as a length-prefixed decimal string and exactly that many pairs of framed selection and binding fields before `DEFINITIONS`. The count has no leading zero. The selections must be strictly increasing. Reject a noncanonical count, duplicate or unsorted requests, truncation and extra fields. Bindings refer to the template theorem independently of the batch-specific name. Every entry must belong to the package. Replacing an existing package must retain and reverify at least all its previous template and function pairs. Check all applicable requests when rebuilding a subset of the modules in a retained package.

RI7 requires retaining the v2 effect contracts, introducing version identifiers for proof semantics and memory contracts, and recording templates, entry points, bindings, and dependencies. On import, repeat verification from the complete source and dependencies. Require a rebuild if an older package lacks sufficient information. A prior version's success marker and external `.vo` files cannot serve as evidence for this batch. Keep inference and proof caches separate. Reusing proof artifacts requires binding them to the compiler, source and dependency contents, original obligations and context, target, cleanup plan, contracts, model library, prover, and rechecking policy. A change to any of these invalidates the artifacts. A cache hit still requires verifying the evidence.

Publish only the requested artifacts. Check the model, evidence manifest, interfaces, and all target artifacts together and commit them as a single batch. On failure, diagnostics may be retained at an explicitly designated location outside the batch. Do not issue evidence of success or modify the previous batch. A rollback must restore the compiler, toolchain, proof libraries, interfaces, and artifacts as a unit, isolate caches, and reverify dependencies. If memory guarantees are mandatory, only a verified version with equivalent guarantees qualifies for rollback. Otherwise, block publication.

## LLVM target capabilities and delivery requirements

The following table lists the conditions for delivering each capability. The current prototype accepts only the subset it can verify. A command-line option alone cannot supply a missing capability.

| Capability | Required checks |
|---|---|
| Native layout and `native` | Target layout, representation, calling convention, entry point visibility, and actual call targets |
| Buffers, typed objects, and arenas | Compatible resource ABI, logical quotas, allocation success and failure, handoff, rollback, and cleanup |
| `stack:hint(Expr)` | Regions, suspension, resumption, and tail calls. The [native stack](06-regions.md#native-stack) may be used when its conditions hold. |
| Results on the caller's stack | Result slot size, alignment, lifetime, rollback on failure, and liveness during waits |
| `zero_alloc` | Optimized representation, actual target code, runtime calls, and every possible exit path |

For example, an implementation that supports the regions and result slots required by the [`points` module](06-regions.md) should return 3 from `points:main/0`. The compiler must report any missing capability at the relevant `stack` declaration or slot. Check space and lifetime separately for paths using the process stack and those using the worker thread's native stack.

## Numbers, resources, and suspension

- Ordinary integers can grow according to the language rules. LLVM computations must widen them as needed. If the compiler cannot prove that a fixed width suffices, the implementation must support checked arbitrary-precision integers. Machine representations limit the integer range the current controlled ABI accepts. Truncation is forbidden. Each `f32` operation must round correctly even in wider storage. Optimization must preserve the behavior of division by zero, guards, match failures, `catch`, `after`, and cleanup. Check allocations for any required boxing or helper calls separately.
- Transferring a `unique` value within one process incurs no extra allocation by itself. See [ownership](05-ownership.md). `zero_alloc` covers every normal, error, and fallback path and all reachable calls, including closures, numeric boxing, dynamic calls, and cleanup. It gives no guarantee against copying, native allocation, or suspension.
- `no_alloc` additionally prohibits auxiliary native allocations and region growth. It permits fixed space reserved in advance. Under `no_gc`, execution must never trigger GC. Both the amount of work and the scheduling budget must be verifiable. Unbounded loops and unknown external calls must never bypass suspension points. Scheduling can still suspend execution under `no_gc`.
- Buffers permit the copies needed for reads, writes, and freezing. Release first invalidates the handle, then reclaims the underlying data after the last access ends. Scope cleanup runs without waiting for GC. Physical capacity may remain reserved and process RSS may stay elevated after logical reclamation. Explicit cleanup, implicit cleanup, and process exit together must clean up each resource at most once.
- Long loops must preserve required yields, cancellation checks, and GC roots even after unrolling, fusion, or vectorization. Live views rely on updatable roots and offsets. After relocation, reacquire the view from the new base address, or prove that the address remains stable throughout the borrow. All outstanding responsibilities must survive suspension points. Resume after completed operations. Never replay an allocation, write, or release.
- Raw bytes must stay out of ordinary term slots scanned by GC. Preserve the process stack across suspension and resumption on its owning system fiber. Execution must never depend on invalidated thread stack frames. Resumption and fallback must preserve the [region and tail call rules](06-regions.md), completed handoffs, any result awaiting completion of `after`, and the first exception.

<a id="fiber-affinity"></a>

### Process lifetime and system fiber ownership

A system fiber runs a serial scheduler loop. Each process has one immutable owning system fiber from creation through final cleanup. The owner must be known before publication of the PID. Multiple processes can share a fiber. A process has its own resumable state, mailbox, logical stack, roots and resources. A system fiber can use the calling thread's initial execution context. A thread identifier alone cannot identify an owner across successive scheduler invocations.

Only the owner may take a process from its local queue, run it, resume it, handle cancellation or reclaim its state. A yield, tail transfer, exception, timeout, suspension, GC, change in scheduling mode or release of an execution interval preserves that identity. Work stealing, reassignment, remote resumption and takeover during shutdown are prohibited. Load and capacity can affect admission of new processes only. An owner must stop admitting work before shutdown and finish or cancel all of its processes before retiring. If it cannot continue, fail without rerunning its processes elsewhere.

An external sender can deliver independent message data. External completions may only notify the owner. They must never execute a continuation or access a saved frame. The owner checks that a notification still applies to the live process and current wait. Preserve the receiver's selection order and original deadline. Resolve competing notifications, timeout and cancellation once. A stale event must never wake a later wait or cause a second queue insertion. Reject attempts to operate as another process or fiber before consuming state or publishing a result.

The current cooperative driver uses one system fiber per group, bound to the invoking thread for the duration of the run. Children inherit that fiber. PIDs are scoped to the group, and a retired identity is never reused. Separate groups may run concurrently. A host supplying a fresh root commits it exclusively to that fiber through shutdown. The host may deliver messages while the process waits. It must not independently drive the context. The native runtime records the creating worker even before first entry. A driver claims a fresh context once. After the run it leaves the root closed for inspection and destruction by its creator. Standalone resource tables that have never executed a process retain their low-level transfer and retirement protocol. Scheduling modes describe guarantees on native execution intervals. None permits a change of owner.

<a id="stack-scheduling"></a>

### Scheduling modes and stack lifetimes

When LLVM AOT selects the native stack, the target ABI and the actual runtime must guarantee that the process cannot be preempted or switch stacks or workers from entry into the interval through completion of cleanup. Prove the callee and its reachable operations free of suspension through cleanup. Require a bounded interval and a verified nonpreemptive guarantee. A live caller frame on the process data stack permits an independently checked native interval for a synchronous helper. Release the grant on success or error before suspending. Recheck any new interval after resumption. On denial use the process data stack and preserve evaluation order, logical quota charges, errors and existing caller slots. It must never disable preemption on its own to enable an optimization. The operating system may suspend a thread and later resume that same thread on its original stack without violating this guarantee.

If a mode or binding can change, check it before entering the interval and keep it valid throughout. Once the conditions cease to hold, new calls may enter only a verified compatible path. Guarantees on which existing frames rely must remain in force until those frames exit. Manage the process stack for process-local data separately from native call frames on the worker thread. An object live on the native stack must never span a suspension or return that invalidates its frame.

<a id="resident-waits"></a>

### Waiting with resident frames

The owning fiber has exclusive access to the running process's [data stack](06-regions.md#resident-frames). Checked code can advance its aligned cursor within the current segment. Handle exhausted capacity in the runtime without relocating existing slots. Reuse released storage. Reject invalid ownership, frame bounds or registration order before consuming a message or running a child. Keep caller frames valid while a child waits. An immediately ready receive and a synchronous child completion must each discharge the same obligations as their resumed counterparts. Repeated polling leaves the original frame, selection order and deadline intact. Cancellation releases every retained frame and its resources on the owner.

For a non-tail waiting call, reserve one aligned 64-byte trailer in the caller frame. This includes a final 16-byte destination for a scalar result. A caller-provided region result retains its own explicit destination. Reuse the trailer only after unlinking the previous call and before entering another child. The owning module supplies immutable literal matching tables that remain loaded through the wait. Once the segments are available, registration of generated waits and calls needs no separate allocation for state, parent links or pattern tables. Legacy host calls may still supply temporary tables and arbitrary independent payloads.

The collector may move a rooted object while the process waits. A change to the next synchronous interval's stack grant must leave the root and any retained caller slots valid. Subsequent access uses the object's current location. A failed reservation after resumption follows the same cleanup rules for either placement.

Report retained frame space separately from copied payload bytes, user reservations and native stack usage. The copied byte count for generated waits is zero. Legacy host callbacks supplying an independent payload retain their documented copy semantics. They cannot grant authority over a generated frame. The runtime and emitted code must agree on the cursor layout and calling convention.

### Explicit allocation capabilities

Verify [placement declarations](06-regions.md) against the actual slots and target instructions. If the target lacks a required capability, report `E_TARGET_CAPABILITY` and preserve the last successful release. Under the [allocation semantics](10-library.md#placement), lower objects with initial values to the existing typed entry points and zero-filled allocations to the existing zeroing entry points. Use separate, versioned entry points for raw byte allocations. A proof for zero-filled storage must never justify an uninitialized allocation. Reads, copies, snapshots, and freezing must recheck the initialized ranges for the actual handle generation. Count arena creation and child allocations separately. A zero-filled allocation may directly use an unused subrange that is already zeroed. Builds without GC must be able to link and run the existing non-GC operations without bringing in the collector or its exit hooks.

When all branches return the same kind of command status with no payload and have the same cleanup responsibilities, `ok = case ... end` executes only the selected branch, exactly once, and matches its actual status. A successful write marks only the written range as initialized. On failure the readable ranges remain unchanged.

For an independent buffer or a buffer in an arena, `ebi_slice:checked_sub/3` must first validate the entire visible range. A checked single-byte read must verify the current process, handle generation, actual bounds, and initialization state. A native implementation may retain the original handle and a relative range. It must never interpret the handle as an address. Slicing confers no ownership and creates no implicit snapshot.

For [exclusive byte views](04-numbers-layout.md#writable-byte-slices), retain the buffer handle, absolute start and length. Use the same generation and initialization checks for ordinary and arena-backed storage. Check the relative offset and extent against the parent before using the backing handle. A failed bounds check must skip the underlying write. On success write exactly one byte through the checked runtime operation. Preserve the original cleanup responsibility and accounting. Do not use an ordinary pointer and length to transfer write authority. Known private calls taking `borrow_mut(slice(...))` pass three `i64` values for the opaque handle, absolute byte offset and count, even with ordinary inlining disabled. Such a parameter requires a resource context even in a module that only reads the slice. Reject the call when the target lacks that capability.

<a id="gc-bytes"></a>

### Movable bytes

[Local `gc:hint/1`](06-regions.md#gc-bytes) requires both `EBI_ENABLE_RUNTIME` and `EBI_ENABLE_GC`. If either capability is missing, the build reports `E_TARGET_CAPABILITY` at the declaration and preserves the last successful release. At every optimization level, each declaration must initialize all bytes in movable storage through `ebi_rt_v1_view_create`. The collector charges the actual payload against a separate quota and enforces the per-process limit on a single block. If allocation or registration fails, publish no root. Exceeding a limit or running out of memory raises `error:system_limit`. Do not fall back to a constant address or retry in another region.

When generated code depends on `movable-bytes-v1`, list that capability and the entry points actually imported in the ABI report. Roots are valid only in the current process. A waiting state may store a root ID but must never store a raw address. `byte_root_offsets` gives the byte offset of each root ID in the actual resumption record layout, including roots retained solely for exit cleanup. Query the root to obtain the length. A write across regions calls `ebi_rt_v1_view_write_to_buffer`. It obtains the current address and performs the checked write during the synchronous interval in which `ebi_rt_v1_view_apply` pins the object.

For `try/catch`, `preserved_slots` counts only outer stack slots preserved across exception handling. If the outer scope contains byte heap roots, report the number retained separately in `preserved_byte_roots`. At each wait point in a handler or `after`, report root offsets from the actual layout. This includes paths that save a result pending return or an exception pending propagation.

Resumption must never repeat an allocation, write, or root deregistration. Exit paths must deregister only roots that were successfully registered. Objects that lose their roots remain charged against the quota until an explicit `ebi_rt_v1_view_collect` or process exit reclaims them. Verify actual calls, registration and relocation counts, write results, and exit cleanup. Never pass a root out as an ordinary binary descriptor or give it to `ebi_rt_v1_release_binary`.

<a id="updates"></a>

## Typed storage, in-place updates, and costs

The checked interface and target artifacts for `cell(T)` must bind the type identity, layout version, fields, size, alignment, and resource ABI. Check access by process, resource kind, and generation. Native `cells-v1` uses `u8`, `u32`, or a record identity that encodes the module name, record name, and field names in order. Check that identity together with field widths, naturally aligned offsets, size, and alignment. Inspect the descriptors referenced by actual calls and the delivered object files. Reports alone are insufficient. Publish an object only after successful initialization and end all access before reclaiming it. Never treat an opaque handle as a machine address. Native entry points and the runtime must enforce the same logical quotas and commit rules.

Checked packages use `EBI-INTERFACE 3` when they involve uninitialized allocations, the new checked buffer input contracts, the layouts above, or update relations. For each module, record `heap-updates-v1` in addition to the base v2 contracts and effects. Packages without extension data continue to use v2. Bind the extension to input indices, result paths, type declarations, actual operations, and instances. Exclude temporary IDs from the current run. Recompute the extension on import and check the package version. A mismatch between version and contents requires rebuilding from source. The summary grants no guarantees about in-place writes, costs, or memory proofs.

`-check({set/2, [in_place, no_copy]}).` illustrates a combined declaration. Either requirement may also be declared alone. The normal result directly transfers ownership of a buffer or `ebi_heap:cell(T)`. The result type must identify exactly one explicit `unique` input of the same type. Record the input index in the normalized contract. For a `cell`, the declaration identity, layout, and payload type must match. The following constraints cover the checked entry point, reachable calls, inlined and fallback paths, and all returns and exceptions.

- `in_place` requires every successful exit to return the designated input object with the same generation and underlying storage. Check writes against the actual ranges. On failure, verify the operations performed and the cleanup. Replacing storage, returning a substitute of equal capacity, skipping a required write, or always failing cannot satisfy this requirement. At source checking time, the update evidence is insufficient if any normal exit can follow a path that only reads, modifies only other objects, or ignores the result of a fallible write and returns directly.
- `no_copy` prohibits copying the designated input's old payload to preserve a version, take a snapshot, stage data, or reconstruct a value. This includes paths through aliases and slices. A direct scalar read is exempt when it is provably free of such copies. Account separately for writes of independent new data and for allocations and freezing by the caller.
- Neither requirement implies the other. Check `zero_alloc` and `no_alloc` independently under their original definitions. Ordinary legal updates must preserve the semantics of old values, the actual calls, quotas, and failure order. Never insert a hidden copy to work around a permission error.

`check` can track write status through bindings and checked calls. Only a successful write to the corresponding input can justify returning it. Overwriting or ignoring the status, succeeding on another object, or catching a failure and returning anyway cannot supply the missing evidence. Even after source checking succeeds, `in_place` and `no_copy` remain pending verification.

`build` can certify each requested guarantee only in a controlled release for a single whole-value replacement or a single byte-range write at a literal or parameter offset. `--verify-memory` must cover the same entry point, write, and cleanup. Use `cell-replace-v1`, `write-v1` or `write-at-v1` to check normal and failure traces, storage and generation, copies of the old payload, and the amount of new data committed. `--link-runtime` is also required. Check the IR before and after optimization, the ELF, the reviewed production implementation, and the final binding individually. If a prerequisite is missing, report `E_TARGET_CAPABILITY` or the applicable proof, binding, or artifact error. Neither guarantee implies `no_alloc` or `zero_alloc`. A linked batch may contain several qualifying functions, each with its own single write. Match every guarantee to the function's contract, operation, declaration and checked model. The linked report lists each requested update once. Reject the whole batch if any entry lacks its own evidence.

The guarantees cover only valid inputs to the checked entry point. The call holds an exclusive context and receives an independent, live owner with the correct type and layout. Use an unassigned resource table or a live process context on its owning fiber with no pending suspension. Leaving an execution interval does not grant another worker permission to run an update. New values, record fields, and binary inputs must be disjoint from both the old payload and the result slot. For a byte write, parts of the input buffer may still be unwritten. `write-v1` must prove that initialized zeros are distinguishable from gaps, that success marks exactly the written range as initialized, and that both the contents and initialization state of the prefix and suffix remain unchanged. An empty write fills no gaps. Failure releases an input whose ownership has been accepted and commits no new content. The caller must never bypass an opaque handle to obtain an underlying pointer, exit concurrently, reenter the operation, or mix in raw pointers of unknown provenance. Count new data by the actual number of bytes updated or by field widths, excluding padding. The conclusions apply only to the production configuration and immutable load instance actually checked. Each reload requires fresh verification. Arbitrary external loads, subsequent replacements, and unreviewed libraries carry no such guarantee.

When a branch result feeds a subsequent `cell` allocation or write, the native target may merge scalar values with compatible representations or record values with the same layout. Evaluate expressions and select the branch in source order first. After control flow rejoins, perform the subsequent operation once. Scope, exceptions, and existing cleanup responsibilities remain unchanged. If a resource or representation cannot be merged, this rule does not permit lowering it to an ordinary value.

A checked binary entry validates its result slot and context before accepting the owner. At a checked host boundary, allow a null data pointer only for zero length. Reject a length greater than `INT64_MAX` or a byte range whose end would overflow the address space. Rejection at this boundary performs no write, drop or result transfer. The host remains responsible for providing accessible storage for a nonempty range.

For `write-at-v1`, the native entry receives a result slot, a process context, the owner, a 64-bit unsigned offset, a pointer to the new bytes and their length, in that order. Feed the complete offset and length to the reviewed write operation. Check the offset against capacity before comparing length with the remaining space. A zero-length range at capacity succeeds. A larger offset fails even when the length is zero. Preserve the original generation, all bytes and initialization outside the written range, and drop the incoming owner exactly once on a failed write. The result slot is written only on success. Record the offset as coming from argument two and the binary as coming from argument three. Never report a literal zero for a parameter.

For a constant-offset write or cell replacement, the two parameters may appear in either order and may pass through simple aliases. For a new binary, scalar, or record value, trace both `Data := Data` and `Next = Data` through their new bindings to the same parameter supplying the new value. Computing or reconstructing a new value falls outside this template. Applying `:=` to the owner still requires following the rules for accepting and returning ownership.

For `write-v1`, the offset in checked Core must be an integer literal in `0..18446744073709551615`. An evaluated layout query supplies the constant for the selected target. Check the offset as a native unsigned 64-bit argument. When selecting this template, reject out-of-range values and dynamic expressions at their source locations. This range constrains only the offset representation. Actual capacity and input length still determine whether a given write succeeds or leads to a match failure.

The object report for a `cell` may also check `ok = ebi_heap:store(C,V), C`. The single clause takes two inputs, a uniquely owned object and a new value of the payload type. Supported types are `u8()`, `u32()`, and flat records with native layout whose fields use those types. For a whole-value replacement, v3 records the declaration identity, the sequence of field widths, the index of the new value input, and the requested guarantees. `cell-replace-v1` must independently check the write and cleanup against the actual expressions.

For a record input, follow field offsets, widths, order, and zero extension from each non-null input address through the actual layout to the array of individual fields passed to the runtime. Combined transfers must also preserve each field's provenance. Never substitute padding, a constant, another field, or an equally sized layout from a different declaration. If an input pointer is invalid on entry, reject it under the ABI before writing or accepting ownership. Check each resource status, successful return of ownership, and cleanup on failure. Record the results separately for the IR before and after optimization and for machine code. Distinguish layout size from the number of bytes occupied by actual fields. Neither figure establishes actual runtime memory traffic.

Check the representations before and after optimization and the machine artifacts against actual provenance, operations, cleanup, and generations. At the object stage, identify separately any outstanding implementation binding, formal proof, runtime, final link, and load checks. A signature, a direct handoff flag, an observation of the same handle, or a single execution trace is insufficient for certification. Reject the build and preserve the previous batch if provenance is unknown or invalid, evidence is stale, or the target cannot meet a mandatory requirement.

`build` accepts at most one explicit `--link-runtime FILE` option. Reject duplicates and uses with other commands. The experimental scope is Linux x86-64 with a baseline CPU, a batch of modules containing typed heap operations or update relations, a build without sanitizers, and the production resource runtime static library built with the same toolchain. Reject the option for unsupported process stack or scheduling configurations. Also reject it if optimization leaves no checked resource calls. Verify the library by content. A test library, matching filename, or self-reported version is insufficient. The specified library is an input. Models and target artifacts must never overwrite it. The default remains publication of relocatable objects.

A multi-module batch names its single shared library and link report after the first entry module. For each module, check the object file, ABI, actual sections and offsets of generated code, relocations, public entry points, and binding to the same runtime instance. Verify each copy of a private symbol separately when names coincide. Each ABI report binds the sources and headers actually read and the effective options. Multi-module reports also list a common batch ID, the entry module, and every member. Reject a replacement that rebuilds only part of an older linked batch. A full rebuild may retire the old link artifacts or switch the main module.

Recheck and publish the optional `module.so` and `module.link.json` together with the objects. Independently rebuild the complete shared library. Check the instruction bytes outside relocation fields in generated functions and the actual destination of each resource call in the final image. Check the bindings of the actual entry points and resource symbols. Before publication, perform a trial load from an immutable copy of the checked bytes and read the resource ABI. List content identifiers for the objects, archive, and final image, and state the scope of the load check. The conclusion assumes a trusted build toolchain and host system libraries. It covers only this verified image and load instance. It does not extend to subsequent loads by users, hot replacement, resource semantics, or costs. Conditions that have yet to be checked remain pending verification. `in_place` and `no_copy` must still meet all their own requirements. Never publish a partial set of artifacts on rejection.

A controlled recheck after publication must reexamine the sources, actual dependencies, and selected configuration, rebuild the corresponding batch from the checked program, and check the objects, reports, actual linked image, and production library. Only an immutable copy of the checked bytes may be loaded. Reject missing files, unclear ownership, or changes in content and leave the batch under review intact. A successful recheck grants no authority to other loaders or to hot replacement.

`ebi build SOURCE --link-runtime LIBRARY -o DIR --verify-only` performs a read-only recheck of a published linked batch with the original build options. The check uses the publication lock and the same target options. `--emit-interface` requests comparison with the original batch's interface. `--emit-rocq` may only compare an existing model in the output directory. The checks and proofs must still pass. Reject missing or extra native artifacts for the same module, symbolic links substituted for files, and stale interfaces. On success, report the scope of this controlled load. Other loads remain `unbound`.

Each `.abi.json` in a linked batch also contains `link_inputs_sha256`. It binds the source and header contents read during this build, the actual include relationships, the entry point, and the effective configuration. The digest cannot replace comparison of the actual artifacts. Verify the runtime library separately by content. The output directory and purely diagnostic options do not affect this digest.

Linked builds record input locations using the actual resolved absolute directories. This lets a recheck use relative or absolute paths interchangeably for the same sources and `-I` directories. Resolve symbolic links and `..` in filesystem order, preserving input filenames and the lookup semantics of their containing directories.

To retain a published v3 package, compare the sources read for the modules being rebuilt and the headers brought in through `-include`, including transitive dependencies. Compare the bytes read by the compiler. Rereading the workspace at publication time cannot serve as evidence. Refuse to retain the package if a relevant dependency is missing, the contents differ, or matching names make ownership ambiguous. Independent headers of unrelated modules do not conflict. The scope of `--require-interface` remains limited to the specified contract, and the existing v2 compatibility rules still apply. Artifact checks must cover all reports, IR, assembly, and object files listed in the current build plan. For a native batch containing `cell` or update relations, independently regenerate the reports from the checked program to verify them. A report under review cannot serve as its own evidence. An experiment verifying one relocatable object cannot replace a batch check.

When rebuilding in the same output directory, do not leave older optional reports or code representations describing artifacts that have been replaced. Remove old files from the new batch only when their ownership is clear. If ownership conflicts, preserve the originals and report an error. Missing files from an older module do not waive report checks. If the companion inventory is missing, never publish an old shared library alongside new objects. A Rocq model must never overwrite a retained interface, object file, shared library, or companion report. Verification, replacement, and preservation of unrelated files all follow the rules for publishing an entire batch. These checks cover the batch at compile time. Linking and loading still require independent checks.

## Optimization, binding, and publication

Optional optimizations may change representations or remove checks only with sufficient evidence. If evidence is insufficient, preserve the path with the original semantics. Reject the build if a mandatory guarantee cannot be met. `unique` does not establish that all addresses in a function are disjoint. Verify alignment, initialization, retention, provenance, ranges, and lifetimes separately. Scalar code, SIMD code, and the loop tail must agree on numeric results, rounding, and exceptions. CPU dispatch must check the capabilities of the actual machine and operating system. The baseline path must be able to run independently. A branch that runs infrequently under PGO may still be reachable.

| Verification stage | Guarantees for callers |
|---|---|
| Compilation | Check local artifacts, data flow, and checked imports. Distinguish machine code from bitcode and list the ABIs, symbols, and conditions awaiting binding. Object files alone provide only a conditional contract with explicit assumptions. |
| Linking or packaging | Verify the actual implementations, versions, ABI, layouts, proof dependencies, and effects. After link-time optimization or code duplication, recheck entry points, exceptions, GC roots, fallback paths, handoffs, and allocations in the final code. A failure must prevent generation of an executable version. |
| Loading or replacement | Recheck the target, set of modules, runtime capabilities, and versions. Pin checked calls, inlined copies, and suspended executions to compatible versions. A matching name and arity alone cannot authorize rebinding. |

When an implementation, behavior, proof assumption, permission, callback or retention rule, provenance, cleanup responsibility, observable layout, or ABI changes, update the affected instances and evidence according to their dependencies. Reject incompatible independent hot replacements. Hiding an entry point by renaming it cannot ensure isolation. Reject combinations that depend on a capability if actual access cannot be constrained or a compatible version cannot be pinned.

Publish a build as a single batch only after all modules, interfaces, models, and native artifacts pass verification. Each reader must see one complete version. If an artifact fails verification, a write fails, or a version switch fails, preserve the last successful artifacts. Verify file publication and replacement of running code separately. Performance observations cannot substitute for guarantees. Never treat an unknown cost as zero. `--layout-report` explains representation and ABI choices, `--allocation-report` identifies the sources of allocations and copies, and `--opt-report` explains why operations were selected or retained. See the [specification's version milestones and acceptance criteria](README.md#stages).

### Sending literal atoms to the current process

On the native mailbox profile, `self() ! LiteralAtom` appends one atom to the active process's mailbox and evaluates to that atom. The operation uses the same queue and spelling as a host send. Previously queued messages remain available in arrival order. A send is observable even if followed immediately by a matching receive. It does not suspend or guarantee the next receive will select that atom. Runtime failures must propagate without fabricating a successful send. The current atom ABI uses a NUL-terminated spelling. Reject embedded NUL, escaping process identifiers, non-atom messages and other destinations when no compatible representation is available.

Calls through a known callback may use the existing scalar waiting ABI. The returned status, message order, preserved values and completion count must agree whether a receive completes immediately or resumes later. A waiting entry leaves the caller's result slot untouched until successful completion.

### Read-only snapshot manifest

The record `read-at-v1 module:function/3 line:column` selects the `ebi_mem:read/3` operation in a checked `(buffer(), u64(), u64()) -> {ok, binary()} | {error, bounds}` helper. The caller retains the buffer on every exit. The result slot receives an independent binary on success only. The caller releases that binary once. Native observations must cover checked and ordinary calls, including zero-length, partial initialization, large offsets and lengths, and snapshot failures. The [source contract](09-proof-erasure.md#read-only-snapshots) remains `runtime=unbound`.

### Explicit cell cleanup

The `cell-after-v1 module:function/2 line:column` manifest selects the allocation call in the [protected cell computation](09-proof-erasure.md#explicit-cleanup-of-a-typed-cell). Validate the checked and ordinary ABI, load and free sites, and the paths leading from a pending value or error to delivery or rethrow. The result slot is written only after successful cleanup and only on normal return. A load fault must take precedence over a zero divisor. Check refusal before ownership transfer and exactly one release after acquisition, including retries under a tight quota. Record the source theorem as `runtime=unbound`. Native object and fault-injection observations remain separate.

### Local callback specialization

A private, statically selected callback may carry a lexical environment during LLVM lowering. Capture the checked bindings at construction, including any earlier callback values. Evaluate the callee and each argument exactly once in source order. Apply the actual body in a fresh environment using those captures. An ignored callback argument can still have observable construction effects. The normal, short-circuit and exceptional paths of derived `map` and `ap` use the same rules regardless of any law request or optimization switch.

The local representation permits independent scalar and structural values and statically known functions. Keep callable values and their captures out of the public ABI. Reject unresolved targets, borrowed storage, ownership transfers or a suspension that would require an unsupported saved closure. Check recursive expansion and tail cleanup before lowering.

A local variant may contain a function on just one alternative. At a control-flow join, all paths carrying the function must agree on its target or on the source of the anonymous function. Merge the independent captures on the corresponding edges. An absent callback on an inactive alternative supplies neither an invocation nor evidence of a different target. In `ap`, evaluate both operands before choosing a branch and preserve the first failure for the standard Result instance.

### Fixed-arity tuple expansions

LLVM may specialize a resolved private `tuple_all` or `tuple_sequence` instance in the caller, including a statically known curried constructor and its independent captures. Required specialization still runs with `--no-inline`. Each operand is evaluated exactly once before dispatch, in tuple order. Preserve fixed arity, nested field boundaries, the actual selected operations, errors and exceptional exits. A local representation does not expose callbacks or arbitrary tuples through the native ABI. Check ownership, cleanup and suspension separately.

For a [tuple law request](09-proof-erasure.md#tuple-laws), bind the source function and request in the checked interface and repeat verification on import. Check each selected concrete expansion again after erasure, including the input order and bindings on the success and failure paths. Missing expansions or changed field identities block publication.

### Verified slice write selection

`slice-put-v1 module:function/5 line:column` selects the `checked_sub_mut` location in the [exclusive slice write contract](09-proof-erasure.md#exclusive-slice-writes). Bind the operation to both source locations and the actual borrowed view. The contract can appear alone or among the selections of a checked interface. A final synchronous call lending a local buffer to the writer retains the owner until the result or exception returns. Its cleanup continuation prevents a tail jump. Reject recursive transfers that would accumulate such continuations. Repeat all checks on import. It carries `runtime=unbound`. Verify the native relative bounds, initialized ranges, fault paths and ownership separately, including extreme machine indices.

### Exception lowering

Represent [exception sequencing](01-syntax.md#exception-propagation) at compile time. Lower a successful bind to the next operation and a raise to the active exceptional exit. Join only normal results and keep their full intermediate representation. A handler or cleanup must finish before delivering a result to its consumer. Preserve ownership and pending values or exceptions across a wait under the existing process stack rules. Only success permits reading a callee result. Leave the caller's output untouched on an unhandled exception.

Use ordinary control flow and SSA values within a synchronous segment. The abstraction itself requires no runtime wrapper, closure, heap allocation or dispatch through a monad interface. Keep the existing status ABI and the costs of the underlying operations, cleanup and suspension. Remove a check only when its outcome is established for that path. Purity alone supplies no such evidence.

### Literal error reasons

The LLVM target supports literal `error(Atom)` and `erlang:error(Atom)` in both tail and value positions, including individual operands. Match a supported `catch error:Atom` by the actual reason. Preserve protected cleanup and leave the result slot unread on failure. Keep the existing status values for recognized built-in exceptions. Allocate distinct negative signed 32-bit codes for additional error atoms across the complete source batch and publish their mapping in `error_atoms`. The same atom may also occur in a returned `{error,Atom}`. Such a value uses the ordinary positive result tag and must never be caught as an exception.

### Native integer division

For [integer division](04-numbers-layout.md#integer-division), check the divisor before an operation that can trap or produce an undefined result. Preserve the sign of the dividend for the remainder. In particular, evaluating the remainder alone must succeed for the minimum signed value and −1, even when the corresponding quotient would not fit in a signed slot.

The controlled integer ABI uses at most 128 bits for each scalar input and output. Intermediate results can be wider. Compute them exactly before checking the delivery range. A quotient outside the controlled result slot returns `integer_limit`, while a zero divisor returns `badarith` unless caught. Neither failure writes the output. An explicit checked conversion retains its ordinary tagged overflow result. Existing resource, machine-code and proof checks also apply to wider operations.

For [link-time optimization](#link-time-optimization-for-ordinary-host-objects), keep the independently linkable objects unchanged. The separate link inputs must preserve division and remainder semantics without introducing undeclared arithmetic helpers. Verify the same set of resolved native references required for other scalar operations.

### Native tail transfers

For a [bounded tail call](06-regions.md#bounded-tail-calls), use a loop backedge or a guaranteed transfer such as LLVM `musttail`. A removable optimization hint alone cannot establish a space bound. Check the actual calling convention and argument representation, including the presence or absence of a runtime context. Forward an incoming result pointer only when the callee can deliver the same result representation, status convention and ownership contract. An identical LLVM pointer type alone gives no such guarantee. A call through a known capture-free function reference must satisfy the same transfer checks as a call by name, in addition to the restrictions on the reference itself.

Finish fallible preparation and cleanup in the order required by the [result slot rules](06-regions.md#result-slots-and-tail-calls). No argument may rely on native scratch storage or a process region reclaimed by the transfer. A failure propagates its original status and leaves the outer destination undelivered. A suspension must still obey the existing wait-cycle, frame release and process affinity rules.

Check the generated paths with optimization disabled as well as enabled. Compare stack peaks under a fixed budget at increasing iteration counts. Include a control that must resume a pending `after`, and check that rejected cycles publish no partial artifacts.

### Native match failures

The LLVM [match failure](02-types.md#ordered-pattern-coverage) statuses distinguish function entry, `if`, `case` and `try … of`. Publish them in the ABI report as `function_clause`, `if_clause`, `case_clause` and `try_clause`. Preserve `match` for a failed ordinary `=`. Keep failures disjoint from successful tagged results and from a literal atom used in place of a tuple reason. A failed call leaves its caller's result slot untouched.

Use signed 32-bit status values at the host boundary. Read the status and literal atom tables separately. For example, `erlang:error(case_clause)` uses the `error_atoms` table and a different status from a failed `case`.

| `status` key | Signed code | Example handler |
|---|---:|---|
| `match` | 3 | `error:{badmatch,_}` |
| `function_clause` | 14 | `error:function_clause` |
| `if_clause` | 15 | `error:if_clause` |
| `case_clause` | `-2147483648` | `error:{case_clause,_}` |
| `try_clause` | `-2147483647` | `error:{try_clause,_}` |

These handlers can distinguish the reason without reading the matched value. Reject a native handler requiring a payload or trace the target cannot deliver. Apply all static escape checks to the complete source failure value before lowering. An ABI status never grants permission to expose a restricted value.

### Numeric sequence loops

For the [ordered array operations](10-library.md#native-execution-of-numeric-sequences), report whether a chain uses one traversal or separate stages. A combined stage has no intermediate array or vector allocation. Explicit allocation, calling conventions, bounds and resource cleanup remain in force. A value held in private scratch storage cannot survive reuse of the current native frame.

### Typed cells across a suspension

A process can keep a live typed cell across a supported yield, receive or waiting child call. Its handle stays with the same process. Both immediate and deferred completion preserve the checked cell type, layout, operation and ownership. Correct attribution of a cell operation in a continuation requires the source site and the actual callback registered by its enclosing suspension. A matching function name alone is insufficient. Verify the operations before optimization and recheck retained native descriptors after optimization. A successful take consumes the cell once. Exit must reclaim a cell still held by a cancelled continuation.

### Cooperative process groups

A program that spawns children or materializes a PID from `self/0` uses the process driver with the native runtime. A direct send to the unshadowed `self()` can use the mailbox ABI alone. A local function named `self` is an ordinary function and must be evaluated before its result is used as a destination. A driver invocation owns a group of isolated processes. Each process has a distinct opaque PID, mailbox, resource context, stack quota and root set. Only the driver can allocate a PID. It cannot be forged by passing a native integer to a public entry. The initial process profile supports `self/0`, unlinked `spawn/1` and literal atom delivery to a PID. A direct host uses the process driver for such objects. A standalone executable contains the driver.

A supported spawn starts a known nullary function or a forwarding closure with independently copyable scalar values and PIDs. Capture data must be available when the child is queued. The child body runs in its own process and receives private copies. Reject borrowed memory, mutable owners and unresolved callbacks before generating code. Never execute child effects in the parent to obtain an argument. A child suspension cannot split the spawning function or its callers into resumable segments. Check parent and child cleanup and typed cell operations against their own continuation graphs. Return the new PID only after successful creation. Releasing a parent resource cannot invalidate a child's state.

Evaluate the destination before the message. A successful send evaluates to that message. The recipient selects the earliest matching message and its first matching clause, preserving the order of skipped messages. A send to an exited PID from the same group does not revive it. Each mailbox retains its own deadline across resumptions. An unlinked child's exception ends that child. It cannot unwind the parent.

The initial group scheduler follows [fixed system fiber ownership](#fiber-affinity). Queue new children and yielded processes at the tail of the owning fiber's local FIFO. A waiting process can be polled locally, but a poll without a delivery or timeout does not count as an execution turn. A waiting process must not block the driver while another can run. A source computation without suspension points can retain the worker. The standalone launcher stops remaining children when the original entry finishes, raises or is cancelled. Reclaim live children, pending continuations, resources and roots once, including on setup failures. Report child outcomes separately from the source entry's own result. The standalone link report identifies the scheduler, its per-group system fiber count, its lifetime ownership rule and the absence of work stealing.
