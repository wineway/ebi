# Variants, private layouts and bind specialization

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
- Ordinary exports continue to use the [published native ABI](../spec/11-runtime-interop.md). A private layout does not establish an ABI for an unsupported public type or remove a resource's pending cleanup.

## Local callbacks with captures

In [above/2](../examples/laws/use_laws.ebi), `test(Threshold)` constructs a local function. The Result stores this function and `ap` applies it to the successful input. The native entry takes two integers and writes a Boolean on success. The caller never needs a closure layout. The [worked example](rocq.md#interface-laws) checks both operations and links a C++ host.

Ebi can specialize a named function or a local function with independent captures, including another known callback. When control flow joins two closures from the same expression, each capture follows its own incoming edge. An absent function on a failure alternative cannot be invoked. Named functions and distinct local lambdas can share a join, including checked closures that [borrow or own resources](contracts.md#reading-callback-permissions). The compiler keeps the selected target and its captures in SSA values. It evaluates arguments once and merges the owners remaining after each possible call. The backend still rejects unresolved targets and closures that would need to survive a wait. [Callback tests](../tests/llvm_closures.py) and [capture tests](../tests/llvm_captures.py) compare construction, invocation order, errors and cleanup under all four optimization levels.

## Comparing a bind with ordinary control flow

The [generic example](../tests/variants/bind_values.ebi) uses the same operation in `case`, `maybe` and a behavior call. It depends on the [option implementation](../tests/variants/bind_option.ebi) and the test suite's `monad` declaration.

```sh
PYTHONPATH=tests python3 -B -c 'from monad_fixtures import MONAD; print(MONAD,end="")' > build/monad.ebi
build/native/ebi build tests/variants/bind_values.ebi tests/variants/bind_option.ebi \
    build/monad.ebi -O2 --emit-llvm --opt-report -o build/bind
```

Read `build/bind/bind_values.abi.json` alongside the two LLVM files. The `binds` array identifies the source form, selected target, success projection and failure path. `variant_costs` reports retained instances, specialized calls, packing and unpacking sites. `variant_fusion` compares the tag tests before and after optimization. In the three-step `chain/2` example on LLVM 21.1.8, seven tag tests reduce to zero at O2. These counts describe the generated functions. They are not a time or allocation guarantee.

The compiler checks the actual selected implementation and resolved callback before forwarding a failure or specializing an application. A [custom implementation](../tests/variants/bind_custom.ebi) can change that failure. Arguments are evaluated once in source order, even when the callback body does not run. The [edge tests](../tests/variant_edges.py) check errors, cleanup, transfers, waiting and resumption separately.

| Build option | Comparison |
|---|---|
| `--no-variant-layout` | Disable local and private variant layouts. A shape with no earlier representation can then be rejected. |
| `--no-monad-normalization` | Keep the original bind control flow. |
| `--no-inline` | Keep ordinary native calls out of line. Required callback specialization and enabled Monad normalization still take place. |

## Comparing custom instances

The compiler specializes registered operations and statically selected callback targets, including [derived operations](../tests/permissions/higher.ebi) and [a custom state tuple](../tests/variants/journal.ebi). A custom `bind` may skip the continuation, translate its result, or run it multiple times. A [delayed instance](../tests/variants/late.ebi) defers matching and `fail/1` until its job is forced. Specialization must preserve that work and the order of effects. An operation with an unknown target or unsupported representation cannot assume the behavior of a standard Result.

When `ok` and `error` clauses are exhaustive and unguarded, the two arms can share a single status test. The [dispatch example](../tests/variants/dispatch.ebi) has a custom `bind/2` that starts both arms with the same event, then translates errors or invokes the callback twice. The shared event runs once after both arguments. With optional inlining enabled, the small status producer can expand at its call site. Its first operation and any failure still precede evaluation of the callback argument. [The host](../tests/llvm_dispatch.cpp) checks failures at every event, different arguments on the two arms and a guard that misses.

A private producer that directly returns a registered `pure/1` can specialize with its selected operation. Only a checked call to the matching constructor qualifies. The compiler emits the operand and the implementation of `pure/1` in order. In the [scalar Identity example](../tests/variants/identity_cost.ebi), a comparison is all the direct computation requires. An instance with the same scalar representation can still allocate or throw on `pure/1` and `bind/2`. The [host](../tests/llvm_identity.cpp) checks those events separately, including failures before the callback.

A private status producer can forward its arguments unchanged through a different named constructor. In [`redirect/2`](../tests/variants/bind_events.ebi), the selected `bind` still translates the error after the two forwarding calls disappear. [The tests](../tests/variant_bind.py) compare this function with its [direct implementation](../tests/variants/bind_reference/bind_events.ebi) at O0 through O3. The calls remain with `--no-inline`. Recursive forwarders also retain their call boundaries.

When a single-use callback is invoked directly at a join, the compiler can connect each incoming edge to its known target. A status consumed immediately by an exhaustive match can use the same rule. The compiler checks every use of the target and of the captured values before removing a dispatch. If both paths of an integer test only select a tag and existing values, the test can move past an intervening event to the point of use. The event stays in place and runs exactly once. An effect on one path, a second call or a payload needed on both paths can require keeping the selection.

Use an explicit `bind` to check behavior. For the cost comparison, implement the same instance directly, including its failure operations and required cleanup. The [native comparisons](../tests/monad_costs.py) record calls and instruction counts for both sides in `costs.json`. At O0 through O3, with and without optional inlining, they reject indirect dispatch and extra calls to each target. They compare instruction counts, branches and memory operations before and after optimization and in the object file. In the LLVM site counts, each `br` or `switch` counts as one branch. These counts describe the code emitted. The hosts check execution order and repetitions separately. Each report also records the ELF symbol size. These measurements apply to the tested programs and target. They do not establish a zero-allocation guarantee for an arbitrary instance.

Run the [registered tests](../tests/README.md#variant-and-verification-tests) with `ctest --preset native -R '^variant_' --output-on-failure`.
