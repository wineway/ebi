# 01 Modules, declarations, and evaluation

[Specification](README.md) · [Next — Static types and pattern matching](02-types.md)

This chapter draws on `approved-plan.md`, section 2 (lines 56–106), section 3 (lines 828–855 and 899–925), section 4 (lines 1034–1039), section 5 (lines 1342–1348), and section 6 (lines 1658–1661). Ordinary code uses Erlang syntax. V1.1 defines name binding, entry points, and the form of `-check`. Each guarantee becomes available when the corresponding capability is implemented.

## A module

```erlang
-module(bounds).
-export([sum/2, classify/1]).

-spec sum(byte(), byte()) -> 0..510.
sum(A, B) -> A + B.

-spec classify(0..510) -> small | large.
classify(N) when N =< 255 -> small;
classify(_) -> large.
```

In `bounds.ebi`, each argument to `sum/2` ranges from 0 to 255. The result may exceed 255. The expression `classify(sum(255, 1))` returns `large`. Both functions declare external entry points. When a host calls through the [native ABI](11-runtime-interop.md), the entry point must validate the actual inputs before the function body relies on these constraints. A function is identified by its name and arity. Separate clauses with semicolons and end the last clause with a period.

| Declaration | Requirements for callers and definitions |
|---|---|
| `-module(Name).` | Declares the module. Source files use the `.ebi` extension |
| `-export([f/1]).` | Provides an external native entry point. Parameters, results, and boundary checks must meet the [interoperability requirements](11-runtime-interop.md) |
| `-export_ebi([f/1]).` | Allows calls only from checked Ebi code. The source name, arity, and `-spec` still apply. The interface can carry static contracts such as ownership requirements |
| `-spec f(T) -> R.` | Declares parameter and result types. Exported, recursive, total, and proof functions require signatures. The compiler can infer the types of ordinary nonrecursive private functions and local variables |
| `-type`, `-export_type`, `-record` | Define a type, export a type, and declare a record, respectively. For native representations, see [Numbers and layout](04-numbers-layout.md) |
| `-check` | Combines effect and target requirements as described below. `native` constrains the calling convention and grants no export privileges |
| `-proof`, `-layout`, `-derive`, `-specialize` | Specify proofs, layouts, derivations, and instances, respectively. Each has its own syntax. None is a `-check` property |

Ordinary function bodies follow Erlang semantics for variable binding, function calls, recursion, patterns, branches, exceptions, and messages, subject to Ebi’s static restrictions, evaluation order and [guard semantics](#guard-evaluation). Omitting a private function’s signature grants no permission to write to a resource or take ownership of it. See [Resource contracts](05-ownership.md).

## Shorthand in type positions

The compiler collects all declarations in a module before binding type names. Explicit qualification restricts lookup to the specified module. For the following shorthand forms, a local type with the **same name and arity** takes precedence and triggers a shadowing diagnostic. The resolved declaration determines which arguments are types and which are indices.

| Shorthand | Default binding |
|---|---|
| `i8()`, `i16()`, `i32()`, `i64()`, `i128()` and the corresponding `u` series | Machine integers with the same names under `ebi:` |
| `f32()`, `f64()`, `usize()`, `isize()` | Types with the same names under `ebi:` |
| `array(N, A)`, `slice(A)`, `slice(N, A)`, `vec(N, A)` | Containers or views with the same names and arities under `ebi:` |
| `nat()`, `nat(N)`, `fin(N)` | Natural number and index types with the same names and arities under `ebi:` |
| `unique(T)`, `borrow(T)`, `borrow_mut(T)`, `local(T)`, `once(F)` | Usage modes with the same names under `ebi:` |
| `buffer()` | `ebi_mem:buffer()` |
| `buffer(N)` | `ebi:buffer(N)` |

When a shorthand and a fully qualified name resolve to the same declaration, they share type identity, instances, and proof obligations. Diagnostics retain the source location of each spelling. Alias expansion must preserve any resource restrictions inside the alias. This rule leaves the resolution of ordinary functions, atoms, variables, and `ebi:app` targets unchanged. In **expressions** in type-level functions, continue to write `ebi:nat()`.

```erlang
-type buffer() :: binary().
-type unique(A) :: {tag, A}.
-type saved() :: ebi:unique(ebi_mem:buffer()).
```

Here `buffer()` denotes a binary. The name `buffer(N)` still denotes the built-in type with a capacity. The type `unique(buffer())` is an ordinary tagged tuple, and `saved()` contains an independently owned resource. If adding a local declaration changes a binding, the compiler must recheck existing interfaces and instances.

## Function requirements

```erlang
-check({wide/2, [native, total, zero_alloc]}).
-spec wide(u32(), u32()) -> u64().
wide(A, B) -> A + B.
```

The value of `-check` must be **one two-element tuple**. Its first element is a `name/arity` or a nonempty list of such targets. Arity zero is valid. Its second element is a nonempty list of atoms. The following example assumes all the functions exist.

```erlang
-check({[start/0, next/1], [pure]}).
-check({next/1, [total]}).
-total([next/1]).
```

The compiler merges requirements by module, function name, and arity. It computes implied requirements, removes duplicates, and retains every declaration site. Here `start/0` requires purity, and `next/1` requires both totality and purity. The original `-total`, `-native`, `-zero_alloc`, `-no_alloc`, and `-no_gc` forms remain valid.

| Property | Required condition |
|---|---|
| `pure` | The function satisfies the purity constraints. The compiler records possible exceptions and nontermination separately |
| `total` | Implies `pure`. The function is defined throughout its input domain, provably terminates, and has no unmodeled exceptions |
| `native` | A native entry point conforms to the parameter types, result type, and target ABI |
| `zero_alloc` | The function and its reachable calls perform no GC heap allocation on any path |
| `no_alloc` | Implies `zero_alloc`. Dynamic native allocation and region growth are also forbidden. Code may use fixed space reserved in advance |
| `no_gc` | The constrained region must never trigger garbage collection. The compiler must also verify an upper bound on work and the scheduling budget |
| `in_place` | On success, the function returns the specified input’s original object and storage. See [Update guarantees](11-runtime-interop.md#updates) |
| `no_copy` | The function makes no copy of the specified input’s old payload within the agreed scope. Account separately for new data supplied independently |

`no_alloc` does not imply `no_gc`. A proof function cannot also require `total` or `native`. The compiler must reject malformed declarations such as `-check(f/1, [pure]).`, empty target lists, empty property lists, unknown properties, nonexistent targets, and incorrect arities. All properties require static checks. If a required proof or target capability is missing at build time, the compiler must refuse to publish the artifacts. Account separately for any applicable outer wrappers and internal entry points. See [Native contracts](11-runtime-interop.md).

<a id="versions"></a>

## Immutable versions and conditional matching

A statement `X := E` may appear in any position except the last in a sequence in a function body or a `maybe` block. It requires a previous binding of `X` in the current function. Evaluate the right side once in the old environment. On normal completion, subsequent statements use `X` to refer to a new immutable binding. The target cannot be `_`, an unbound name, or a variable captured from outside the current closure. The new version has a distinct identity that cannot collide with any user spelling. A closure captures the version in scope at its definition. The expression `X = E` still matches against the existing binding of `X`.

```erlang
versions() ->
    X = 1, Saved = fun() -> X end,
    X := X + 1, X := X * 2,
    {Saved(), X}.
```

The result is `{1,4}`. To select the new version in a branch, write `X := case P of true -> X+1; false -> X end`. The operator `:=` cannot appear in patterns, guards, arguments, or nested expressions. Resource updates also follow the [ownership transfer rules](05-ownership.md#updates).

A `maybe` block evaluates statements in order and has no `else`. A top-level statement can match `P ?= E`, bind `P <- E`, or update a field with `R := R#r{t <- E}`. Evaluate the right-hand side once on each visit, in the old environment. The pattern of `?=` compares previously bound names. Binding positions in `<-` introduce fresh names that shadow outer bindings. Both operators test equality on repeated occurrences in binding positions of a single pattern. Map keys and bit segment sizes read the names in scope at that point. For example, in `#{K := K} <- Map` the key uses the previous `K` and the value binds a fresh `K`. A field name selects a reconstruction slot and introduces no variable. All new names and versions are local to the block. A generated continuation preserves the source scope of `:=`. An explicit `fun` starts a separate scope.

The [types of the steps](02-types.md#conditional-match) select the behavior of each block independently.

- An ordinary block admits `?=`. On mismatch it returns the entire right-hand value. A final `?=` also returns that value on success. Preserve the complete input and the runtime comparison when the intersection of two polymorphic types is unknown. Check pattern syntax and names even on a discarded path.
- In a Monad block, each named input of type `M(A)` supplies an `A` through the selected `bind/2`. Each ordinary value is matched or installed directly. A field step saves the unaffected projections before evaluating `E` and rebuilds the record when its payload arrives. If the implementation skips the continuation, it skips reconstruction. Both operators require a following statement. The final expression must produce a result of the selected constructor.
- A pattern mismatch in a Monad block returns `M:fail(pattern_mismatch)` from the current computation. Inside a continuation this is its normal result, which the implementation can inspect, replace, or retry. Neither kind of mismatch undoes earlier effects or transfers. A right-hand side that throws follows the ordinary exception rules. Names bound before it threw do not leak into the enclosing scope.

For example, when `fetch()` has a registered `result(integer())` type, write `maybe X ?= fetch(), save(X) end` to consume the integer. The old pattern `{ok, X}` would now test the integer for a tuple. To keep the entire result, use `R = fetch()` or select its alternatives with `case`. Writing `_ ?= fetch()` allows the instance to skip the rest of the block. To continue after any normal return, use a comma.

The first item of a block can start with parentheses or a unary operator, as in `maybe (N) + 1 end`, `maybe -(N+1) end`, and `maybe (N), ok ?= E, N end`. Preserve the ordinary call interpretation when it completes the enclosing construct. For example, `case X of _ -> maybe (N) end` still calls `maybe/1`. With one more matching `end`, the inner expression can become a block returning `N`. Parentheses and other paired delimiters bound the scope in which tokens can match at the current level. In `try maybe (case N of _ -> maybe(N) end) + 1 end after ok end`, the innermost expression calls `maybe/1`. The first `end` closes `case`, the second closes the outer `maybe`, and the last closes `try`. If several complete parses exist, compare them left to right. At the first point of disagreement, prefer the existing call or operator interpretation. Whitespace leaves this priority unchanged. Writing `'maybe'(N)` explicitly always denotes an ordinary call. Interpret record names, field names, and qualified function names according to their positions. Names in `#r.else`, `R#r.end`, and `m:after()` do not participate in block matching.

```erlang
encode(Data) ->
    maybe
        {ok, B} ?= ebi_mem:alloc(1),
        ok ?= ebi_mem:write(B, 0, Data),
        {ok, ebi_mem:freeze(B)}
    end.
```

Allocation failure returns the corresponding error. An out-of-bounds write returns `{error,bounds}` and destroys `B`. An ordinary comma still continues the sequence, and a dynamic mismatch with `=` still raises `badmatch`. Exceptions from the right-hand side follow the existing `try` and `after` rules. The [syntax index](12-grammar.md#updates) explains how these forms coexist with existing names and map syntax.

A compiler may share a decision tree across explicit `case` and conditional matching if the paths have the same results and effects. For ordinary matching, preserve the original scrutinee on mismatch, including all fields of a failed partial pattern. A final successful ordinary `?=` also returns the whole value. A normal match still raises its ordinary exception on failure. A comma continues after any normal value, including an error tuple. See [static bind selection](03-generics.md#variant-bind).

## Evaluation, extensions, and parsing rules

1. Wherever Erlang permits a choice of evaluation order, Ebi evaluates subexpressions **left to right, once each**. [Automatic effect inference](07-functions-effects.md#inference) collects an upper bound on possible effects. Checking the right-hand side first during inference leaves the execution order unchanged. In `f(left(), right())`, `left()` runs first. If it throws, neither `right()` nor `f` runs.
2. Try clauses in source order. After a pattern matches, apply the [guard evaluation rules](#guard-evaluation). Optimizations must not move a potentially throwing expression onto a path where it would otherwise never execute.
3. Resource creation and reclamation are observable. If an expression in a sequence does not retain a temporary resource, its cleanup must finish before the next expression runs. For named owners, consuming calls, exceptions, and tail calls, see [Destruction rules](05-ownership.md).
4. `stack:hint(Expr)` is a [stack placement declaration](06-regions.md) and needs no extension flag. The [explicit allocation operations](10-library.md#placement) are `heap:new/1`, `heap:alloc/1`, `heap:zalloc/1`, `arena:alloc/2`, and `arena:zalloc/2`. The only supported use of `gc:hint/1` is for [local read-only byte literals](06-regions.md#gc-bytes), as in `B = gc:hint(<<7,9>>)`. These qualified built-in names are reserved. Check their arity and reject attempts to use them through fabricated external declarations, imports, function references, or dynamic dispatch. Only `arena N of A -> ... end` still requires `-ebi([arena]).`.
5. `-check` takes a single attribute value. The Ebi frontend parses extensions such as `M(A)`, kinds and generic behaviors, specialization, layouts, and regions. After checking attributes, types, and proofs, the compiler applies the [erasure rules](09-proof-erasure.md).

The attribute `-lawful(monad, [option/1]).` requests proofs for the specified local unary constructor in a module with a corresponding `-behaviour` declaration. Write one request per constructor. A header cannot request or certify these laws. See [interface laws](09-proof-erasure.md#interface-laws).

## Exception propagation

A `try` expression can supply a value to a binding, an operand, a call argument or another expression. It can also appear as a discarded statement. Only a normal result continues the enclosing computation. An exception skips the remaining operands, the operation itself and all later statements on that path. Preserve effects already performed. Static checks still apply to the whole expression.

```erlang
-spec increment(i32()) -> integer().
increment(X) ->
    Q = try 10 div X catch error:badarith -> 0 end,
    Q + 1.
```

Only the protected body is in scope for this `catch`. A normal body value selects the `of` clauses if present. A matching handler supplies a normal result if it succeeds. A failure in `of`, a handler or one of their guards propagates out of this handler. An unmatched exception retains its original reason. Run `after` exactly once on exit, including when the result will be discarded. A normal cleanup discards its own value and resumes the pending outcome. A cleanup exception supersedes it. A suspension resumes the same computation without repeating earlier effects or leaving the protected region prematurely.

For example, `increment(0)` returns `1`. In `10 div (try X catch error:badarith -> 1 end)`, a zero divisor raises outside the inner handler. An ordinary `{error,Reason}` tuple continues as a value. See [effect inference](07-functions-effects.md#inference) and [native exception lowering](11-runtime-interop.md#exception-lowering).

## Guard evaluation

A pattern mismatch advances to the next clause without evaluating its guards. The [ordered coverage rules](02-types.md#ordered-pattern-coverage) specify the outcome when no clause succeeds. After a match, try guard sequences in source order. Evaluate comma-separated tests from left to right. A `false` result skips the rest of that sequence and tries the next sequence (separated by `;`), or the next clause if none remain. The first sequence whose tests all return `true` selects the body. An unguarded match selects its body immediately.

An exception while evaluating a guard **propagates** with its original class and reason. Do not try another sequence, clause, body or default on that path. This rule applies wherever a guard is allowed. It differs from Erlang's treatment of guard errors. Guard restrictions on allowed operations remain in force.

Both in guards and in expressions, `false andalso R` and `true orelse R` skip `R`. In the other cases evaluate `R` once. Both operands must type-check. The strict operators `and`, `or` and `xor` evaluate both operands in order unless the first throws. A reached exception is never converted to a boolean, including under `not`.

```erlang
-spec positive(i32()) -> boolean().
positive(X) when 10 div X > 0 -> true;
positive(_) -> false.

-spec safe_positive(i32()) -> boolean().
safe_positive(X) when X /= 0 andalso 10 div X > 0 -> true;
safe_positive(_) -> false.
```

`positive(0)` raises `error:badarith`. In `safe_positive(0)` the comparison rejects the first clause before division, so the second clause returns `false`.

A surrounding `try` can catch an exception from a guard in its protected expression. Guards in its own `of` or `catch` clauses are outside that protection. On normal or exceptional exit, run the corresponding `after` once, from innermost to outermost. If cleanup throws, its exception replaces the pending outcome. Preserve [ownership and result delivery](05-ownership.md) on each path.
