# Callbacks, generic instances, and region origins

These examples assume you have built `ebi`. The `check --dump-core` command displays types, effects, and permissions. Add `--dump-runtime` to see the representation after proof erasure. These checks do not run the program. You can check the callback, generic, and region examples with the front end. The complete modules do not yet meet the LLVM target's requirements for a native build.

## Inspecting callback evidence and specialization

Save this module as `contracts.ebi`. The function `diff/1` calls the callback twice and subtracts the second result from the first. The `pure` annotation requires each call to satisfy the purity restrictions. The function may still diverge or raise an exception.

```erlang
-module(contracts).
-export([main/0]).
-check({diff/1, [pure]}).
-check({one/0, [pure]}).
-specialize(id/1, [{A, integer()}, {A, binary()}]).

-spec one() -> integer().
one() -> 1.

-spec diff(fun(() -> integer())) -> integer().
diff(F) -> F() - F().

-spec id(A) -> A.
id(X) -> X.

-spec transform(A,B) -> {A,B} when B :: ebi:copy().
transform(X,Y) -> {X,Y}.

-spec fixed(B) -> {integer(),B}.
fixed(Y) -> transform(7,Y).

-spec main() -> {integer(),integer(),binary(),{integer(),ok}}.
main() -> {diff(fun one/0),id(42),id(<<1>>),fixed(id(ok))}.
```

```sh
ebi check contracts.ebi --dump-core
ebi check contracts.ebi --dump-core --no-partial-specialization
```

Here `one/0` always returns 1, so evaluating `main/0` by hand gives `{0,42,<<1>>,{7,ok}}`. Look for the following entries in the two reports.

| Report excerpt | Meaning |
|---|---|
| `parameter 1 requires pure` | The first parameter of `diff/1` requires evidence of purity. The actual call sites follow. |
| `one/0 evidence pure` | The named function passed here meets the requirement. If you substitute a function that reads the mailbox and has no purity declaration, the checker reports `E_PURE_CALLBACK` and identifies both the argument and the call site. |
| `maximum calls many` | `many` means that a reachable path may call the callback at least twice. A bound of `0` means no calls and `1` means at most one. Exceeding the limit for `once(F)` produces `E_ONCE`. |
| `specialization full A=integer()` | This is a complete instance requested by `-specialize`. The `requests` field counts explicit requests. Duplicate requests share an instance. You can still call `id(ok)` through the generic signature. |
| `specialization partial A=7` | The call to `transform/2` in `fixed/1` fixes only the first type and retains the `Copy` constraint on `B`. With partial specialization disabled, look for `partial specialization disabled`. |

To request a full specialization with multiple parameters, write `-specialize(transform/2, [[{A, integer()}, {B, atom()}]]).` Higher-kinded constructors use [named implementations](generics.md). The report lists limits on automatic and required instance counts, depth, and the shape of recursive expansion. For ordinary data, the compiler can reuse the checked generic implementation when it reaches the automatic specialization limit. If a required resource instance exceeds a limit, the checker reports `E_INSTANCE_LIMIT` with the call chain.

### Vector length requests

The first [length specializations](../spec/03-generics.md) cover two integer vectors with the same length variable and an `integer()` result. For example, save this module as `weights.ebi` and run `ebi check weights.ebi --dump-core --dump-runtime` with Rocq available.

```erlang
-module(weights).
-export([main/0]).
-total([dot/2, main/0]).
-specialize(dot/2, [{N, 4}, {N, 8}, {N, 16}]).
-spec dot(vec(N, integer()), vec(N, integer())) -> integer().
dot([], []) -> 0;
dot([X | Xs], [Y | Ys]) -> X * Y + dot(Xs, Ys).
-spec main() -> integer().
main() -> dot([1,2,3,4], [5,6,7,8]) + dot([2], [3]).
```

The first call selects the private instance marked `specialization full N=4`. The second uses the general `dot/2`, as does a call on two vectors known only to have equal lengths. The total is 76. Each request binds the signature's length variable to a nonnegative integer literal. The checker retains the original equal-length obligations, even when one argument already has a requested length. Checked interfaces identify each instance by its defining function and length.

Use one shared length variable in both vector types. The current Rocq model rejects a total wrapper that takes separate lengths `A` and `B` and a third, erased `ebi:eq(A,B)` argument.

### Total callback proofs

To prove that `F() - F()` equals zero, check that the callback is total and each application denotes the same natural number. Save the following module as `diff_proof.ebi` and run `ebi verify diff_proof.ebi --dump-core`. The Rocq translation takes `F` as a function from `unit` to `nat`, retains two applications and proves the subtraction premise. In the [executable example](../tests/repair/cases/identity.ebi), `fun one/0` becomes a function over `unit` and `one()` denotes the result. Passing an effectful receive callback instead triggers `E_TOTAL_CALLBACK`.

```erlang
-module(diff_proof).
-total([diff/1, one/0]).

-spec one() -> ebi:nat().
one() -> 1.

-spec diff(fun(() -> ebi:nat())) -> ebi:nat(0).
diff(F) -> F() - F().
```

<a id="inferred-effects"></a>

## Reading inferred effects

From the project root, check the [mailbox example](../examples/effects/effect_demo.ebi). The function `main/0` sends `zero` and `one`, then subtracts the second receive result from the first. The expected result is `-1`.

```sh
ebi check examples/effects/effect_demo.ebi --dump-core --dump-runtime
ebi check examples/effects/effect_paths.ebi --dump-core
```

Look for the summary beginning with `effect now=` under each function. Each field describes a set of operations that may occur.

| Function | Effects of this evaluation | Meaning |
|---|---|---|
| `pop/0` | `now={receive}` | A receive operation runs even on the timeout path. |
| `saved/0` | `now=∅` | The returned function has its own `result.call={receive}` effect, so creating the function value can be declared `pure`. |
| `twice/1` | `now=arg1.call` | The first argument determines the effects. See `maximum calls many` for the call bound. |
| `invoke/0` | `now={receive}` | Passing `saved()` to `twice/1` reads the mailbox twice. |
| `main/0` | `now={process,receive,send}` | `self()` looks up the process identity, `!` sends messages, and `invoke/0` receives them. |

Change the attribute to `-check({[saved/0,invoke/0],[pure]}).` and rerun the check to get `E_PURE_CALLBACK`. The diagnostic's `effect chain` traces `invoke/0` through `F()` in `twice/1` to the `receive` in `pop/0`. Even when all contracts hold, you can trace an effect with `effect source`. The label `effect vN` corresponds to `value=N` in Core. The `context` field shows the result after substituting a specific callback, and `lambda` identifies an anonymous function.

- `result.field(2).call` describes the function in the second field of the returned tuple. `result.result.call` describes the function obtained after one more call.
- `G(fun work/0)` calls `G`. If `G` is the first parameter, `arg1.call.arg1.call` records the potential effects of `work/0`. If the supplied `G` ignores its argument, `work/0` never runs.
- `child` records the operations a new process may perform. The parent handles evaluation and process creation. Implicit cleanup appears as `drop` on the path responsible for it. Explicit release counts as a resource operation.
- `⊤` means the checker cannot verify the target or path, so it cannot guarantee purity. An expression with `∅` may still raise an exception, diverge, or suspend. Check the corresponding contracts separately.

The [closure and child process example](../examples/effects/effect_paths.ebi) shows both forms of deferred execution. The only receive effect of `select/1` appears in `result.field(2).call`. The summary for `launch/1` gives `now={spawn}` and `child={io,send}`. The child prints `child` before sending a message. The main process is expected to get `{0,1}`.

Effect sets omit execution counts and ordering. Inference follows the existing rules for evaluation, explicit Monad calls, and proof erasure. See the [effects specification](../spec/07-functions-effects.md#inference) for the complete set of labels and the limits of inference.

## Checking generic resource transfers

Save this module as `handoff.ebi` and run `ebi check handoff.ebi --dump-core`. If allocation, writing, and freezing succeed, `main/0` should return `<<42>>`.

```erlang
-module(handoff).
-export([main/0]).

-spec discard(_A) -> ok.
discard(_) -> ok.

-spec discard_owned(unique(_A)) -> ok.
discard_owned(_) -> ok.

-spec pass_owned(unique(A)) -> A.
pass_owned(X) -> X.

-spec main() -> binary().
main() ->
    {ok,B} = ebi_mem:alloc(1),
    ok = ebi_mem:write(B,0,<<42>>),
    discard(B),
    Next = pass_owned(B),
    ebi_mem:freeze(Next).
```

`discard(B)` takes a read-only borrow, so `B` remains valid after the call. `pass_owned(B)` takes ownership of the buffer and returns that same buffer. The report shows `result inferred unique from argument 1`. If you replace `discard(B)` with `discard_owned(B)`, the call consumes the original binding and the next line triggers `E_USE_AFTER_MOVE`.

The constraints `when A :: ebi:copy()`, `ebi:drop()`, and `ebi:send()` require the instance to support copying, cleanup, and sending, respectively. Use `unique` for a fixed resource parameter that takes ownership. A generic `pass(X) -> X` with signature `pass(A) -> A` infers an owning input when the result owns a resource. Explicit modes remain binding. The compiler checks callback signatures separately from the enclosing function's parameters. For example, `fun((buffer()) -> ok)` allows only a read-only callback. The checker rejects hiding a buffer behind `term()` or substituting a writable callback for a read-only one.

[Storage placement](heap-updates.md#placement) determines the initial contents and lifetime. If a buffer has uninitialized gaps when passed to `pass_owned/1`, fill those gaps after the call before freezing the buffer. A buffer from `heap:zalloc(N)` is immediately readable. A buffer from `heap:alloc(N)` starts with an empty set of initialized bytes.

## Reading callback permissions

The [record retry example](heap-updates.md#run-the-record-examples) uses an ordinary generic `bind/2` signature. To see why one operation can serve different calling conventions, run the checker on the [implementation](../examples/heap/step_result.ebi) together with its caller.

```sh
build/native/ebi check examples/heap/record_retry.ebi examples/heap/step_result.ebi \
    examples/laws/monad.ebi --dump-core
```

- `permission arg1.2/2[ok] -> arg2.call.arg1 dependent` connects the successful payload to the callback argument. For the Result implementation, a callback that reads the cell can borrow the input. A callback that writes it needs an exclusive borrow. A callback that takes it needs ownership. A declaration such as `{error,unique(cell())} | {ok,A}` transfers ownership on error. A known success can borrow its payload for a read. A fixed error payload with no annotation stays read-only. Follow tags, arities and field positions through aliases and forwarding calls. Compare callback permissions on each matching path even if the alternatives appear in different orders.
- The retry example reports `capture for unique`. A [returned reader](../tests/permissions/captures.ebi) reports `storage=unique` when the closure took ownership at creation. `invoke=borrow` allows repeated reads of that storage. `invoke=unique` limits invocation to once across aliases. A closure that borrows a cell locally lets the enclosing function take the cell after its final use.
- `maximum calls` bounds calls made by one receiver. A function can retain a closure without calling it. Transferring an owning closure into a returned field invalidates the original holder. Repeatedly calling a factory is valid if each call hands out a distinct owner.

The [router](../tests/permissions/router.ebi) receives two different callbacks at the second field of a pair. In `repeat/1`, the contract reports `receives arg1.2/2[one] invoke=one` and `receives arg1.2/2[two] invoke=many`. The tag identifies which bound applies. Reordering either the declared alternatives or the branches of the [caller](../tests/permissions/routes.ebi) preserves these bounds.

In `limited/2`, the head of `{K,F}` can be either `peek` or `watch`. The path `arg1.2/2[peek|watch]` in the contract of `inspect/1` covers both tags. Both borrow the reader, so the caller can invoke it again. Adding `give` to the possible inputs would make that second call invalid. The path lists the tags in lexical order. The full checked type retains declaration order, including the order used to assign native ordinals.

In `captured/2`, the same reader reaches `dispatch/1` with either tag. The `use` path keeps its cell in the caller until after the second cell is released. The `give` path transfers the reader and releases its cell first. Passing the reader through more forwarders preserves the two cleanup orders. The generated code uses the existing tag to select the obligation.

A function type can describe a plain function, a borrowed closure or a closure owning a cell. When reading a callback through an old record alias requires a plain field, `permission arg2 no_resource_capture` records this requirement for the second argument supplying that callback. Forwarders propagate the requirement. A caller can save a resource callback before moving the sibling field, while the whole record is live.

Compare `inside/2` and `paired/2` in the [capture examples](../tests/permissions/captures.ebi). In `inside/2`, the local reader takes its branch's cell with it. The outer cell `E` stays live, so the reader borrows it. In `paired/2`, each branch yields `{F,X}`. Call `F()` before `ebi_heap:take(X)` to keep its loan valid. The example `recovered/1` releases the failed attempt's cell before entering `catch`. If `after` raises, the pending reader releases its own cell without running.

See the [capture examples](../tests/permissions/captures.ebi), [permission tests](../tests/permissions/permissions.ebi) and [interface replay rules](interfaces.md#comparing-a-contract-across-modules).

## Checking region origins

Save this module as `points.ebi` and run `ebi check points.ebi --dump-core`.

```erlang
-module(points).
-type point() :: {byte(),byte()}.

-spec make(byte(),byte()) -> local(point()).
make(X,Y) -> P = stack:hint({X,Y}), P.

-spec choose(boolean(),local(point()),local(point())) -> local(point()).
choose(true,X,_) -> X;
choose(false,_,Y) -> Y.

-spec coord(local(point())) -> byte().
coord(P) -> element(1,P).
```

For `make/2`, `caller slot` means the caller must provide storage for the result. For `choose/3`, `from argument 2 from argument 3` means both sources must remain valid. The integer extracted by `coord/1` can be returned independently. Changing the return type of `make/2` to ordinary `point()` triggers `E_LOCAL_ESCAPE`. If you keep `local` and use ordinary tuple construction, the reported origin is `independent`.

Here `byte()` denotes the integer range `0..255`. The current Linux x86-64 target cannot determine a fixed layout for this combination of region types, so `ebi build points.ebi` reports `E_LAYOUT`. For a buildable example, see the fixed-layout version in [Caller result slots and the synchronous native stack](native-stack.md).

## Rerunning the contract tests

After building with the `clang` preset, run the following command from the project root.

```sh
ctest --preset clang -R '^(callbacks|effects|effect_resources|effect_purity|effect_interfaces|generic_resources|specialize|contracts|interfaces|callback_forwarding|closure_permissions|payload_permissions)$'
```
