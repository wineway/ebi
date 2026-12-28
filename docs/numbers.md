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

Save the example as `conversions.ebi` and run `ebi check conversions.ebi --dump-core` to inspect the result range of `wide/2` and the checked conversions. The ranges of `integer()` and `number()` exceed what these native entry points can represent, so running `build` directly reports `E_LLVM_UNSUPPORTED`. The [native version](#native-numbers) below uses fixed-width inputs.

## Conversion function

The specification leaves the conversion function's name open. This implementation currently uses `ebi_num:checked(Format, Value)`. The first argument must be a literal atom naming a machine format. A local alias with the same name has no effect on the destination format.

| Format | Value | Result |
|---|---|---|
| `i8`, `i16`, `i32`, `i64`, `i128`, and the corresponding `u` formats | Integer | `{ok, X}` in range, `{error, overflow}` out of range |
| `isize`, `usize` | Integer | Checked against the selected target's logical word size. The current `linux-x86_64` target uses 64 bits. |
| `f32`, `f64` | Integer or floating-point number | Round to nearest, ties to even. Return `{error, overflow}` if the result is nonfinite. |

Integer-to-floating-point conversion determines rounding directly from the original integer's retained and discarded bits. In the example, `single(16777217)` yields `{ok,16777216.0}`. Using `f64` yields `{ok,16777217.0}`. Ordinary floating-point operations and existing `float()` values never narrow automatically to `f32()`. If the function signature specifies a floating-point literal's precision, the compiler converts the decimal text directly to that format. A native `f32()` entry point takes binary32, so the host must perform any necessary conversion before passing the value. For example, `1.5` is exactly representable and `1.1` requires rounding.

## Arithmetic and proof obligations

- Integer addition, subtraction, multiplication, `div`, and `rem` use arbitrary-precision intervals. When a divisor's range includes zero, the analysis treats positive and negative divisors separately. Intervals describe only normal returns. Under Erlang semantics, division by zero still raises `badarith` or causes guard failure. Dividing the minimum signed value by −1 produces a positive number beyond the signed format's upper bound.
- Floating-point addition, subtraction, and multiplication on operands of the same format round at each step. Arithmetic overflow immediately raises `badarith`. For example, `multiply_add/3` rounds the product to binary32, adds `Z`, and rounds again. A fused multiply-add with a single rounding would change those semantics. The `/` operator uses floating-point division.
- Guards use short-circuit evaluation in source order. An arithmetic error fails only the current guard sequence, so other sequences or clauses can still be tried. Exceptions in function bodies and branches propagate normally. If a target cannot preserve evaluation order, rounding at each step, or exception semantics, it must reject the build.
- Checked conversions can appear in runtime expressions in both ordinary and pure functions. Ebi's current Rocq translation lacks a model of floating-point arithmetic and rejects proofs that depend on those results.

## Comparing integers and floats

A comparison preserves the original values. For example, `9007199254740993 > 9007199254740992.0` is true. Converting the integer to binary64 first would round it down and change the answer. The native backend handles both operand orders, including fractions, subnormal values, and 128-bit integers.

`1 == 1.0` is true and `1 =:= 1.0` is false. Two floats with the same value compare exactly equal across formats, except that `=:=` distinguishes positive and negative zero. The same [rules](../spec/02-types.md#observable-equality) apply in guards and to corresponding tuple fields. Both operands are evaluated from left to right even when their static types settle exact equality.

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

After building with the `clang` preset, run `ctest --preset clang -R '^(numbers|number_ranges|llvm_numeric_comparisons|llvm_aot)$'` to repeat the [numeric tests](../tests/numbers.py), [integer range checks](../tests/number_ranges.cpp), [mixed comparisons](../tests/llvm_numeric_comparisons.py), and [native arithmetic and IR checks](../tests/llvm_aot.py).
