# Unary type constructors and behaviors

In a type position, both `M(A)` and `ebi:app(M, A)` apply a unary constructor to a type. The type checker verifies the arity of `M` and each application. This example uses static checks only. Adding `-total` also requires a faithful Rocq representation of the constructor, callbacks, and function bodies.

```erlang
-module(generic).
-export_ebi([keep/1, chain/3]).

-spec keep(M(A)) -> ebi:app(M, A).
keep(X) -> X.

-spec chain(M(A), fun((A) -> M(B)), fun((B) -> M(C))) -> M(C)
    when M :: monad().
chain(X, F, G) ->
    Mid = M:bind(X, F),
    M:bind(Mid, G).
```

## Declaring an interface and its implementation

Save the following modules as `monad.ebi` and `option.ebi`, respectively.

```erlang
-module(monad).
-kind M :: type() -> type().
-callback pure(A) -> M(A).
-callback bind(M(A), fun((A) -> M(B))) -> M(B).
```

```erlang
-module(option).
-behaviour(monad, [option/1]).
-export_type([option/1]).
-export_ebi([pure/1, bind/2]).
-type option(A) :: none | {some, A}.

-spec pure(A) -> option(A).
pure(X) -> {some, X}.

-spec bind(option(A), fun((A) -> option(B))) -> option(B).
bind(none, _) -> none;
bind({some, X}, F) -> F(X).
```

The declaration `-behaviour(monad, [option/1])` also registers Applicative and Functor. The compiler derives `ap/2` and `map/2` from `pure/1` and `bind/2`. If a module provides only Applicative, the compiler derives `map/2` from `pure/1` and `ap/2`. The checker reports conflicting derivations and duplicate implementations.

## Checking static dispatch

Save the first example as `generic.ebi`, then create `client.ebi`.

```erlang
-module(client).
-export([main/0]).

-spec next(integer()) -> option:option(integer()).
next(X) -> option:pure(X + 1).

-spec finish(integer()) -> option:option(atom()).
finish(42) -> option:pure(answer);
finish(_) -> none.

-spec main() -> option:option(atom()).
main() -> generic:chain(option:pure(41), fun next/1, fun finish/1).
```

Run `ebi check client.ebi --dump-core` in the directory containing all four files. Find `instance generic:chain/3 M=option:option/1` and trace the two calls to `bind/2` and their specialized targets. The call passes only the three original values.

Following the source, `next(41)` produces `{some,42}`, then `finish(42)` produces `{some,answer}`. The current LLVM target lacks a native interface for this combination of results and callbacks, so `build` reports `E_LLVM_UNSUPPORTED`.

Named aliases retain their defining module and type parameters. For example, you can register `file_result(A) :: result(enoent | eacces, A)` for a unary interface. Static dispatch matches named constructors in the inputs, callbacks, and expected result. Neither `none` alone nor a tuple shape identifies an implementation. Use `-export_ebi` for functions that still require interface dispatch. To expose a native entry point, use `-export` on a separate function with concrete types and check that its parameters and result have a [supported ABI](../spec/11-runtime-interop.md).

If every branch of a `case` returns `option:pure(...)`, a subsequent call to `generic:keep/1` can still select `option:option/1`. If another branch uses an alias of the same shape from a different module, the checker reports `E_HKT_MISMATCH` at the call site and lists both origins. You can perform operations that require a named implementation inside each branch before the branches merge.

In a value expression, `M:next(X)` can also use an ordinary module variable. The compiler verifies that every possible module publicly exports `next/1` and leaves the module choice to the runtime. If the compiler cannot determine the set of modules, or if any target has only `-export_ebi`, the checker reports `E_CHECKED_ENTRY`.

The named type `option(A)` resolves to a type declaration. The expression `ebi:app(option, A)` first looks for a function of the same name and arity. If it finds none, it looks for a visible unary type constructor. Type-level functions still require verification. The checker validates value indices and type results separately against the signature.

## Native specialization of a bind

The [variant guide](variants.md) shows how to compare a generic `M:bind/2` call with `case` and `maybe`. The compiler follows the selected behavior instance, preserves argument evaluation and keeps any custom failure behavior.
