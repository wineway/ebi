# 03 Generics, type constructors, derivation, and tuple expansion

[Specification](README.md) · [Previous — Static types and pattern matching](02-types.md) · [Next — Numbers and layout](04-numbers-layout.md)

This chapter draws on `approved-plan.md`, section 2 (lines 212–405), section 4 (lines 1124–1151), and section 6 (lines 1663–1681). The higher-kinded type syntax in V1.4 and specialization, derivation, and expansion in V1.5 are planned Ebi extensions. V1.4 can check several modules in a single compilation. Separate compilation becomes a requirement in V1.5. V2.2 extends these features to constant indices and proofs about shapes.

## Type parameters and constructor parameters

`A` denotes an ordinary type of kind `Type`. A unary constructor `M` has kind `Type → Type`. Applying it to a type yields an ordinary type. The following function can return its input unchanged for instances that permit copying or sharing.

```erlang
-spec keep(M(A)) -> ebi:app(M, A).
keep(X) -> X.
```

The two spellings in type positions denote the same application. Substitution for `M` and `A` uses binding identity and preserves the semantic identity of the constructor and the order of its arguments. Both spellings share instances and retain their own diagnostic locations. In an ordinary expression, `M(A)` still calls a function value.

| Form in a type or proposition | Resolution rule |
|---|---|
| `option(T)` | Look up the type constructor directly |
| `ebi:app(option, T)` | If a function of the same name and arity exists, use ordinary function resolution and report an error if the function check fails. Otherwise the compiler may select a visible unary type constructor |
| `M(A)`, `ebi:app(M, A)` | Infer the constructor’s kind from its declaration or use. Keep the application intact while uninstantiated, without guessing a concrete container |
| `ebi:app(payload, K)`, `ebi:app(plus, N, 0)` | Use the function signature to identify value indices and the result category. See [Dependent types](08-dependent-types.md) |

The target’s visibility, arity, parameter categories, and application result must all be compatible with the use. Reject attempts to use `integer()` as a unary constructor, an unapplied `M` as an ordinary type, or `M(A,B)` in a unary position. Also reject confusion between types and value indices or conflicting kinds for the same variable. Diagnostics should identify the declaration and use sites and give the expected and actual kinds. Ordinary higher-kinded types alone require no proof assistant installation.

When a formal parameter is a map with required constant keys, the compiler can infer type parameters from the corresponding fields of the argument. Match fields by key, allowing reordering and extra fields. Every reachable alternative of a union argument must satisfy the required key constraints. Check the whole argument after inference. Unknown keys, missing keys, or incompatible values cannot establish a successful match. This rule also applies to success values in [conditional matches](01-syntax.md#versions) and branches that return the original value.

Substitution can place a union directly inside another union. In a runtime value position, enumerate adjacent structural alternatives in source order, including alternatives introduced by a type argument. For example, substituting `none | {some,u8()}` for `A` in `A | empty` yields three alternatives. Keep each tuple and constructor field as a separate position. Preserve explicit layouts and usage restrictions, and retain the original checked applications, constructor bindings, contracts and proof terms. Do not discard duplicates or use this representation step to resolve overlaps.

<a id="generic-consistency"></a>

### Inferring and checking a shared type parameter

When several ordinary value arguments contribute types for the same type parameter, infer the union of their possible values. Collect contributions from direct arguments, tuple fields, list elements and required constant map keys, including nested occurrences. Matching a formal parameter together with its corresponding argument in a different order must give the same value domain. Evaluation still takes place once per argument in source order.

For example, consider these two signatures.

```erlang
-spec left(A, #{k := A}) -> ok.
-spec right(#{k := A}, A) -> ok.
```

For an `i32()` binding `X` and an `f64()` binding `Y`, both `left(X, #{k => Y})` and `right(#{k => Y}, X)` infer `A = i32() | f64()`. Each value retains its format. The union alone cannot justify a [numeric comparison](04-numbers-layout.md#numeric-comparisons) between these values. A result of type `A` must account for both alternatives. A function returning only its first parameter can express that distinction with separate parameters in `first(A, B) -> A`.

On a native call such as `pick(C,X,Y)` with signature `pick(boolean(), A, A) -> A`, the [mixed numeric representation](04-numbers-layout.md#numeric-union) carries the alternative selected by the callee. The caller may narrow the result before using it. Explicit specialization, automatic specialization and a checked module boundary must agree on the [calling convention](11-runtime-interop.md#numeric-union-abi).

During inference a partial solution for a type parameter cannot impose a final upper bound on another contribution, including one obtained from a branch. Preserve fixed requirements on the surrounding type. After solving, check every argument against the instantiated signature, all declared bounds and the result against its use. An optional or unknown key cannot establish the presence of a required field. A callback must accept the entire domain it may receive. The rules for indices, constructor identity, writable storage and [resource permissions](05-ownership.md#generic-ownership) continue to apply.

For `via(A, fun((A) -> ok)) -> A`, passing an `i32()` and a callback accepting `term()` leaves the result at `i32()`. The callback input constrains the values the function may pass to it. Use that input for inference only when there is no value candidate. Callback results contribute values in the ordinary direction. A direct floating-point literal can take a single known floating-point format from its context in either argument order. Bindings keep their original formats even when guards narrow them to the same singleton.

## Generic behaviors and static calls

Passing a constructor alone requires no behavior. Declare an interface before calling abstract operations. The callbacks in an interface share `M`, and each callback quantifies its own ordinary type parameters. The existing `-behaviour(Name).` form remains compatible.

```erlang
-module(monad).
-kind M :: type() -> type().
-callback pure(A) -> M(A).
-callback bind(M(A), fun((A) -> M(B))) -> M(B).
```

The implementing module substitutes its own type constructor for `M` and provides the corresponding `-spec` declarations, function bodies, and `-export` or `-export_ebi` declarations. This checked interface works with ordinary values.

```erlang
-module(option).
-behaviour(monad, [option/1]).
-export_ebi([pure/1, bind/2]).
-export_type([option/1]).
-type option(A) :: none | {some, A}.

-spec pure(A) -> option(A).
pure(V) -> {some, V}.

-spec bind(option(A), fun((A) -> option(B))) -> option(B).
bind({some, V}, Next) -> Next(V);
bind(none, _) -> none.
```

Another module can define `result(A)` as `{ok, A} | {error, atom()}`. Its `pure/1` wraps a successful value. On error, `bind/2` preserves the reason and skips the callback. The following caller works with either implementation.

```erlang
-spec chain(M(A), fun((A) -> M(B)), fun((B) -> M(C))) -> M(C)
    when M :: monad().
chain(Start, F, G) ->
    Mid = M:bind(Start, F),
    M:bind(Mid, G).
```

The types `A`, `B`, and `C` may differ. Both `bind/2` calls must use the same implementation. If the input and callbacks determine that `M` is `option:option/1`, both calls select `option:bind/2`. When `Start = none`, neither callback runs. If `M` is `result:result/1`, both calls select `result:bind/2`. When the first step produces `{error, bad}`, the second skips `G` and returns that error.

1. Check the definition against the abstract interface. Then use the arguments, callback signatures, and expected result together to determine the named constructor. Select only declarations checked in the constructor’s defining module or the corresponding derived implementation.
2. Never guess the implementation from `none`, the shape of a tuple, or load order. If there is insufficient information, require a signature containing a named constructor. If a value variable of the same name causes ambiguity, require a rename. Ordinary module variables keep their existing meaning.
3. Reject missing exports or callbacks, attempts to narrow a generic `bind/2` to integers alone, and mixed constructors. V1 permits one active implementation per constructor per interface. For duplicate declarations or a conflict with a derived implementation, report both source locations.
4. LLVM lowering must preserve the statically selected call target and instance. Continue checking against that implementation after inlining or specialization. Kinds, constructor parameters, and static constraints produce no runtime dictionaries or extra arguments. Retain every callback that must actually execute.

A constructor parameter such as `M` in `M(A)` carries its own identity before specialization. At a join, use the [same evidence as for an expanded application](02-types.md#new-versions-and-mismatch-branches). Two distinct parameters, or a parameter and a concrete constructor, cannot select one implicit operation merely because some future instance might coincide. The common name of two applications does not prove that a constructor is covariant. Check the full argument against the selected operation's signature. Keep both the decision and any unresolved origins on the erased variant shape. A proof template that consumes such a shape must check this evidence against the checked source. Only a selected operation may authorize specialization.

| Interface | Core operations and relationships |
|---|---|
| Functor | `map(fun((A) -> B), M(A)) -> M(B)` |
| Applicative | Provides `pure(A) -> M(A)` and `ap(M(fun((A) -> B)), M(A)) -> M(B)`, along with Functor. Derive `map(F,X)` from `ap(pure(F),X)` |
| Monad | The minimal implementation provides `pure/1` and `bind/2`. Register the derived Applicative and Functor. Derive `map(F,X)` from `bind(X, fun(A) -> pure(F(A)) end)` and `ap(MF,X)` from `bind(MF, fun(F) -> map(F,X) end)` |

The operation name `pure/1` alone establishes no proof of purity, termination, or interface laws. Derived operations undergo the same [callback and effect checks](07-functions-effects.md) as handwritten functions. Verification of [interface laws](09-proof-erasure.md) for selected definitions begins in V2.4.

A module can request `-lawful(monad, [option/1]).` alongside `-behaviour(monad, [option/1]).`. Select the exported constructor and checked operations in that exact module. This request adds proof obligations for the selected implementation and both inherited interfaces. It does not take part in instance resolution or add a parameter to a call. A plain instance remains callable under the usual rules without the request.

In `ap(M(fun((A) -> B)), M(A))`, a callback nested inside a constructor can determine both element types. Match the candidate arm by its tag and arity and infer type variables from the function fields. A match at this step only supplies candidates. Check all alternatives and the complete instantiated signature, including contravariance of callback inputs, before accepting the call.

[Effect inference](07-functions-effects.md#inference) propagates calls and captures separately for each selected instance. The internal `Comp[ε,T]` plays no role in constructor unification or behavior selection. If `miss()` returns `{error,missing}`, the sequence `miss(), mark(7)` still runs `mark(7)`. In an explicit `result:bind(miss(), fun mark/1)` call, the selected implementation handles the error branch and may skip the callback. The static upper bound may include the callback’s side effects. By the time `action:pure(pop())` constructs a value, `pop()` has already run. Pass `fun pop/0` to defer execution.

<a id="variant-bind"></a>

### Static bind selection

The [steps of a `maybe` block](02-types.md#conditional-match) use the same named operations as explicit calls. A checked interface preserves the identity of each named constructor that can determine dispatch, including within a parameter, result, generic application, or callback. Changing the module, name, or arity of such a constructor changes the contract even if its expansion and native layout are unchanged. Verify that identity when comparing an interface and when replaying its source. Register `-behaviour(monad, [result/1]).` with checked `pure/1` and `bind/2` definitions. A refutable step additionally requires an exported, checked `fail/1` for that constructor. A combined `monad_fail` interface can declare all three. In a generic function the compiler infers the additional operation and records the requirement in its checked interface. Forwarding propagates this requirement through the selected constructor. A concrete call checks the implementation before specializing the body.

Resolve the [input and callback permissions](07-functions-effects.md#permission-inference) for each instance. A generic signature can serve a reader, writer and consumer of the same payload type in one program. Keep their calling conventions separate in the specialization key. A fixed `borrow(A)` cannot become a consuming parameter through substitution.

Specialize the known constructor, operation, callback target, and captured values wherever possible. This applies to custom implementations and derived operations as well as standard instances. A known call needs no runtime dictionary or dynamic dispatch. Preserve the instance’s own work, including effects of explicit `pure`, failure translation, and repeated calls. Compare each lowering with a direct implementation of those same operations. Check runtime events, calls, optimized IR and machine code under the same target options. The comparison includes explicit calls, derived operations, statement and field binds, and ordinary values in a Monad block. A plain step contributes only its own evaluation, match or reconstruction.

The compiler may share a branch operation for a `case`, a `maybe` block and a statically selected `bind/2`. It must first establish that the successful pattern covers its entire alternative, the continuation runs exactly once there, and every other alternative passes through unchanged without calling it. Evaluate arguments in source order, including construction of the callback on a failure path. Preserve all effects, exceptions and cleanup. A callback count bound or a matching type alone cannot establish this behavior.

For `none | {ok,A}` mapped to `none | {ok,B}`, the failure edge carries only `none`. For a result with an error tuple, preserve its tag, payload and restrictions. Convert only the active alternative to the output [representation](04-numbers-layout.md#variants). A user-defined operation that records an event, rewrites an error or repeats a callback must keep that behavior. Named constructor identity and the selected implementation survive specialization even when their layouts coincide.

## Partial application, monomorphization, and specialization

```erlang
-type result(E, A) :: {ok, A} | {error, E}.
-type file_result(A) :: result(enoent | eacces, A).
```

The alias `file_result/1` fixes the error type and can serve a unary interface. Its defining module can declare `-behaviour(monad, [file_result/1]).`. The arity of `result/2` itself is incompatible. The alias must preserve the error constraint, so it excludes `{error, timeout}`. Each generic algebraic data type declares its own parameter order.

```erlang
-specialize(id/1, [{A, integer()}, {A, binary()}]).
-spec id(A) -> A.
id(X) -> X.
```

- Automatic monomorphization generates instances from the resolved types and implementations. The example explicitly requests two additional instances, one for integers and one for binaries. The call `id(ok)` remains valid. For multiple parameters, group each complete set of bindings together, as in `[[{A, integer()}, {B, atom()}]]`.
- Variable names come from the corresponding `-spec`. Reuse identical complete instances. For unknown, conflicting, missing, or invalid bindings, point to both the request and the signature. The compiler must be able to verify the generated result for an explicit request and explain any failure to generate it. It may inline code or merge equivalent machine code.
- Automatic partial specialization may resolve just `A` in `transform(A,B)`. Continue to check `B` against the generic contract without guessing its layout, destruction requirements, or effects. Explicit requests still require complete bindings. If automatic instantiation or recursive expansion reaches its limit, reuse only a checked implementation satisfying every constraint. Otherwise, report the chain of instantiations.
- When identifying instances, consider function identity, arguments, constructors, implementations, tuple shapes, usage modes, numeric formats, layouts, result origins, and known indices. Recheck instances when an interface, generic definition, implementation, or derivation dependency changes. Crossing a module boundary must never cause the compiler to reselect an implementation based on spelling.
- In V2.2, a `dot/2` function taking two `vec(N, integer())` inputs can request `-specialize(dot/2, [{N, 4}, {N, 8}, {N, 16}]).`. A proof of equal lengths and a known length of 4 allow selection of that instance. Length 3 or a proof of equal lengths alone still permits the general path. Reject negative indices and lengths known to differ. Listing a length in the attribute cannot prove length equality for a caller.

The first length specializations accept two integer vectors with the same length variable and an `integer()` result. Each request binds that variable exactly once to a nonnegative integer literal. The spelling of the function and its length variable is immaterial. Check the arguments against the general signature and retain the original length obligations. Select a private instance only for a requested constant length established at the call. A recursive call on shorter tails must establish its own length. Reuse duplicate requests by defining module, function, and length. Replaying a checked interface must preserve this identity even when unrelated definitions change the numbering of private functions.

When one vector is empty and the other is nonempty, an ordinary definition may omit that row only if Rocq proves `False` from the row's original facts `N = 0` and `N > 0` about the same length. A total definition checks those facts inside the corresponding match branch. Both checks apply to the general definition and every requested instance.

All versions preserve the original function body, clause order, arity, input domain, and resource constraints. Specialization makes no guarantees about vectorization, loop unrolling, or zero allocation. V1 and V2 provide no separate `template` syntax, partial specialization rules for user-supplied replacement implementations, or arbitrary compile-time program generation. The empty list `[]` belongs to several list types at once and still matches according to ordinary function clause semantics.

A finite, non-indexed inductive with a resolved constructor layout can supply an ordinary concrete type argument when its parameters and instantiated fields have no dependent obligations. Inspect the constructor declarations in addition to the visible type arguments. Recheck the instance with its original nominal identity. This classification does not erase proofs or infer any index.

Check a concrete instance against the same requirements as its fully substituted source signature. Reusing an instance must preserve map field requirements, numeric formats, layout identities, callback permissions and the origins of returned resources. A partial instance keeps the constraints on its unresolved parameters. Enabling or disabling partial specialization and loading the definition through a checked package must preserve the call's type, permissions, effects and cleanup obligations.

When [typed storage](04-numbers-layout.md#cell-layout) requires a concrete instance, resolve each statically known application of a generic function reference independently. Use the same substitution and checks as for a direct call, including when the only parameter is an array length. A capture-free name used only to select such calls needs no runtime closure. Preserve every evaluated operand, binding test, capture and observable use. Reject a remaining runtime use with unresolved storage constraints. An ordinary export must provide an entry for its entire declared input domain. A private instance used within the module cannot satisfy that requirement.

A value index alone does not select a storage specialization. The referenced definition must require a concrete payload. Preserve each ordinary callback application and its evidence at the source invocation, including an immediately applied function reference. [Unbounded integer domains](04-numbers-layout.md#value-domains-and-formats) introduce no free parameter.

Each checked instance determines the payload of a [typed heap object](10-library.md#heap) and must satisfy the [fixed storage constraints](04-numbers-layout.md#cell-layout). The compiler cannot generate an access while a type parameter remains unresolved or when only the size is known. Expanding a type alias preserves the original declaration identity, layout, and permissions. The type `cell(T)` is invariant in `T`. Permission to copy `T` grants no permission to copy its owner.

A forwarding definition that fixes the element type of `array(N,T)` must still carry the storage obligation on `N`. Check the available type and usage requirements at each use. A pending storage obligation belongs to the enclosing template until substitution determines the complete payload. Recheck the call when instantiating the template. Optional specialization cannot produce a storage instance with an unresolved length.

An [ordinary conditional match](02-types.md#conditional-match) branches directly on the whole value. A step on a named Monad uses the same operation and observable call order as an explicit `M:bind/2`. A finite choice of two callback targets needs only a boolean branch. Preserve the point of selection and the order of any intervening effects.

A status encoding alone cannot select a Monad implementation. The receiver must be registered with the constructor used by the checked result. Ordinary calls and Monad steps may share the same optimization of a tagged result consumed by the caller. Expansion of a private tagged producer must respect its entire checked body, including patterns, guards, exceptions and the source order of strict operands. Bound the total work copied at a call site, including repeated uses of expanded callees. Keep recursive and suspending calls on their checked paths. Disabling optional inlining retains ordinary calls. It does not disable the separately selected Monad operations or required specialization of local callbacks.

When inlining and Monad normalization are enabled, a private producer can introduce a registered constructor through aliases, guard clauses or conditional expressions. Each normally returning path must deliver the result of the matching checked `pure/1`. Charge the checked body and every other body expanded with it to the same static budget. Evaluate the actual operation and all preceding effects in order. No runtime dispatch or cost test is introduced.

With `--no-inline`, retain the existing direct introduction rule for a single unguarded clause with variable parameters and a single call to the matching `pure/1`. The additional alias and branch expansions are disabled. With `--no-monad-normalization`, neither introduction rule applies.

## Built-in derivation

```erlang
-type user() :: #{id := integer(), name := binary()}.
-derive(user, [encode, decode, compare]).
```

The V1.5 proposal generates the following local functions and their signatures. The module decides whether to export them. Diagnose unknown derivations, collisions with an existing name and arity, unsupported fields, and nested resource handles, borrows, or local references at compile time.

| Generated function | Verifiable behavior |
|---|---|
| `encode_user/1` | Returns `{ok, Binary}` on success. An undeclared field produces `{error, Reason}` to prevent silent data loss |
| `decode_user/1` | Returns `{ok, User}` on success. Validates the version, fields, types, and lengths. Truncated or excess data produces an error. Encoding and decoding error reasons are atoms |
| `compare_user/2` | Compares only `id` and `name`, in that declaration order, and returns `lt`, `eq`, or `gt` |

Every successfully encoded value must decode to its original value. Byte sequences fixed by the protocol must be identical across optimization levels and compatible independent builds. Each build must be able to decode the other’s output. The format requires a version and fixed test vectors. The main plan has yet to specify the byte format. Native layout and map iteration order cannot define the format.

## Variadic generics preserve fixed arity

`Ts` denotes an ordered sequence of tuple field types. At the **type level**, `ebi:tuple_map(M, Ts)` applies a unary constructor to each field while preserving order and tuple boundaries. For example, `{}` maps to `{}`, `{A}` to `{M(A)}`, and `{A,B}` to `{M(A),M(B)}`. The next two examples belong to different modules.

```erlang
-export_ebi([all/1]).
-spec all(ebi:tuple_map(result, Ts)) -> result(Ts).
all(Xs) -> ebi:tuple_all(Xs).
```

```erlang
-export_ebi([sequence/1]).
-spec sequence(ebi:tuple_map(M, Ts)) -> M(Ts)
    when M :: applicative().
sequence(Xs) -> ebi:tuple_sequence(Xs).
```

Both `all/1` and `sequence/1` always take a single tuple. Only calls that resolve to these two **built-in value operations** trigger expansion. Ordinary functions with the same names keep their existing meaning. Neither `tuple()` alone nor a runtime length determines the static shape. Constructors need not be invertible. Use the expected result to fill in missing information, then reject any remaining ambiguity about field types, length, or implementation. Dynamic calls or function references with unresolved instances require a named monomorphic wrapper.

| Input with a resolved instance and shape | Output |
|---|---|
| `result:all({})` | `{ok,{}}` |
| `result:all({{ok,7}})` | `{ok,{7}}` |
| `result:all({{ok,7},{ok,<<65>>},{ok,ready}})` | `{ok,{7,<<65>>,ready}}` |
| `result:all({{error,a},{ok,7},{error,b}})` | `{error,a}`. Select the leftmost error. Every input element has already been evaluated once in order |
| `sequence({})` with expected type `option({})` or `result({})` | `{some,{}}` or `{ok,{}}`, respectively, as determined by `M:pure({})` |

`tuple_all/1` accepts only resolved types that satisfy the unary Result contract above. For a nonempty tuple, `tuple_sequence/1` uses `pure/1` to lift a constructor function that takes one field at a time, then combines the fields in order using `ap/2`. The selected Applicative determines how to combine errors. The compiler generates intermediate signatures from the fields and result, then rechecks them. V2.2 and later retain length and shape obligations. V2.3 supports dependent fields and recursion over sequences. V2.4 can verify round-trip and first-error properties for any finite length.

An implementation may request [proofs of the collecting operation](09-proof-erasure.md#tuple-laws) with `-lawful(tuple_all, [all/1]).` The request names the actual function. Renaming the function and its request together does not change the properties. The `tuple_sequence` operation still obeys the chosen Applicative, which may have a different error policy.

## Expansion does not transfer unique fields

An unannotated generic input follows [permission inference](07-functions-effects.md#permission-inference). For example, `id(X) -> X` requires ownership when the result owns a resource. Its caller must hold that resource and loses the old binding on entry. A fixed `borrow(A)` cannot supply an owner. Tuple expansion has a separate aggregate contract. Use an explicit transfer for an owning expansion.

```erlang
-spec all_owned(unique(ebi:tuple_map(result, Ts))) -> result(Ts).
all_owned(Xs) -> ebi:tuple_all(Xs).
```

On success, transfer each field once. On error or exception, clean up acquired resources that have yet to be delivered, including successful fields already received after the first error in field order. Leave fields that the operation has yet to acquire in place and do not destroy them. A resource-aware `sequence/1` must also declare explicitly that it takes ownership of the aggregate. Check the behaviour, implementation, wrapper and intermediate callbacks for ownership at each handoff. An explicit declaration such as `fun((unique(A)) -> M(B))` fixes the payload permission. Check skipped, repeated, and retained callbacks against their actual contracts. Creating a wrapper can incur a separate cost. [The transfer itself requires no additional allocation](05-ownership.md).
