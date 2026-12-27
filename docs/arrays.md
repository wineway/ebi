# Numeric arrays and read-only slices

This subset implements [contiguous arrays and views](../spec/04-numbers-layout.md), the [evaluation order for sequence operations](../spec/10-library.md), and the read-only operations in V1.5. Lengths, indices, and offsets count elements. Indices start at 0.

## Creating, indexing, and reducing arrays

Save this program as `window.ebi` and run `ebi check window.ebi --dump-core` to inspect slice origins, callbacks, and inferred effects. The tail contains `{3,4}`. Of the squared values, only 16 exceeds 9, so the expected result of `main/0` is `{{ok,3},16}`. This example illustrates front-end checks. The [native entry point](#native-view) below shows how to build a function that takes a slice.

```erlang
-module(window).
-export([main/0,first/1]).
-export_ebi([tail/1]).
-check({selected/1, [pure]}).

-spec data() -> array(4,u8()).
data() -> ebi_array:from_tuple({0,2,3,4}).

-spec tail(array(4,u8())) -> slice(2,u8()).
tail(A) ->
    S = ebi_slice:sub(A,1,3),
    ebi_slice:sub(S,1,2).

-spec first(slice(u8())) -> {ok,u8()} | {error,bounds}.
first(S) -> ebi_slice:at(S,0).

-spec square(u8()) -> 0..65025.
square(X) -> X * X.

-spec above_nine(u16()) -> boolean().
above_nine(X) -> X > 9.

-spec selected(array(4,u8())) -> u32().
selected(A) ->
    Squared = ebi_array:map(fun square/1,A),
    Kept = ebi_array:filter(fun above_nine/1,Squared),
    ebi_vector:sum(Kept).

-spec main() -> {{ok,u8()} | {error,bounds},u32()}.
main() ->
    A = data(),
    {first(tail(A)),selected(A)}.
```

`array(N,A)` has a fixed length. The runtime supplies the length of `slice(A)`, and `slice(N,A)` also carries a length constraint. When multiple parameters in a signature share the same `N`, an ordinary entry point checks that their lengths match. A slice of known length can be passed to `slice(A)`. If a checked function requires equal lengths, passing two dynamic slices alone cannot establish that equality.

| Operation | Semantics and checks |
|---|---|
| `ebi_array:fill(N,Init)` | `N` must be a statically known nonnegative length. Evaluate `Init` once, even for length 0, then copy the element. |
| `ebi_array:from_tuple(T)` | The tuple shape must be known. Evaluate each field once, from left to right. The expected type or the common format of the fields determines the element format. An empty tuple or a tuple of plain integer literals requires an explicit array type. |
| `ebi_array:length(A)`, `ebi_slice:length(S)` | Return the element count. |
| `ebi_array:get(A,I)`, `ebi_slice:get(S,I)` | Require a static proof of `0 ≤ I < N`. An empty sequence has no valid index. |
| `ebi_array:at(A,I)`, `ebi_slice:at(S,I)` | Check a dynamic integer index and return `{ok,Value}` or `{error,bounds}`. |
| `ebi_slice:sub(Data,O,L)` | Create a read-only view of an array or slice. Require a static proof of `0 ≤ O ≤ N` and `0 ≤ L ≤ N−O`. The empty slice at `O=N,L=0` is valid. |
| `ebi_slice:checked_sub(Data,O,L)` | For dynamic integers, check the offset first, then the length. Return `{ok,Slice}` or `{error,bounds}`. |
| `ebi_array:map(F,A)` | Apply a unary function in order. Return a new array of the same length with the element format of the results. |
| `ebi_array:filter(P,A)` | Apply a Boolean predicate in order. Return a variable-length sequence that owns its data and preserves the relative order of the retained elements. |
| `ebi_vector:length(V)`, `ebi_vector:at(V,I)`, `ebi_vector:sum(V)` | Accept the result of `filter/2`. The length counts the retained elements. Indexing returns a checked result. Summation starts at 0 or 0.0 and adds the retained elements one at a time in order. |

The example computes all four squares before filtering for values greater than 9. If the second call during mapping raises an error, the filter predicate never runs. You can supply a direct reference to a named function or write an anonymous function inline. Ordinary functions may use callbacks with side effects. In a function marked `pure`, the checker must be able to establish callback purity. These primitives cannot appear in guards. The current Rocq translation lacks a model of these operations for total functions, so it cannot verify `-total` definitions that depend on them.

Integer reductions use mathematical integers. For at most 4096 elements in the range `0..65025`, the maximum sum is 266342400. The inferred range includes the sum of the empty sequence. Floating-point reductions round each step to the [specified precision](numbers.md) and check for nonfinite results.

## Borrowing and origins

Run `ebi check window.ebi --dump-core` to see that the result of `tail/1` borrows `argument 1 [2,4)`. Nested slices refer to the original data by absolute ranges without copying the payload. The summary uses `?` for dynamic endpoints. The runtime retains the actual position and length. When several paths are possible, the summary keeps each origin. A function can use a slice of a local array internally. Any slice it returns must trace back to an input parameter.

An ordinary `-export` accepts read-only slices as inputs. An interface that returns a slice must use `-export_ebi`, and callers must also pass origin checks. A view cannot be hidden in `term()`, an unchecked generic argument, a message, an exception, or an escaping closure. The checker also rejects patterns that could include the view in a `badmatch` exception. Use `case` to separate success and failure paths explicitly. This subset conservatively rejects containers it cannot track, indirect callbacks, handwritten external array signatures, and writable or exclusive borrows. Elements must be copyable numeric values.

### Borrowing bytes from a buffer

In checked code, `ebi_slice:checked_sub(B,O,L)` can also take an `ebi_mem:buffer()` as its source. Save this example as `bytes.ebi` and run `ebi check bytes.ebi --dump-core` to inspect the borrow. The offset and length count bytes. With a constant length of 2, the success result retains the type `slice(2,u8())`. The runtime checks the buffer capacity and returns `{error,bounds}` for an out-of-bounds range. Only the success path creates a borrow.

```erlang
-module(bytes).
-export([main/0]).
-export_ebi([window/1]).

-spec window(buffer()) -> {ok,slice(2,u8())} | {error,bounds}.
window(B) -> ebi_slice:checked_sub(B,1,2).

-spec main() -> u8().
main() ->
    {ok,B} = ebi_mem:alloc(3),
    ok = ebi_mem:write(B,0,<<7,8,9>>),
    {ok,S} = window(B),
    T = ebi_slice:sub(S,1,1),
    ok = ebi_mem:write(B,0,<<0,0>>),
    V = ebi_slice:get(T,0),
    ok = ebi_mem:free(B),
    V.
```

If allocation and all reads and writes succeed, the expected result is `9`. Creating `T` is the last use of `S`. The next write covers `[0,2)`, adjacent to the range `[2,3)` of `T`. If you overwrite the third byte or move `free/1` before the read, the checker reports `E_BORROW_CONFLICT` and points to the borrow, the conflict, and the subsequent use.

- Creating a view checks only the bounds. Nested slices still refer to the same buffer. Reading an element fetches the corresponding byte from the buffer at that point. The independent snapshot returned by `ebi_mem:read/3` remains usable after the buffer is freed.
- While the borrow is active, you cannot free, freeze, or transfer the source. The checker rejects writes and `copy/5` operations unless it can prove that the destination range is disjoint from the borrow. It recognizes constant offsets and lengths and fixed-width binary literals. Passing the buffer through an arbitrary writable parameter counts as a possible write to the entire buffer.
- A slice returned across a function boundary must trace back to a borrowed parameter. If it could come from several parameters, the checker verifies each one. An escaping slice cannot depend on a local owner, an anonymous temporary, or a source that a branch is about to clean up. You may borrow a subbuffer inside an `arena`. Its slices cannot outlive the region.
- A `try` that successfully delivers a view keeps its source alive. A `catch` path that receives no view may clean up the source. An `after` block may free the buffer once the read is complete. The checker rejects the release if the pending result still contains a slice of that buffer. It also conservatively rejects unknown origins in recursion, control flow it cannot track, and writable views.
- Use `-export_ebi` to pass slices that may refer to buffers across module boundaries. LLVM accepts numeric views at native entry points. A slice created from a buffer handle must stay within the function that created it. Native builds of both `bytes.ebi` and the earlier `window.ebi` report `E_LLVM_UNSUPPORTED`.

<a id="native-view"></a>

## Native entry points and physical formats

The following example keeps only `first/1`, which reads the input slice. Save this module as `first_byte.ebi`.

```erlang
-module(first_byte).
-export([first/1]).

-spec first(slice(u8())) -> {ok,u8()} | {error,bounds}.
first(S) -> ebi_slice:at(S,0).
```

```sh
ebi build first_byte.ebi -o out
cat out/first_byte.abi.json
```

On Linux x86-64, `out/first_byte.o` provides the native entry point for `first_byte:first/1`. Look up its symbol, parameters, and result layout in the report's `entries`. This function needs no resource context. The caller supplies a one-byte result slot, then a pointer to the start of the data and the element count. The `stride` is 1. Given the two bytes `03 04` and length 2, expect `status.ok` and a result slot containing 3. For length 0, expect `atoms.bounds` and leave the result slot unread. Interpret status codes using the report from the same build.

- Numeric views use contiguous little-endian storage. Supported formats are `u8` through `u128`, `i8` through `i128`, `usize`, `isize`, `f32`, and `f64`. Word-sized integers are 64 bits on this target. Read-only covariance requires compatible element ranges and identical formats. A native interface must specify a concrete machine representation.
- The host must keep the entire range readable throughout its use and ensure that it does not overlap the result slot. The entry point first checks fixed or shared lengths, then checks pointer arithmetic and verifies that all floating-point elements are finite. To round a higher-precision value to `f32`, perform a [checked conversion](numbers.md) first.
- This native path supports indexing and slicing input views. The full sequence of container construction, mapping, filtering, and variable-length reduction in `window.ebi` is still limited to front-end checks.

The [array tests](../tests/arrays.py) cover element types, lengths, and bounds. The [buffer borrow tests](../tests/slice_loans.py) cover returns across functions, last uses, and branch cleanup. The [native ABI tests](../tests/array_abi.py) check 14 machine formats, signed zeros, subnormal numbers, nonfinite values, and length constraints.
