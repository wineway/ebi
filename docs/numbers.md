# Machine numeric types and checked conversions

This implementation follows the [numeric specification](../spec/04-numbers-layout.md) and the V1.2 requirements. Integer arithmetic first computes the mathematical result. The type checker verifies that the value fits the destination range on writes, argument passing, and returns. The maximum sum in this example is 8589934590. The checker rejects changing the result type of `wide/2` to `u32()`.

```erlang
-module(conversions).
-export([wide/2, byte_value/1, single/1, multiply_add/3]).

-spec wide(u32(), u32()) -> u64().
wide(X, Y) -> X + Y.

-spec byte_value(integer()) -> {ok, u8()} | {error, overflow}.
byte_value(X) -> ebi_num:checked(u8, X).

-spec single(number()) -> {ok, f32()} | {error, overflow}.
single(X) -> ebi_num:checked(f32, X).

-spec multiply_add(f32(), f32(), f32()) -> f32().
multiply_add(X, Y, Z) -> X * Y + Z.
```

Save the example as `conversions.ebi` and run `ebi check conversions.ebi --dump-core` to inspect the result range of `wide/2` and the checked conversions. Run `ebi build conversions.ebi --emit-llvm -o out/conversions` to inspect the native entry points. The native `integer()` input uses a signed 128-bit word. The [numeric union](#numeric-unions) in `single/1` also accepts a binary64 value. The [fixed-width example](#native-numbers) below uses smaller input domains.

## Conversion function

The specification leaves the conversion function's name open. This implementation currently uses `ebi_num:checked(Format, Value)`. The first argument must be a literal atom naming a machine format. A local alias with the same name has no effect on the destination format.

| Format | Value | Result |
|---|---|---|
| `i8`, `i16`, `i32`, `i64`, `i128`, and the corresponding `u` formats | Integer | `{ok, X}` in range, `{error, overflow}` out of range |
| `isize`, `usize` | Integer | Checked against the selected target's logical word size. The current `linux-x86_64` target uses 64 bits. |
| `f32`, `f64` | Integer or floating-point number | Round to nearest, ties to even. Return `{error, overflow}` if the result is nonfinite. |

Integer-to-floating-point conversion determines rounding directly from the original integer's retained and discarded bits. In the example, `single(16777217)` yields `{ok,16777216.0}`. Using `f64` yields `{ok,16777217.0}`. Ordinary floating-point operations and existing `float()` values never narrow automatically to `f32()`. If the function signature specifies a floating-point literal's precision, the compiler converts the decimal text directly to that format. A native `f32()` entry point takes binary32, so the host must perform any necessary conversion before passing the value. For example, `1.5` is exactly representable and `1.1` requires rounding.

## Arithmetic and proof obligations

- Integer addition, subtraction, multiplication, `div`, and `rem` use arbitrary-precision intervals. When a divisor's range includes zero, the analysis treats positive and negative divisors separately. Intervals describe only normal returns. A zero divisor raises `badarith` even in a guard. Dividing the minimum signed value by −1 produces a positive number beyond the signed format's upper bound.
- Floating-point addition, subtraction, multiplication and division round at each step. Arithmetic overflow immediately raises `badarith`. For example, `multiply_add/3` rounds the product to binary32, adds `Z`, and rounds again. A fused multiply-add with a single rounding would change those semantics.
- [Guards](../spec/01-syntax.md#guard-evaluation) run in source order. A false test tries the next sequence or clause. An exception propagates to the enclosing handler. If a target cannot preserve evaluation order, rounding at each step, or exception semantics, it must reject the build.
- Checked conversions can appear in runtime expressions in both ordinary and pure functions. Ebi's current Rocq translation lacks a model of floating-point arithmetic and rejects proofs that depend on those results.

## Dividing numbers

Use `7.0 / 2.0` for the fractional quotient `3.5`, `7 div 2` for the integer quotient `3`, and `7 rem 2` for the remainder `1`. [Floating-point division](../spec/04-numbers-layout.md#floating-point-division) requires both inputs and the result to share one type. The compiler rejects `7 / 2`, `7 / 2.0` and mixed floating-point formats with `E_NUMERIC_FORMAT` at `/`. To divide integer variables as floats, explicitly convert each input to the same format using `ebi_num:checked/2` and handle any conversion failure.

```erlang
-spec ratio(f32(), f32()) -> f32().
ratio(X, Y) -> X / Y.
```

`ratio/2` uses LLVM `fdiv float` and rounds once to binary32. Both `float()` and `f64()` use `fdiv double`, but each requires its own operand type. Division preserves the sign of a zero result. Dividing by either signed zero or overflowing the result raises `badarith` in expressions and guards. A failed native call leaves the result slot unchanged.

### Signed quotients and remainders

[Integer division](../spec/04-numbers-layout.md#integer-division) truncates toward zero. For example, `-7 div 2` and `7 div -2` both give `-3`. Their remainders are `-1` and `1` respectively. The sign of a nonzero remainder follows the dividend. Both operators raise `badarith` on division by zero.

```erlang
-spec restore(integer(), integer()) -> integer().
restore(X, Y) -> (X div Y) * Y + X rem Y.

-spec checked(i128(), i128()) -> {ok,u128()} | {error,overflow}.
checked(X, Y) -> ebi_num:checked(u128, X div Y).
```

For `X = -2^127` and `Y = -1`, the quotient is `2^127` and the remainder is zero. The intermediate quotient retains its high bit, so `restore/2` returns `X` and `checked/2` returns `{ok, 2^127}`. A function declared to return `i128()` cannot return `X div Y` for arbitrary `i128()` inputs. The type checker rejects it. An `integer()` return type accepts the mathematical result, but the controlled native entry uses a signed 128-bit result slot. Delivering this quotient directly returns `integer_limit` and leaves the slot unchanged.

The LLVM target supports literal magnitudes up to 1024 bits and integer arithmetic results up to 2048 bits in SSA. It can divide wide intermediate values before checking a [native result slot](../spec/11-runtime-interop.md#native-integer-division). An expression requiring a wider representation fails at build time.

## Protecting a division in a guard

A later clause cannot recover from a guard exception. Write the check before the division if zero should select another branch.

```erlang
-spec safe_positive(i32()) -> boolean().
safe_positive(X) when X /= 0 andalso 10 div X > 0 -> true;
safe_positive(_) -> false.
```

For `X = 0`, `andalso` skips the division and the second clause returns `false`. Without the zero check, the division raises `error:badarith`. An enclosing `try` can catch it. Putting `orelse true` after the division cannot prevent the exception. The strict operators `and` and `or` evaluate the right operand even when the left operand already determines the boolean result.

## Comparing numbers

Numeric operands of `==`, `/=`, `<`, `=<`, `>` and `>=` must have the same comparison type. `1 == 1.0`, `i32()` against `u64()`, and `f32()` against `f64()` all fail with `E_NUMERIC_COMPARISON`. Ordinary integer ranges such as `byte()` refine `integer()`. A machine format such as `u8()` is a distinct type even when the ranges agree.

A direct literal can take a type from the other operand. If `X` is `u8()`, `X < 255` type-checks and `X < 256` fails. If `F` is `f32()`, `1.1 == F` rounds the literal directly to binary32. Binding `N = 1.1` first gives `N` its own type, so `N == F` requires an explicit conversion. Narrow `number()` with `is_integer/1` or `is_float/1` before comparing it with a literal.

Use `ebi_num:checked/2` to choose a common type and handle conversion failure. For example, `i128()` can represent every `i32()` and `u64()` value. Converting an integer to a floating-point format can round it, as in this example.

```erlang
-spec rounded_equal(i64(), f64()) -> boolean().
rounded_equal(X, Y) ->
    case ebi_num:checked(f64, X) of
        {ok, F} -> F == Y;
        {error, overflow} -> false
    end.
```

`rounded_equal(9007199254740993, 9007199254740992.0)` returns `true` because the conversion rounds the integer down. Writing `9007199254740993 > 9007199254740992.0` directly would fail type checking.

Use `=:=` and `=/=` to include the numeric category in the comparison. `1 =:= 1.0` is `false` and `1 =/= 1.0` is `true`. Exact equality distinguishes the two floating-point zeros, while `==` treats them as equal. Two equal nonzero floats compare exactly equal across formats. The same [rules](../spec/02-types.md#observable-equality) apply in guards and to corresponding tuple fields. Both operands are evaluated from left to right even when their static types settle exact equality.

<a id="numeric-unions"></a>

## Passing a numeric union

```erlang
-module(choice).
-export([choose/3, positive_integer/1]).

-spec pick(boolean(), A, A) -> A.
pick(true, X, _) -> X;
pick(false, _, Y) -> Y.

-spec choose(boolean(), i32(), f64()) -> i32() | f64().
choose(B, X, Y) -> pick(B, X, Y).

-spec positive_integer(i32() | f64()) -> boolean().
positive_integer(N) -> is_integer(N) andalso N > 0.
```

The compiler infers `A = i32() | f64()`. The selected value keeps its original bits. On the floating-point path the guard in `positive_integer/1` skips the integer comparison. An exact match on `1` also excludes `1.0`.

Run `ebi build choice.ebi -o out/choice` and inspect `entries` in `choice.abi.json`. On Linux x86-64 the result slot of `choose/3` has 16 bytes. The first eight contain the payload. Byte eight holds the tag, and the remaining seven bytes are zero. For `-1` the tag is 0 and the payload is `0x00000000ffffffff`. For `-0.0` the tag is 1 and the payload is `0x8000000000000000`.

Read the slot only after a successful status. To call `positive_integer/1`, pass its result pointer, the tag and the payload in that order. Use the [ABI report](../spec/11-runtime-interop.md#numeric-union-abi) for each signature. For example, `u8() | f32()` uses tags 0 and 2 with a 32-bit payload. A tag of 1 is invalid for that type.

<a id="native-numbers"></a>

## Fixed-width native entry points

Restrict the input of `byte_value/1` to `i64()` and the input of `single/1` to `u32()`. Leave the other two functions unchanged. Save the following module as `numeric.ebi`.

```erlang
-module(numeric).
-export([wide/2, byte_value/1, single/1, multiply_add/3]).

-spec wide(u32(), u32()) -> u64().
wide(X, Y) -> X + Y.

-spec byte_value(i64()) -> {ok, u8()} | {error, overflow}.
byte_value(X) -> ebi_num:checked(u8, X).

-spec single(u32()) -> {ok, f32()} | {error, overflow}.
single(X) -> ebi_num:checked(f32, X).

-spec multiply_add(f32(), f32(), f32()) -> f32().
multiply_add(X, Y, Z) -> X * Y + Z.
```

```sh
ebi build numeric.ebi -O0 --emit-llvm -o out/O0
ebi build numeric.ebi -O2 --emit-llvm -o out/O2
```

Each directory contains `numeric.o`, `numeric.abi.json`, and two IR files. Inspect `multiply_add/3` in `numeric.before.ll` and `numeric.ll`. Both should retain `fmul float` and `fadd float` and check that each step produces a finite result.

The host allocates the result slot according to the ABI report from the same build and calls the symbol using the parameter formats listed in `entries`. Expect `byte_value(255)` to return `status.ok` with the single byte `ff`. For `byte_value(256)`, expect `atoms.overflow` and leave the result slot unread. For `multiply_add/3`, nonfinite input gives `status.nonfinite`. Arithmetic overflow with finite inputs gives `status.badarith`.

After building with the `clang` preset, run `ctest --preset clang -R '^(numbers|number_ranges|numeric_comparisons|llvm_numeric_comparisons|llvm_numeric_union|numeric_division|llvm_numeric_division|llvm_integer_division|llvm_guards|llvm_aot)$'` to repeat the [numeric tests](../tests/numbers.py), [integer range checks](../tests/number_ranges.cpp), [comparison types](../tests/numeric_comparisons.py), [native comparisons](../tests/llvm_numeric_comparisons.py), [mixed numeric unions](../tests/llvm_numeric_union.py), [division types](../tests/numeric_division.py), [native floating-point division](../tests/llvm_numeric_division.py), [native integer division](../tests/llvm_integer_division.py), [guard exceptions](../tests/llvm_guards.py) and [native arithmetic and IR checks](../tests/llvm_aot.py).
