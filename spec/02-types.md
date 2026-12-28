# 02 Static types, pattern matching, and equality

[Specification](README.md) · [Previous — Modules and evaluation](01-syntax.md) · [Next — Generics](03-generics.md)

This chapter draws on `approved-plan.md`, lines 25–33, 478–520, 1034–1058, 1155–1172, 1211–1228, 1687–1701, and 1716. V1 checks ordinary types, coverage, and resource safety. V2 can narrow types further using dependent facts verified by the proof kernel.

## Value domains, subtyping, and constraints

Ebi statically checks integers, floating-point numbers, atoms, binaries, lists, tuples, records, maps, function values, and the unions and parameterized types built from them. A type denotes a set of permitted values. Structural subtyping requires a value to satisfy the target shape and its field constraints. A union admits values from any alternative. An intersection expresses conditions that hold simultaneously. A set difference can describe inputs remaining after a failed match. Intersection and difference are concepts used in the analysis here. The main plan defines no additional infix operators for them.

```erlang
-type response(A) :: {ok, A} | {error, atom()}.

-spec tag(response(integer())) -> negative | nonnegative | failed.
tag({ok, I}) when I < 0 -> negative;
tag({ok, _}) -> nonnegative;
tag({error, _}) -> failed.
```

The checker propagates expected types from the signature into the function body and infers actual types from expressions. In this example, `I` is known to be an integer. The first clause matches successful responses carrying a negative integer. The second receives only the remaining successful responses, whose integers are nonnegative. Removing the last clause leaves `{error, atom()}` uncovered, and the coverage check must detect the omission. Ordinary functions retain the exception semantics of match failure. For a function declared `total`, any reachable, unhandled match failure within its input domain must cause the totality check to fail.

Inclusion of one value domain in another does not by itself authorize changes to machine formats, resource permissions, writable location types, reference lifetimes, or cross-process capabilities. A value read as `0..1` can be used as `0..255`, for example. A view that permits writing 255 cannot point to a location that accepts only 0 and 1. See [Layouts and views](04-numbers-layout.md) and [Borrowing](05-ownership.md).

## Facts along control-flow paths

1. For each pattern, determine the sets of values that match and fail to match, then account for guards. Use only facts that hold in the current branch. Two calls with identical source text produce two separate evaluation results. At a join, retain facts supported by every incoming path or preserve explicit path conditions.
2. Track both coverage and ownership state across `case`, `if`, function clauses, `try`, `receive`, timeouts, short-circuit evaluation, exceptions, and recursive calls. If eliminating a path depends on an arithmetic result, complete the corresponding proof first. A proof that a branch is unreachable cannot assume that very conclusion.
3. A write or a call that may write invalidates facts about all previous contents that could overlap the write, including on exceptional paths. The checker may retain facts about provably disjoint data, as well as lengths and capacities that the operation cannot change. The same rule applies to writes through fields, aliases, generics, and external calls.
4. Even when the proof has the required scope, check that the evidence applies to the resource, capacity, offset, length, and liveness state of this access. Identity evidence for one buffer cannot be reused for a different buffer of the same type.

## External values

Suppose the only declaration of `ext:pos/0` is in a handwritten `.hrl` file, and the checker has verified that `index/2` accepts `vec(N, A)` and `fin(N)`. This V2 example establishes the evidence before using the index.

```erlang
-spec read_one() -> atom().
read_one() ->
    case ext:pos() of
        I when is_integer(I), I >= 0, I < 1 -> index([ready], I);
        _ -> out_of_range
    end.
```

Even if the handwritten declaration gives the return value as the constant `0`, the initial value is still unknown for proofs, narrowing, and reachability analysis. The compiler must preserve the defensive branch. A successful check establishes that `I` is an integer and `0 ≤ I < 1`. Replacing `I` in the example with a second call to `ext:pos()` fails static index verification. A wrapper’s claim to return `0` is also insufficient. Evidence must come from an actual check, a trusted primitive, or a proof corresponding to this evaluation. If evidence is insufficient, report `E_UNTRUSTED_FACT` or `E_INDEX_EVIDENCE` and identify the source and use sites.

<a id="conditional-match"></a>

## New versions and mismatch branches

Infer each version’s type as a fresh binding and preserve the origin of the right-hand side’s value. Facts about the old version’s range, equality, and borrows remain usable only through a checked relation. For example, after updating `X` from 255 to `X + 1`, the compiler cannot use the upper bound of `byte()` to eliminate a check. A path that throws creates no new binding.

In a `maybe` block, the success branch of `P ?= E` narrows values as an ordinary pattern would. The mismatch branch retains the values from this evaluation that the pattern does not cover. The block’s type combines the final value on success with every reachable mismatch exit. When exact set difference is unavailable, conservatively retain all possible values. If `E` can return `{ok, T} | false | {error, bounds}`, the result of `maybe {ok, X} ?= E, X end` must accommodate `T`, `false`, and `{error,bounds}`. Mismatched values pass through without automatic wrapping or unwrapping.

## Observable equality

Comparisons use Ebi’s observable values, numeric categories, tags, and **every level of tuple nesting**. Differences in internal representation must preserve the comparison result. The operator `==` follows Erlang’s loose numeric comparison, and `=:=` tests exact equality. Values of different static types can compare equal.

| Expression or input | Result or requirement |
|---|---|
| `1 == 1.0`, `1 =:= 1.0` | `true` and `false`, respectively |
| `9007199254740993 > 9007199254740992.0` | `true`. Rounding the integer to binary64 first would lose the difference |
| Exact comparison of the integer 1 in `byte()` and `u8()` | `true`. The ABI format adds no observable runtime tag |
| `{1} =:= 1` | `false`. A one-field tuple retains its tuple boundary |
| `{1,2,3} =:= {1,{2,3}}` | `false`. The outer tuples have different field counts |
| `{1,{2,3}} =:= {1,{2,3}}` | `true`. Compare fields of matching shapes at each level |
| `left() =:= right()` with provably disjoint shapes | The result is known to be false. Evaluate in order, preserving any earlier exception, effects, and cleanup |

For `==`, `/=`, `<`, `=<`, `>` and `>=`, compare the mathematical integer to the exact value of the finite floating-point operand. Neither operand undergoes a lossy conversion for comparison. Compare floating-point values in different formats at a precision that preserves both operands. Exact equality distinguishes integers from floats and distinguishes the two floating-point zeros. The widths of two floating-point operands alone do not distinguish them. The same rules apply in guards and when comparing matching fields of tuples.

Construction, matching, projection, and comparison must all use the same shape. The proof model must also distinguish empty, one-field, flat, and nested tuples. If it cannot represent a comparison faithfully, the compiler must reject proofs that depend on it. See [Proofs and erasure](09-proof-erasure.md).

## Failure values and exception boundaries

In addition to the values bound by successful patterns, check any value that can enter a `badmatch`, `case_clause`, `try_clause`, or `function_clause` exception, appear among arguments in a stack trace, become a `catch` result, or serve as a process exit reason. These checks also cover explicitly thrown payloads, nested fields, and closure captures.

| Code or situation | Decision |
|---|---|
| `{ok, B} = ebi_mem:alloc(N)` | Allowed when the only failure values are error tuples containing no resources. Success acquires `B`. Failure follows the ordinary exception path |
| `ok = {ok, B}` where `B` is a restricted resource | Reject because the failure payload would expose `B` |
| Entry clauses have incomplete pattern coverage and the stack trace could carry restricted arguments | Prove that coverage is complete or use a checked entry point guaranteed to hide the arguments. Otherwise reject |
| Throwing a closure that captures a local reference, or using an arena sub-buffer as an exit reason | Reject at the escape site and identify the origin and the point of invalidation |

Cleanup after disclosure cannot make a payload leak safe. The compiler must never bypass these checks by changing the exception class or discarding the failure value. For ownership and cleanup order on exceptional paths, see [Ownership and destruction](05-ownership.md).
