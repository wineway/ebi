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

<a id="aggregate-consistency"></a>

## Tuple, list and map types at function boundaries

Check an argument against its parameter and every normal return against the declared result. A binding preserves the possible values of its expression. At a control-flow join, include every alternative that can return normally. A path that raises supplies no value. Check its expressions and preserve its effects under the [exception rules](01-syntax.md#exception-propagation).

When a union supplies the expected type, use the alternatives compatible with the constructor's shape to determine the context for its fields. The order of the alternatives cannot select a numeric format. For example, a direct `[1.5]` has a list context in `none | [f32()]`. In `F = 1.5, [F]` the binding has already fixed the type of `F`. Check the completed value against the entire original union, including any relationships between fields.

- A tuple must have the required arity and satisfy each field in order, at every level of nesting. In a union such as `{ok, byte()} | {error, atom()}`, the tag and payload must belong to the same alternative.
- The empty list satisfies `[T]`. Each element of a nonempty list must satisfy `T`, and its tail must be a proper list of that element type. For example, `[1,2]` and `[]` satisfy `[byte()]`. A possible result of `[3,256]` violates the same contract.
- Map constraints apply by key, independently of field order. A required key (`:=`) must be present. An optional key (`=>`) may be absent. Its value must satisfy the field type whenever it is present. Extra fields are allowed. Account for the last write to a key and every possible overlap with a computed key. An unspecified field in an open map has no guaranteed absence or value type.

For example, if `M` can be either `#{}` or `#{id => wrong}`, passing `M` to a function expecting `#{id => byte()}` must fail. Passing the selection directly and binding it first have the same obligation. The empty alternative cannot erase the incompatible field on the other path. The literal `#{}` is known to be empty. The type `map()` gives no information about which keys exist.

Two writes through the same binding, as in `#{K => wrong, K => 1}`, leave the second value at that key. All the expressions still run in source order until one raises. Two different variables of the same type may refer to different keys. A projection from several possible shapes must cover all values that the projection can return.

These rules preserve the existing constraints on [numeric formats](04-numbers-layout.md), [resource ownership](05-ownership.md) and [indexed values](08-dependent-types.md). They introduce no implicit container conversions.

## Ordered pattern coverage

Evaluate the arguments or scrutinee once, in source order. Try each clause against those original values. A fresh name binds a value. A repeated name requires exact equality with its previous binding. The wildcard `_` never binds. A failed pattern discards its tentative bindings. The first matching clause whose [guards](01-syntax.md#guard-evaluation) succeed selects its body. A later failure in that body never retries a sibling clause.

Start with the product of the input domains. Intersect each pattern with the remaining inputs, preserving correlations between arguments, tuple fields and guard alternatives. Subtract only the inputs proved to be covered. For example, `same(X,X)` covers just the two equal pairs of booleans. The two unequal pairs remain. A guard `X < 0 orelse X > 2` on an integer leaves the inclusive interval `0..2`. An immutable captured variable contributes a separate coordinate to the analysis. In `case B of _ when A -> 1; _ when not A -> 2 end`, the two guards cover both values of a boolean `A` independently of `B`. Only the matched value appears in a `case_clause` payload. A test that raises an exception never transfers control to the next clause.

Reject a clause proved unreachable or incompatible with the input. For an ordinary function, report `W_NON_EXHAUSTIVE` at the selection site. For example, `pick(true) -> 1.` leaves `false` uncovered on `boolean()`. With `-total`, a proven hole in a closed input domain is an `E_NON_EXHAUSTIVE` error. Show an uncovered input when established and distinguish uncertainty from a proven example. Keep a failure path in the executable code. An unproved match cannot discharge a totality, dependent type, external input or [escape check](#failure-values-and-exception-boundaries). Existing proof obligations still require checked evidence.

| Selection with no successful clause | Exception |
|---|---|
| Function entry | `error:function_clause` |
| `case V of … end` | `error:{case_clause,V}` |
| `if … end` | `error:if_clause` |
| `try … of … end` with protected result `V` | `error:{try_clause,V}` |
| Ordinary match `Pattern = V` | `error:{badmatch,V}` |

Here `V` is the complete original value. A failure in `of` occurs outside that `try`'s handler. Run pending cleanup on exceptional exits. An unmatched `catch` rethrows the original exception. An unmatched `receive` leaves the message available. [Conditional matches](01-syntax.md#immutable-versions-and-conditional-matching) preserve their own mismatch behavior.

The compiler may share discrimination of a literal or a tag when it preserves clause order for every input. It must retain all later tests for that key in order, including repeated names, nested patterns and guards. Sharing must preserve evaluation counts, exceptional exits, ownership and cleanup.

## Facts along control-flow paths

1. For each pattern, determine the sets of values that match and fail to match, then account for [guards](01-syntax.md#guard-evaluation). Track success, a normal false result and an exceptional exit separately. Only a normal false result lets the next guard sequence assume that the test was false. Use only facts that hold in the current branch. Two calls with identical source text produce two separate evaluation results. At a join, retain facts supported by every incoming path or preserve explicit path conditions.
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

Each `maybe` layer selects at most one unary constructor. The inputs are the right sides of `P ?= E`, `P <- E`, and the field `t <- E` of a version statement. A registered named Monad application or a constructor constrained by the Monad interface selects a receiver. A single field step or a single `?=` suffices. The result type can constrain an ambiguous operation. A final expression, an ordinary match, a comma, a version using `t = E`, and a surrounding block cannot activate chaining by themselves. Reject conflicting named receivers, even when the alternatives have identical shapes. Never infer a receiver from tags or layout. An explicit nested block contributes only its result as an expression.

Joining structurally equal values must preserve the possible named receivers of each projection. Align maps by key, positional fields by index and sums by the alternatives that can supply a field. A successful cell read or take carries the evidence of the possible payloads. Equal storage does not settle constructor identity. If projecting the selected field leaves a choice of different receivers, reject implicit dispatch regardless of the order of the branches. A conflict in an unrelated field does not select a receiver.

A join selects a named constructor only when every returning alternative supplies that constructor. Joining one named application and an ordinary structural value leaves an ordinary value. Retain the possible names for subsequent joins. For example, if `L` and `R` have different named receivers and `P` is their common unnamed expansion, joining `L` with the join of `P` and `R` is still ambiguous at a step. Branch order, grouping and projection through a container must not change this decision. This evidence requires no runtime discriminator.

The receiver constraint follows the complete step result through a statically determined projection. For example, if `wrap(X)` has type `M(A)` with `M :: monad()`, the result of `map_get(k, #{k => wrap(X), tag => T})` constrains `M` when used as a step. This constraint does not apply to `T`, or to an earlier write superseded by the selected field. For a finite choice of callbacks of the requested arity, consider each declared return type. Knowing these declarations does not establish that a call is valid. Check the arguments, modes and effects of each reachable call under the ordinary rules. A declaration on a statically discarded continuation still participates in selection. The continuation itself never runs. A statically known index or key selects the same declaration whether written as a literal, a constant expression, or a binding with that singleton type. Use the ordinary expression rules for that fact. Do not execute the expression or introduce a proof obligation to recover information from a discarded path.

In an ordinary `maybe` block, the success branch of `P ?= E` narrows values as an ordinary pattern would. The mismatch branch retains the values from this evaluation that the pattern does not cover. The block’s type combines the final value on success with every reachable mismatch exit. When exact set difference is unavailable, conservatively retain all possible values. If `E` can return `{ok, T} | false | {error, bounds}`, the result of `maybe {ok, X} ?= E, X end` must accommodate `T`, `false`, and `{error,bounds}`. Mismatched values pass through without automatic wrapping or unwrapping.

In a Monad block, strip exactly one layer of `M(A)` at each selected step. Check the pattern or the replacement field against `A`. A plain step passes its complete value directly, including before the first call to `bind/2`. The continuation can change the payload type. Its result must fit `M(B)`, with no implicit `pure`. Check constructor identity and preserve each step’s choice during specialization. For example, in `-spec whole(T) -> T.` the body `maybe X ?= V, X end` matches the whole `V : T` even in an instance where `T` is a named Result.

Apply ordered pattern coverage including existing bindings and repeated variables. Only a possible mismatch requires an additional checked `fail(atom()) -> M(B)` operation. Report a missing operation at the pattern with an uncovered input or the unresolved coverage condition. A field replacement has no pattern. Complete all tests before transferring ownership from a destructured input. A mismatch passes only the reason atom to `fail/1`. The responsible holder releases each remaining owner once.

## Observable equality

Comparisons use Ebi’s observable values, numeric categories, tags, and **every level of tuple nesting**. Differences in internal representation must preserve the comparison result. Values of different static types can compare equal.

For `==`, `/=`, `<`, `=<`, `>` and `>=`, **both numeric operands must have the same comparison type**. Reject incompatible operands with `E_NUMERIC_COMPARISON` at the operator, before constant folding or code generation. This rule applies in expressions and guards. Apply it recursively to corresponding tuple fields, list elements and values at matching map keys. Only tuples of equal arity have corresponding fields. Map keys retain exact identity. Where a computed key may coincide with another key, check the possible values at that key without assuming the key is present.

- Each machine integer format and each machine floating-point format is a distinct comparison type. Equal bit widths, equal ranges and lossless widening do not permit implicit conversion. Type aliases for the same format are interchangeable. A guard that narrows a machine integer's range preserves its format.
- Ordinary integer ranges and dependent integer bounds refine `integer()`. They do not select a machine format. Ordinary `float()` is distinct from the machine formats. Narrow a union such as `number()` before comparing if its alternatives would require different comparison types. An open type that may contain numbers must supply enough evidence to determine one numeric comparison type.
- A numeric literal, optionally signed, can take the other operand's type within its own numeric category. An integer literal must fit the target format. A decimal literal rounds directly to the selected precision. An integer literal and a decimal literal never supply each other's type. A literal bound to a variable is already typed. It cannot be reinterpreted by a later comparison. A previously typed value requires an explicit conversion to change format. See [Numeric comparisons](04-numbers-layout.md#numeric-comparisons).

Numeric equality identifies the two floating-point zeros. Ebi's separate exact equality (`=:=`) compares observable values across types. It distinguishes the two signed zeros as well as integers from floats. Different storage formats alone do not distinguish equal values. Exact inequality (`=/=`) gives the opposite result. Even when the result is statically known, evaluate both operands from left to right and preserve failures, effects and cleanup.

| Expression or input | Result or requirement |
|---|---|
| `1 == 1.0`, `1.0 /= 1` | Reject with `E_NUMERIC_COMPARISON` |
| `9007199254740993 > 9007199254740992.0` | Reject. An explicit binary64 conversion could round away the difference |
| `1 =:= 1.0`, `1 =/= 1.0` | `false` and `true`, respectively |
| `X < Y` with `X : i32()` and `Y : u64()` | Reject with `E_NUMERIC_COMPARISON` |
| `X == Y` with `X : f32()` and `Y : f64()` | Reject with `E_NUMERIC_COMPARISON` |
| `X == Y` with `X : byte()` and `Y : u8()` | Reject. Only `u8()` fixes a machine format |
| `X >= 0` with `X : i32()`, `1.5 == Y` with `Y : f32()` | Accepted. Each literal has a unique compatible type |
| `1.5` in `f32()` compared with `1.5` in `f64()` using `=:=` | `true` |
| `0.0 == -0.0`, `0.0 =:= -0.0` | `true` and `false`, respectively |
| Exact comparison of the integer 1 in `byte()` and `u8()` | `true`. The ABI format adds no observable runtime tag |
| `{1} =:= 1` | `false`. A one-field tuple retains its tuple boundary |
| `{1,2,3} =:= {1,{2,3}}` | `false`. The outer tuples have different field counts |
| `{1,{2,3}} =:= {1,{2,3}}` | `true`. Compare fields of matching shapes at each level |
| `{ok,{1}} == {ok,{1.0}}` | Reject with `E_NUMERIC_COMPARISON` |
| `left() =:= right()` with provably disjoint shapes | The result is known to be false. Evaluate in order, preserving any earlier exception, effects, and cleanup |

Construction, matching, projection, and comparison must all use the same shape. The proof model must also distinguish empty, one-field, flat, and nested tuples. If it cannot represent a comparison faithfully, the compiler must reject proofs that depend on it. See [Proofs and erasure](09-proof-erasure.md).

## Failure values and exception boundaries

In addition to the values bound by successful patterns, check any value that can enter a `badmatch`, `case_clause`, `try_clause`, or `function_clause` exception, appear among arguments in a stack trace, become a `catch` result, or serve as a process exit reason. These checks also cover explicitly thrown payloads, nested fields, and closure captures.

| Code or situation | Decision |
|---|---|
| `{ok, B} = ebi_mem:alloc(N)` | Allowed when the only failure values are error tuples containing no resources. Success acquires `B`. Failure follows the ordinary exception path |
| `ok = {ok, B}` where `B` is a restricted resource | Reject because the failure payload would expose `B` |
| Entry clauses have incomplete pattern coverage and the stack trace could carry restricted arguments | Prove that coverage is complete or use a checked entry point guaranteed to hide the arguments. Otherwise reject |
| Throwing a closure that captures a local reference, or using an arena sub-buffer as an exit reason | Reject at the escape site and identify the origin and the point of invalidation |

Check the residual alternatives against the original permissions. For example, matching a tag may rule out the entire alternative containing a borrowed value. Narrowing a `borrow(boolean())` argument to `false` still leaves a borrow. This check also applies to one-shot closures and arena handles.

Cleanup after disclosure cannot make a payload leak safe. The compiler must never bypass these checks by changing the exception class or discarding the failure value. For ownership and cleanup order on exceptional paths, see [Ownership and destruction](05-ownership.md).
