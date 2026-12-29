# Ebi language specification

This specification defines the meaning of Ebi source programs, the static checks they must pass, and the guarantees the compiler must provide. Ebi uses `.ebi` source files and Erlang-style syntax for modules, expressions, pattern matching, exceptions, and concurrency. LLVM AOT is the sole code generation backend, and Rocq is the sole proof assistant. Memory contracts use Iris in Rocq. Ordinary programs run without a prover when they have no proof obligations and the user has requested no model.

`check` checks source code. `verify` can report proof and model results. By default, `build` publishes native object files and ABI descriptions in `out/`. You can select `--backend llvm` and `--prover rocq` explicitly. The host links and runs native code according to the ABI. A valid program may fall outside the capabilities of the current target or proof translation. In that case the compiler must report the limitation explicitly and preserve the contract.

The **design reference** is the 1,815-line version of `approved-plan.md`. Lines 1–58 and 1532–1559 describe the overall scope. The opening of each chapter cites more specific passages in that separate document. The [implementation stages](#stages) below relate the language rules to the development sequence. The prototype can change. Its current syntax, file layout, and runtime limits do not constrain the specification. See [implementation status](../docs/status.md) to find out which target capabilities are available today.

[Scheduling](11-runtime-interop.md#fiber-affinity) binds each process to exactly one system fiber for its entire lifetime. Several processes can share the same fiber. Schedulers must never steal work or transfer a process to another fiber. [Resident process frames](06-regions.md#resident-frames) hold live values across waits without packaging native locals. [Synchronous callees](06-regions.md#native-stack) can receive a native stack grant for nonescaping local objects even when their caller can suspend.

## A complete module

```erlang
-module(example).
-export([twice/1]).

-spec twice(byte()) -> 0..510.
twice(X) -> X + X.
```

`example:twice(255)` returns 510. `byte()` restricts the input range. The addition uses mathematical integers, so the result does not wrap at eight bits. Changing the result type to `byte()` would make the definition violate its signature. A host calling an exported native entry point must pass arguments according to the ABI. The required boundary checks must run before the code relies on the input range.

Save the module as `example.ebi` and choose the commands you need.

```sh
ebi check example.ebi
ebi check example.ebi --emit-interface -o interfaces
ebi build example.ebi --emit-llvm
```

Use `interfaces/example.ebii` for checked imports and `out/example.o` and `out/example.abi.json` for [linking and calling from a host](11-runtime-interop.md). `--emit-llvm` also saves the IR before and after optimization. The entry contract stays the same. Ordinary code without proofs requires no Rocq installation.

When working with a buffer, start with the parameter position. The examples below assume that `buffer()` resolves to `ebi_mem:buffer()`.

| Task | Signature or operation | State after the call |
|---|---|---|
| Allocate | `ebi_mem:alloc(byte_size(Data))` | A successful `{ok,B}` automatically gives the caller unique ownership of `B` |
| Read | Parameter of type `buffer()` or `borrow(buffer())` | The caller retains the original resource when the borrow ends |
| Modify | Parameter of type `borrow_mut(buffer())` | The caller retains the original resource when the exclusive borrow ends |
| Transfer the resource | `-spec pass(unique(buffer())) -> buffer().` | The caller can use the resource only through the result. The transfer itself requires no extra allocation |
| Return ordinary data | `ebi_mem:read/3` or `ebi_mem:freeze/1` | The first creates an independent snapshot. The second consumes the owner and returns the entire binary |
| Clean up | Default destruction or `ebi_mem:free/1` | Each path releases exactly once the resources it still owns |

The [`packet` module](10-library.md) distinguishes checked exports from host entry points. The [`points` module](06-regions.md) returns a stack object in the caller's region. The [`order` module](11-runtime-interop.md) requires a checked native entry point and zero GC heap allocation for a specific function.

## Chapters

| Chapter | Topics |
|---|---|
| [01 Modules, declarations, and evaluation](01-syntax.md) | `-spec`, [binding versions and conditional matching](01-syntax.md#versions), type shorthand, combining `-check` declarations, evaluation order |
| [02 Static types, pattern matching, and equality](02-types.md) | Structural subtyping, guards and coverage, external evidence, tuple boundaries, exception payloads |
| [03 Generics, type constructors, derivation, and tuple expansion](03-generics.md) | Higher-kinded types (HKT), `ebi:app`, behaviors, monads, specialization, derivation, variadic generics at fixed arity |
| [04 Numbers, native layouts, arrays, and slices](04-numbers-layout.md) | Machine integers and floats, records and algebraic data types, length and stride, invariance of mutable borrows, layout queries |
| [05 Ownership, borrowing, transfer, and destruction](05-ownership.md) | Parameter permissions, result origins, `Copy`, `Drop`, `Send`, quotas, cleanup timing, transfer guarantees |
| [06 Stacks, caller regions, arenas, and process isolation](06-regions.md) | `stack` placement, `local`, [native stack selection](06-regions.md#native-stack), caller-provided result slots, rollback on exception, tail recursion, restrictions on sending |
| [07 Function values, callback permissions, and effects](07-functions-effects.md) | [Automatic effect inference](07-functions-effects.md#inference), `pure`, `total`, proof functions, `once`, callback invocation counts, permission polymorphism, [suspension effects](07-functions-effects.md#no-suspend) |
| [08 Dependent types, indices, and capacity](08-dependent-types.md) | Dependent results, vector lengths, index subtraction, capacity and bounds, type universes |
| [09 Original propositions, proof checking, and erasure](09-proof-erasure.md) | Definitional equality, automatic proofs, normalization, interface laws, [scope of Rocq verification](09-proof-erasure.md#rocq-iris), [memory proofs](09-proof-erasure.md#memory-proof), computations retained at runtime |
| [10 Standard library interfaces and error semantics](10-library.md) | [`ebi_heap`](10-library.md#heap), `ebi_mem`, `ebi_array`, `ebi_slice`, dynamic errors, sequence evaluation and fusion |
| [11 LLVM AOT, runtime, and interoperability contracts](11-runtime-interop.md) | [In-place updates and costs](11-runtime-interop.md#updates), host entry points, target capabilities, ABI, layout checks, GC and suspension, separate compilation, loading, publication |
| [12 Ebi syntax extensions](12-grammar.md) | Grammar productions for the documented extensions, attribute forms, the distinction between syntax and semantic checks |

## How to assess a program

1. **Parse and resolve bindings.** Distinguish ordinary expressions, types, and index positions. Resolve names by declaration identity and arity, then combine the requirements on each function. Each code block stands alone by default. Examples with `-module` show the module context. A `-spec` without an implementation illustrates a contract. Code blocks labeled `erlang` may include Ebi extensions.
2. **Check language contracts.** Use the input domain and expected result to check ordinary types, coverage, kinds, permissions, callbacks, ownership, and origins. Ordinary calls must preserve restrictions on any fields they use. The compiler must never infer stronger parameter permissions from the function body.
3. **Verify the evidence.** Establish dependent conditions before ruling out paths or removing checks. Verify the [original obligations and their evidence](09-proof-erasure.md#proof-evidence) before erasure. Ordinary modules without outstanding obligations require no prover installation. Manual resources and higher-kinded types alone do not require formal proofs.
4. **Check the target.** Supported operations must preserve the specified results, the first exception, observable order, and cleanup. If the target cannot honor a mandatory representation, entry point, or allocation requirement, the build must report the problem. Dynamic interface errors and runtime exceptions still occur during execution.
5. **Distinguish requirements from permissions.** “Must” and “reject” impose constraints. “May” permits an implementation or a particular form of source code when its preconditions hold. Optimizations must preserve semantics. Observing no allocations in one execution cannot prove a zero-allocation guarantee.

<a id="stages"></a>

## Implementation stages and open questions

[Tagged tuple representations](04-numbers-layout.md#variants) preserve ordinary pattern matching. The [native aggregate ABI](11-runtime-interop.md#aggregate-abi) specifies constructor order, nested tuples, active fields and [integer domains](11-runtime-interop.md#integer-domain-abi). V1.3–V1.5 cover local representations, [static bind selection](03-generics.md#variant-bind), callback specialization and conditional matching. V1.6–V1.8 cover cleanup, suspension, [private calling conventions and artifact checks](11-runtime-interop.md#variant-abi). V2.5 checks that erasure preserves these observations.

The [typed heap and update design](../docs/heap-updates.md) adds `ebi_heap:cell(T)` for use with ordinary `case`, binding versions written `X := E`, and conditional matching inside a block with `P ?= E`. The first controls storage and the second controls bindings. `in_place` and `no_copy` have independent acceptance criteria. Even if the syntax is available and the program runs, the compiler must check each mandatory guarantee against the selected target.

[Rocq and Iris verification](../docs/rocq.md) checks original propositions, models, evidence, resource operations, and proof erasure separately. Rocq support extends only to propositions the compiler can translate faithfully and check. A proof of a pure proposition still leaves the runtime, ABI, and memory operations to be verified independently. See the [proof acceptance tests](../tests/verification/README.md).

| Target versions | Scope |
|---|---|
| V1.1–V1.3 | Declarations and entry points, effects of expressions and direct calls, ordinary static types, machine numbers, fixed resource permissions, owned results, control flow and destruction, native aggregates. Reserving a representation and enabling operations on it have separate acceptance criteria |
| V1.4–V1.5 | Generics, closures, HKT, tuple shapes, callbacks, regions, and higher-order effect analysis, followed by separate compilation under [effect contracts](11-runtime-interop.md#effect-interface), derivation, arrays and slices, independent resources, and native LLVM layouts |
| V1.6–V1.8 | Native runtime, views, exceptions, and suspension. Enable stack placement, result slots, and mandatory contracts per target. Compare native artifacts against source at each optimization level and check the runtime, calling convention, and publication process |
| V2.1–V2.5 | Original propositions, total functions, dependent types, capacity and numeric proofs, universes, induction, laws, and complete erasure. [Permission inference](07-functions-effects.md#permission-inference) preserves fixed modes and the read-only default for concrete resource inputs |
| V3 and independent extensions | The standalone runtime has separate acceptance criteria. V1 provides no default support for restricted shared storage, custom allocators, or cross-process ownership transfer |

[Explicit placement](10-library.md#placement) covers mandatory stack placement, typed objects with initial values, and uninitialized or zeroed byte buffers. Builds for the supported non-GC subset may disable the moving byte heap. Each optional capability requires separate checks on the target and at link time. This gives no general guarantee that an arbitrary program runs without GC.

The default configuration, `EBI_ENABLE_GC=ON`, provides explicit root registration, pinning, and collection for [movable read-only bytes and slices](../src/runtime/views.md). The first implementation of `gc:hint/1` accepts only [local byte literals](06-regions.md#gc-bytes). `EBI_ENABLE_GC=OFF` retains process resources, ordinary borrowed slices, and explicit placement. The runtime and native programs built in this configuration must have no dependencies on the root table, collector, or its exit hooks. Both configurations must follow the same ownership, quota, and region rules.

V1 and V2 exclude manual release of arbitrary managed values, raw pointer arithmetic, user-defined partial specializations that override implementations, and positional arguments of arbitrary arity. `stack N of ... end` is a candidate syntax. The full syntax of permission variables, inductive families, and dependent pairs remains open, as do the precise wire format for derived codecs and some library signatures. Examples cannot settle these choices.

See [implementation status](../docs/status.md) for feature dependencies and the [regression test guide](../tests/README.md) for the corresponding acceptance checks. The chapter introductions identify the passages in the design reference.
