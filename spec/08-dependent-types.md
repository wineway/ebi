# 08 Dependent types, indices, and capacity

[Specification](README.md) · [Previous — Functions and effects](07-functions-effects.md) · [Next — Proofs and erasure](09-proof-erasure.md)

This chapter draws on `approved-plan.md`, section 2 (lines 108–180, 218–234, 340–351, 429–435), section 3 (lines 946–955), section 4 (lines 1056–1071, 1151, 1200–1207, 1230–1234, 1250), and section 6 (lines 1551–1555, 1738–1742). The V2.2 acceptance criteria cover dependent functions, lengths, subscripts, constant specialization, and capacity. The V2.3 criteria cover universes, inductive families, dependent pairs, and dependent heterogeneous tuples.

## Values can determine types

| Form | Meaning |
|---|---|
| `ebi:nat()` | A nonnegative integer |
| `ebi:nat(N)` | A value equal to the natural number index N |
| `ebi:fin(N)` | An integer I satisfying `0 ≤ I < N`. There are no valid subscripts for `fin(0)` |
| `ebi:vec(N, A)` | A list of exactly N elements of type A |
| `ebi:buffer(N)` | A buffer indexed by its capacity in bytes |
| `ebi:val(K, T)` | Binds the input value K in a signature and constrains it to type T |
| `ebi:type()`, `ebi:app(payload, K)` | The first form declares that a function returns a type. The second applies the resolved target to index K |
| `ebi:add(M, N)`, `ebi:sub(M, N)` | Addition of natural number indices and subtraction subject to a nonnegativity precondition |

A dependent function (Π) allows the result type to vary with the input value. A dependent pair (Σ) packages a value with data whose type depends on that value. Matching the first component must narrow the type of the second using the same binding. The compiler may erase proofs, types, and indices used only statically. It must retain all fields needed at runtime.

A vector model may represent `vec(N, A)` by a list of elements of type `A` paired with evidence that its length is `N`. Recursion on the tail must establish the new length. Indexing requires a proof for the same vector and the same index. Eliminate an empty-vector lookup by contradiction from its `fin(0)` premise. When matching two vectors with a shared length, prove each unequal-length branch impossible before omitting it. An impossible branch supplies no default element.

## Shared lengths and coverage

```erlang
-total([zip/2]).

-spec zip(vec(N, A), vec(N, B)) -> vec(N, {A, B}).
zip([], []) -> [];
zip([X|Xs], [Y|Ys]) -> [{X, Y} | zip(Xs, Ys)].
```

Both inputs and the result share `N`. The call `zip([1,2], [a,b])` returns `[{1,a},{2,b}]`. The compiler rejects `zip([1,2], [a])` statically because the lengths differ. Dynamic inputs require an equal-length check first. Only a proof of equal lengths rules out the cases where exactly one list is empty and establishes that the two clauses are exhaustive. The recursive call uses two tails of equal length.

```erlang
-check({append/2, [total]}).

-spec append(vec(M, A), vec(N, A)) -> vec(ebi:add(M, N), A).
append([], Ys) -> Ys;
append([X|Xs], Ys) -> [X | append(Xs, Ys)].
```

The empty case returns a list of length N. The nonempty case adds one element to the result of the recursive call on the tail. Returning only `append(Xs, Ys)` in the nonempty case would preserve the element type but leave the result one element short. The compiler must reject that definition. A [constant specialization request](03-generics.md) also cannot discharge the equal-length precondition of `dot/2`.

## Computing types with total functions

```erlang
-module(initial_value).
-export([initial/1]).
-total([payload/1, initial/1]).

-spec payload(text | count) -> ebi:type().
payload(text) -> ebi:binary();
payload(count) -> ebi:nat().

-spec initial(ebi:val(K, text | count)) -> ebi:app(payload, K).
initial(text) -> <<>>;
initial(count) -> 0.
```

In expression position, `payload/1` uses the fully qualified names `ebi:binary()` and `ebi:nat()`. The input `text` selects the result type `binary()`, and `count` selects `non_neg_integer()`. The expression `initial(count) + 1` evaluates to 1. The expression `initial(text) + 1` is a type error. Swapping the two return values also fails type checking.

The unified application syntax distinguishes types, value indices, and propositions by declaration. For example, if `plus/2` adds natural number indices, the result of `ebi:app(plus, N, 0)` is itself an index. Only targets that resolve to functions introduce call dependencies. Type-level functions must satisfy the requirements for visibility, effects, termination, and result category. See [constructor application](03-generics.md) for name resolution.

Suppose a single evaluation yields a subscript I of type `fin(N) | fin(M)`. The domain of the definition and the call site must both retain `0 ≤ I` and `I < N ∨ I < M`. Choosing either upper bound requires a proof. Coverage checking, projection, and dependent substitution must preserve the bindings and premises of each branch. Rocq checks the complete disjunction in the [original proposition](09-proof-erasure.md#proof-evidence).

## Index arithmetic

Ordinary integer subtraction `A - B` can yield a negative number. Natural number index subtraction `ebi:sub(A, B)` requires proof of **B ≤ A** before subtraction. Constants, symbolic expressions, substitutions, and cache hits all carry the same obligation. The truncated result of natural number subtraction cannot establish its own precondition.

| Expression | Decision |
|---|---|
| `ebi:sub(0, 1)` | Reject with `E_NAT_SUB` |
| `ebi:sub(0, N)`, given only that N is a natural number | Reject for lack of evidence that `N ≤ 0` |
| `ebi:sub(ebi:add(N, 1), 1)` | The nonnegativity precondition is provable. The result equals N |
| Ordinary expression `0 - 1` | −1. A natural number or unsigned destination still requires a range check |

Proofs about machine integers use mathematical integers or natural numbers with upper and lower bounds. They retain the original operations, target bit widths, signedness, and conversion points. Even when the final result fits, intermediate steps still require any necessary widening or checks. Conclusions about `usize`, `isize`, strides, offsets, and alignment must hold on the actual target. A premise can carry over to another target only if it also holds there.

`X := E` gives the index a new binding identity. A length proof about the old value still refers to that value. Substituting the new version requires a corresponding equality or a new proof. Index relations established by a successful conditional match are unavailable on the mismatch branch. The charge for `cell(T)` follows the [payload layout](04-numbers-layout.md#cell-layout) and stays the same when the cell holds a smaller number.

## Capacity and bounds

```erlang
-spec read_u8(borrow(buffer(N)), fin(N)) -> byte().
-spec write_u8(borrow_mut(buffer(N)), fin(N), byte()) -> ok.
```

Successful allocation or runtime validation establishes capacity. With `N = 256`, subscript 255 is valid and 256 is invalid. Bulk accesses and slices require `0 ≤ O`, `0 ≤ L`, and `O + L ≤ N`. The empty range `O = N, L = 0` is valid and cannot be dereferenced. Arrays also require checks on element counts, multiplication by the stride, byte offsets, and overflow in these calculations.

- The compiler must reject a call to a static interface if the evidence is insufficient. For unknown external input, validate the value from this evaluation first or use a dynamically checked operation such as `read/3` or `write/3`. A handwritten declaration or a second evaluation of the same expression supplies no evidence.
- Before removing a check, the compiler must match the original proof to the resource, capacity, index, offset, length, target integer representation, and path conditions of this access. A different object of the same capacity, a changed capacity, or stale facts about the contents cannot substitute for that evidence.
- Rocq can check arithmetic premises and pure models. Liveness, permissions, borrow exclusivity, and the actual ABI require independent checks. Dynamic entry points retain the necessary validation. A bounds proof alone grants no write permission.

<a id="allocation-capacity"></a>

### Returned number and actual capacity

Suppose `reserve(N)` computes `C = N + 1`, attempts to allocate a buffer, and returns `{ok,C}` on success or `{error,R}` on failure. If the only requirement is that the natural number in the success result equals `N+1`, both `alloc(C)` and `alloc(N)` can satisfy the return type. That equality establishes nothing about the actual capacity.

A [local allocation contract](05-ownership.md#memory-contract) additionally requires the proof to obtain the capacity from the successful step bound to that source operation, establish `returned number = actual capacity = N+1`, and check failure and cleanup. Filling the model with the expected value or selecting another allocation is invalid. The proof must also establish success when the size is valid, sufficient quota remains, and no other fault occurs. Under those conditions, `reserve(7)` fails the contract if it requests 7 bytes and returns `{ok,8}` or if it always returns an error.

## Universes, induction, and heterogeneous fields

The dependent type system distinguishes propositions from a hierarchy of type universes. In Rocq notation, if a constructor `M : Type@{u} -> Type@{v}` accepts `A : Type@{u}`, then `M A : Type@{v}`. This is a modeling requirement for V2.3. Both `M(A)` and `ebi:app(M, A)` preserve the same quantifier scope, argument order, and universe levels. Ordinary V1 higher-kinded types require no explicit universe annotations.

The first dependent models cover three forms. A length-indexed pair carries a natural witness and a vector with a proof that its actual length equals that witness. A closed type function over atom alternatives returns a type for every alternative. Its dependent consumer returns a value at the index selected by its argument. A linear indexed family has one empty constructor at zero and one nonempty constructor carrying an element and a strictly smaller tail at the preceding index. Translation must check the actual parameters, constructor identities, field order, indices, branch results and recursive calls. A definition outside these forms still requires a faithful model before verification can succeed.

For a finite, nonrecursive declaration with no indices, model the ordered alternatives as a sum. Each alternative carries a singleton for its qualified tag and its atom or tuple form, together with the ordered product of its fields. Quantify the declared type parameters in order. Require each constructor to return that same application. Resolve every field and nested declaration, including unused alternatives. Preserve bounded integer domains, finite floating-point bit patterns, product structure, record identity and exact array lengths. A record's identifier includes the byte length and spelling of its module, declaration and each field in order. The [declaration proof](09-proof-erasure.md#proof-evidence) is independent of the physical [cell layout](04-numbers-layout.md#cell-layout) and of any proof for a function that consumes the family.

Users declare inductive families with `-inductive`. They support dependent pattern matching, structural recursion, and well-founded recursion with a termination proof. An ordered sequence of types indexes a heterogeneous tuple. The compiler must preserve the length, positions, and dependent fields, and recursion may follow the structure of the sequence. The language plan does not yet give a full grammar for universe annotations, dependent pair construction, or `-inductive` declarations. The mathematical notation here is illustrative and does not imply that the parser accepts it as source code.
