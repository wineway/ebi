# Integer vector length specialization

Ebi can select a private implementation of a two-vector function when the checker establishes a requested length. The [specialization rules](../spec/03-generics.md#partial-application-monomorphization-and-specialization) still require evidence that the two input lengths agree.

## Choosing a call target

Save the following program as `weights.ebi`. The two parameters of `dot/2` share a length variable `N`. Each entry in `-specialize` binds that variable to a nonnegative integer literal.

```erlang
-module(weights).
-export([four/2, route/2, sample/0]).
-total([dot/2]).
-specialize(dot/2, [{N, 4}, {N, 8}, {N, 16}]).

-spec dot(ebi:vec(N, integer()), ebi:vec(N, integer())) -> integer().
dot([], []) -> 0;
dot([X | Xs], [Y | Ys]) -> X * Y + dot(Xs, Ys).

-spec four(ebi:vec(4, integer()), ebi:vec(4, integer())) -> integer().
four(Left, Right) -> dot(Left, Right).

-spec route(ebi:vec(M, integer()), ebi:vec(M, integer())) -> integer().
route(Left, Right) -> dot(Left, Right).

-spec sample() -> integer().
sample() -> dot([1, 2, 3, 4], [5, 6, 7, -8]).
```

With the [Rocq toolchain](rocq.md#building-from-a-clean-directory) configured, build the module on Linux x86-64.

```sh
ebi build weights.ebi -O3 --emit-llvm --dump-core --dump-runtime -o out > checked.txt
```

Look for `specialization full N=4` in `checked.txt`. Both `four/2` and `sample/0` call that instance. The checker obtains the length from the parameter types in `four/2` and the list constructors in `sample/0`. Identical requests reuse one instance. The private symbol names may change between builds.

| Evidence available at the call | Target |
|---|---|
| Both lengths equal 4, 8, or 16 | Private instance for that length |
| Both lengths equal 3 | General `dot/2` |
| Equal lengths with an unknown value, as in `route/2` | General `dot/2`, even if a host later supplies four elements |
| Unequal lengths or missing equality evidence | The call fails checking |

In `out/weights.before.ll`, follow the direct calls using the symbols from `out/weights.abi.json`. Each private loop starts with a constant count. The general loop starts with the count supplied by the caller. The optimizer may inline a call or eliminate unused private functions. The language makes no promise about loop unrolling or vectorization.

## Calling the native entry

Save this host as `host.cpp`. The public symbol for `four/2` accepts a result slot followed by a pointer and element count for each vector.

```cpp
#include <cstdint>
#include <cstdio>

using Integer = __int128;
extern "C" uint32_t ebi_7_weights_four_2(Integer*, const Integer*, uint64_t,
                                         const Integer*, uint64_t);

int main() {
    Integer left[] = {1, 2, 3, 4}, right[] = {5, 6, 7, -8}, result = 0;
    uint32_t status = ebi_7_weights_four_2(&result, left, 4, right, 4);
    if (status != 0 || result != 6)
        return 1;
    std::puts("6");
}
```

```sh
clang++-21 -std=c++20 host.cpp out/weights.o -o weights
./weights
```

The program prints `6`. Keep both input spans readable for the call and use a separate writable result slot. Each `integer()` element occupies 16 bytes in the native ABI. A null input pointer is valid only for an empty vector. The caller must supply enough backing storage for each count.

| Status | Meaning |
|---|---|
| `0` (`ok`) | The result slot contains a signed 128-bit integer. |
| `2` (`badarg`) | A required pointer is null, the byte length exceeds `INT64_MAX`, or the address range wraps. |
| `4` (`integer_limit`) | A vector element or a return value cannot fit in signed 128 bits. |
| `5` (`length`) | The counts disagree or violate a fixed length at the entry. |

Read the result only on success. For example, two counts of 3 fail with status 5 at `four/2` and are valid at `route/2`.

## Scope of native lowering

The LLVM path supports a shared named or constant length and the `integer()` element and return types shown above. The recursive form has two unguarded clauses, an integer seed for the empty pair and a step with distinct head and tail bindings. The step can combine the heads, integer literals, and one recursive call on the corresponding tails using `+`, `-`, and `*`. Other recursive bodies require separate lowering support.

The compiler checks the recursive target and tail order, then evaluates the step from the last pair back to the first in constant stack space. This preserves the grouping of a right fold, including subtraction. For `dot/2` the product uses 256 bits and the addition uses 257 bits. Each recursive return must fit in signed 128 bits before its caller can use it. A large product may cancel against the suffix in the same step. An overflowing suffix still fails even if a later step would have canceled it.

Direct list arguments such as `[X, 2] ++ [3, 4]` evaluate their elements in source order. Their temporary storage shares the 32 KiB per-frame limit for [numeric sequences](arrays.md). Functions that reserve this storage stay out of line so each retains its own budget. Passing a host vector by pointer and count requires no such copy.

The [native regression test](../tests/llvm_index_specialization.py) checks both call paths, an order-sensitive recurrence in a second module, wide arithmetic, and invalid arguments.
