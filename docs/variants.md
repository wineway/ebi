# Variants, native calls and bind specialization

A variant combines a tag with the fields specific to that alternative. In the [local option example](../tests/variants/local_option.ebi), the integer `I` is valid even when it equals zero. `missing` has no payload. Inspect the decisions with a native build.

```sh
build/native/ebi build tests/variants/local_option.ebi -O2 \
    --dump-runtime --emit-llvm --opt-report -o build/local
build/native/ebi build tests/variants/abi_roundtrip.ebi -O2 \
    --no-inline --emit-llvm --opt-report -o build/abi
```

## Representations

- The typed runtime dump records the alternatives, tuple arities, field types, source values, construction, tag tests and projections. Reordering the arms of a case does not change which payload is valid.
- Inside a function LLVM can keep the tag and payload in distinct SSA values. The compiler checks that reads of a result slot occur only on the success edge of the corresponding call. The [IR tests](../tests/variant_audit.cpp) deliberately alter the tested status, slot and projection paths.
- A private call can pass a single payload directly, use a tag and overlapping storage for disjoint alternatives, or reserve an unused value. For `none | {ok, 1..255}` the private layout can use zero for `none`. For `none | {ok, 0..255}` it needs 257 distinct states. The [ABI tests](../tests/variant_abi.py) exercise every state, including round trips with inlining disabled.
- An exported native call uses the [published aggregate ABI](../spec/11-runtime-interop.md#aggregate-abi). Only a successful call can publish a result. Private representation choices preserve the public entry and all pending cleanup.

Generic substitution can introduce several alternatives at once. For example, `extra(A) :: A | empty` applied to `none | {some,u8()}` has ordinals 0, 1 and 2. Placing the same argument inside `{value,A}` keeps it in its own field with a separate ordinal. The compiler preserves declared layouts, checks overlaps and never uses the order of a reduced set of intervals to assign constructor tags.

A tuple can use a tag already computed by the program. Given `K` of type `a | b`, the expression `{K,N}` selects the constructor for the current value of `K`. The compiler proves that each constructor fits its destination before emitting a dispatch. With unchanged tag order it can reuse an incoming ordinal. It cannot use an open `atom()` as evidence for a finite set of constructors.

## Passing a tagged value to native code

Build [aggregate_abi.ebi](../tests/variants/aggregate_abi.ebi) and inspect `aggregate_abi.abi.json`. The [host test](../tests/llvm_aggregates.py) defines C structures independently and checks the result bytes against them.

```sh
build/no-gc/ebi build tests/variants/aggregate_abi.ebi -O2 \
    --no-inline --layout-report --emit-llvm -o build/aggregate
```

The `tiny/1` entry accepts `none | {some,u8()}`. Its input points to two bytes. The caller supplies another two bytes for the result. Each constructor in the descriptor gives its logical tag, ordinal, tuple arity and payload layout. The first element of a tagged tuple is implicit in the ordinal.

| Input bytes in hexadecimal | Value | Result bytes on success |
|---|---|---|
| `00 FF` | `none` | `00 00` |
| `01 00` | `{some,0}` | `01 00` |
| `01 FF` | `{some,255}` | `01 FF` |

An input beginning with `02` fails with `badarg` and leaves the result bytes untouched. The host must provide a stable input and a separate result address. Read offsets and alignment from the descriptor at every level. Each active scalar is validated even if the function discards its argument. Inactive payloads and padding need no input initialization. In a tagged result the producer zeros both.

The report's `tagged` flag describes the **return status** convention. For `{ok,u32()} | {error,boolean()}`, `pass/1` receives an ordinary tagged input. On success it writes just the integer and returns zero. On failure it returns the atom number for `true` or `false` from the report. In `box/1` the entire Result is nested as data, with a constructor ordinal and a payload. A record called `ok` retains its declared layout.

At a branch join the compiler keeps the active constructor and the corresponding fields together. A shared tag can still describe different arities or disjoint field domains. Records with different tags occupy separate arms. A shared projection reads the requested position from the active record and preserves any nested record identity. A checked caller and callee can order their constructors differently. The compiler matches their identities and only remaps the ordinals that differ. The [two-module example](../tests/variants/aggregate_client.ebi) exercises this with both source and checked interfaces. A [suspended process](../tests/variants/aggregate_wait.ebi) retains the live logical fields on its data stack and can resume after the original host storage has changed.

## Integer fields and range checks

The [integer domain](../spec/11-runtime-interop.md#integer-domain-abi) describes the allowed values separately from their physical width. In `direct/1`, excluding 11, 44 and 55 leaves four intervals of a single signed integer. Known values keep this evidence through projection, branch joins and private calls. A narrower physical write uses the established bounds when they suffice. Host inputs with gaps still need a membership check, and computations can still fail if their result exceeds the delivery range. A synchronous tail call can forward its result destination when each callee domain is contained in the caller's domain and the [complete native representation](../spec/11-runtime-interop.md#native-tail-transfers) and status convention match. For example, excluding 11 from an `i32()` keeps the same carrier. Excluding zero from a byte payload can change how an option encodes absence and require repacking. The [integer tests](../tests/llvm_integer_domains.py) inspect LLVM IR and machine code with inlining disabled as well as executing both builds.

When a match excludes zero from `integer()`, the remaining negative and positive intervals share a signed 128-bit carrier. A caller entering with `neg_integer() | pos_integer()` must still pass a nonzero value. Reordering those alternatives preserves the ABI. A wholly nonnegative unbounded integer uses all 128 unsigned bits. Delivering a result outside the selected limits reports `integer_limit` and leaves the output untouched.

## Local callbacks with captures

In [above/2](../examples/laws/use_laws.ebi), `test(Threshold)` constructs a local function. The Result stores this function and `ap` applies it to the successful input. The native entry takes two integers and writes a Boolean on success. The caller never needs a closure layout. The [worked example](rocq.md#interface-laws) checks both operations and links a C++ host.

Ebi can specialize a named function or a local function with independent captures, including another known callback. When control flow joins two closures from the same expression, each capture follows its own incoming edge. An absent function on a failure alternative cannot be invoked. Unresolved or conflicting targets, resource captures and preserving a closure over a wait remain unsupported. The [execution tests](../tests/llvm_closures.py) check these limits and compare callback construction, invocation order and errors under all four optimization levels.

## Comparing a bind with ordinary control flow

The [generic example](../tests/variants/bind_values.ebi) uses the same operation in `case`, `maybe` and a behavior call. It depends on the [option implementation](../tests/variants/bind_option.ebi) and the test suite's `monad` declaration.

```sh
PYTHONPATH=tests python3 -B -c 'from monad_fixtures import MONAD; print(MONAD,end="")' > build/monad.ebi
build/native/ebi build tests/variants/bind_values.ebi tests/variants/bind_option.ebi \
    build/monad.ebi -O2 --emit-llvm --opt-report -o build/bind
```

Read `build/bind/bind_values.abi.json` alongside the two LLVM files. The `binds` array identifies the source form, selected target, success projection and failure path. `variant_costs` reports retained instances, specialized calls, packing and unpacking sites. `variant_fusion` compares the tag tests before and after optimization. In the three-step `chain/2` example on LLVM 21.1.8, seven tag tests reduce to zero at O2. These counts describe the generated functions. They are not a time or allocation guarantee.

The compiler checks the actual selected implementation and resolved callback before forwarding a failure or specializing an application. When the entire chain is in tail position, the return convention agrees and no cleanup remains, each edge can finish directly. Other calls preserve the continuation. A [custom implementation](../tests/variants/bind_custom.ebi) can change that failure. Arguments are evaluated once in source order, even when the callback body does not run. The [edge tests](../tests/variant_edges.py) check errors, cleanup, transfers, waiting and resumption separately.

| Build option | Comparison |
|---|---|
| `--no-variant-layout` | Disable local and private variant layouts. A shape with no earlier representation can then be rejected. |
| `--no-monad-normalization` | Keep the original bind control flow. |
| `--no-inline` | Keep ordinary native calls out of line. Required specialization of a known callback still takes place. |

Run the [registered tests](../tests/README.md#variant-and-verification-tests) with `ctest --preset native -R '^(variant_|llvm_(aggregates|integer_domains)$)' --output-on-failure`.
