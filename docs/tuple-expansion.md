# Sequencing fixed-length tuples and transferring resources

At the type level, `ebi:tuple_map(M, Ts)` preserves the number and order of fields. For example, if `Ts` is
`{integer(), binary()}`, the input type is `{M(integer()), M(binary())}`.
`ebi:tuple_sequence/1` combines the fields in order to produce `M(Ts)`. Each call takes a single tuple.

## Proving collection for arbitrary lengths

The [Result implementation](../examples/tuples/result.ebi) adds `-lawful(tuple_all, [all/1]).` to the checked export. The [client](../examples/tuples/collect.ebi) collects two integers and a nested Boolean tuple. Another call supplies two different failures. The [host](../examples/tuples/main.cpp) checks 25 comparisons and verifies that the first failure wins. It gets the batch-specific atom ID from the ABI report.

Use the [Rocq build environment](rocq.md#building-from-a-clean-directory) and run these commands from the repository root.

```sh
out=build/tuple-laws
"$EBI" build examples/tuples/collect.ebi -o "$out" -O2 \
    --emit-llvm --emit-interface --emit-rocq "$out/Tuples.v" --dump-core --dump-runtime
c++ -std=c++20 examples/tuples/main.cpp "$out"/*.o -o "$out/demo"
missing=$(python3 -B -c 'import json,sys; print(json.load(open(sys.argv[1]))["atoms"]["missing"])' \
    "$out/collect.abi.json")
"$out/demo" "$missing"
```

The compiler checks ten declarations for the template. The [four laws](../spec/09-proof-erasure.md#tuple-laws) cover the mapped length, round trip of all successes, the converse characterization of success and the exact first error. The induction ranges over finite lists of types and keeps the outer tuple intact, including at length zero. Each concrete expansion is also checked for the order of its branches, fields and bindings before and after erasure. Imports repeat verification from source.

Without the explicit request, ordinary collection needs no proof tools. The [native suite](../tests/llvm_tuple_expansion.py) compares both modes, including all 31 combinations of success and failure at lengths zero through four. It checks the behavior of a custom Applicative separately. The first-error law for `tuple_all` cannot override that implementation's choice in `tuple_sequence`.

## Borrowing fields or taking ownership

Save these definitions as `sequence.ebi`. Both versions can be used together. For ordinary data, use
`sequence/1`. To transfer ownership of buffers in the tuple, use `sequence_owned/1`
and make sure the caller owns every field.

```erlang
-module(sequence).
-export_ebi([sequence/1, sequence_owned/1]).

-spec sequence(ebi:tuple_map(M, Ts)) -> M(Ts) when M :: applicative().
sequence(Xs) -> ebi:tuple_sequence(Xs).

-spec sequence_owned(unique(ebi:tuple_map(M, Ts))) -> M(Ts) when M :: applicative().
sequence_owned(Xs) -> ebi:tuple_sequence(Xs).
```

The compiler selects an [Applicative implementation](generics.md) from the named field types or the expected result.
For example, if the expected result is `option:option({})`, an empty input calls `option:pure({})`.
Without context, `sequence:sequence({})` triggers `E_TUPLE_HEAD`.
If the only type information is `tuple()`, the checker cannot determine the field count and reports `E_TUPLE_SHAPE`.

[Permission inference](../spec/07-functions-effects.md#permission-inference) checks how an implementation uses generic inputs.
To require ownership at the interface, declare it explicitly in `applicative.ebi` for the argument of `pure/1`,
both arguments of `ap/2` and the inner callback.

```erlang
-module(applicative).
-kind M :: type() -> type().
-callback pure(unique(A)) -> M(A).
-callback ap(unique(M(fun((unique(A)) -> B))), unique(M(A))) -> M(B).
```

The implementation's permissions must match the interface used in the same compilation unit. Save this implementation as `result.ebi`.

```erlang
-module(result).
-behaviour(applicative, [result/1]).
-export_type([result/1]).
-type result(A) :: {ok, A} | {error, atom()}.
-export_ebi([pure/1, ap/2]).

-spec pure(unique(A)) -> result(A).
pure(X) -> {ok, X}.

-spec ap(unique(result(fun((unique(A)) -> B))), unique(result(A))) -> result(B).
ap({ok, F}, {ok, X}) -> {ok, F(X)};
ap({error, R}, _) -> {error, R};
ap({ok, _}, {error, R}) -> {error, R}.
```

To allow at most one callback invocation, use `once(fun((unique(A)) -> B))` in the `ap/2` signatures
of both the interface and the implementation. The callback may still be skipped.
`once` limits only the call count. The `unique(A)` annotation grants ownership of the field.

## Checking transfers and cleanup

Save these definitions as `client.ebi`. In the directory containing the four modules, run
`ebi check client.ebi --dump-core --dump-runtime`. Inspect the specialized permissions in Core
and check ownership transfers and cleanup in the representation after proof erasure.
This example uses nested resource scopes, so the current LLVM target still reports `E_LLVM_UNSUPPORTED` during `build`.

```erlang
-module(client).
-export([main/0]).

-spec make(binary()) -> buffer().
make(Data) ->
    {ok, B} = ebi_mem:alloc(1),
    ok = ebi_mem:write(B, 0, Data),
    B.

-spec collect() -> result:result({buffer(), atom(), buffer()}).
collect() ->
    sequence:sequence_owned({{ok, make(<<11>>)}, {ok, middle}, {ok, make(<<22>>)}}).

-spec main() -> tuple().
main() ->
    {ok, {A, Tag, B}} = collect(),
    {ebi_mem:freeze(A), Tag, ebi_mem:freeze(B)}.
```

Each field is evaluated once, from left to right, before entering `sequence_owned/1`. On success,
ownership of each buffer passes to the caller with the result. After freezing the two buffers in order,
`main/0` should return `{<<11>>,middle,<<22>>}`. Changing the middle field to `{error, bad}`
still creates both buffers. This Result implementation chooses the leftmost error and cleans up both buffers.
Custom implementations can choose a different error through their `ap/2` clauses. If evaluation or a callback
raises an exception, each scope cleans up the resources it acquired and has yet to transfer, then propagates the original exception.

`ebi:tuple_all/1` always selects the first error. It accepts only a unary Result of the form `{ok, A} | {error, atom()}`.
It also requires an explicit `unique(ebi:tuple_map(result, Ts))` annotation
to take ownership and move uniquely owned fields into the result.

## Callback forms the checker supports

The ordinary interface passes the tuple constructor to `pure/1` and calls `ap/2` in field order.
The interface that takes ownership starts with an empty tuple and adds each field in turn.
Each specialized `ap/2` preserves the original clauses, guards, and error selection. It expands `F(X)`
into a two-argument callback with no captures that takes ownership of the previous tuple and the current field.
Each instance must pass type, callback, ownership, and cleanup checks. Run `ebi check client.ebi --dump-core`
to inspect `instance result:ap/2` and the parameter permissions at each step.

The version that takes ownership currently supports types with a single `{Tag, A}` success case
and other cases distinguished by different tags or atoms. A successful `pure(X)` must return `{Tag, X}` directly.
`ap/2` may skip the callback or call it directly once in the same clause, as in `{Tag, F(X)}`.
Inspecting, hiding, forwarding, or repeatedly invoking this constructor triggers `E_TUPLE_CALLBACK`.
This restriction lets the compiler avoid capturing resources in closures. The usual ownership rules
still apply to reusing a buffer, transferring a borrowed field, or using a field again after transfer.
