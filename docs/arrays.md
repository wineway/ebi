# Numeric arrays and borrowed slices

This subset implements [contiguous arrays and views](../spec/04-numbers-layout.md), the [evaluation order for sequence operations](../spec/10-library.md), and [exclusive byte views](#exclusive-byte-views). Lengths, indices, and offsets count elements. Indices start at 0.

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

`array(N,A)` has exactly `N` elements. A literal fixes the length at compile time. A named index can vary between calls. The runtime supplies the length of `slice(A)`, and `slice(N,A)` also carries a length constraint. When multiple parameters in a signature share the same `N`, an ordinary entry point checks that their lengths match. A slice of known length can be passed to `slice(A)`. If a checked function requires equal lengths, passing two dynamic slices alone cannot establish that equality.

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

### Running a native reduction

The [sequence examples](../tests/placement/sequences.ebi) include `selected/1`, the reduction used above. Build both variants from the repository root.

```sh
ebi build tests/placement/sequences.ebi -O3 --emit-llvm --opt-report -o fused
ebi build tests/placement/sequences.ebi -O3 --emit-llvm --opt-report --no-sequence-fusion -o staged
```

Look up `selected/1` in `sequences.abi.json` and find its symbol in `sequence_loops`. The fused version has one `map-filter-sum` loop, with the two producer locations and zero scratch bytes. The staged version has three loops. It reserves eight bytes each for the mapped array and the filtered prefix. Input bytes `0,2,3,4` give 16 on both paths. The `sequence_fusion` flag tells you whether the compiler considered fusion. The rows show which loops it actually combined. These are lowering decisions before LLVM optimizations.

Fusion requires a single-use chain and known callbacks whose integer operations stay within their proven bounds. Shared intermediate results, captured variables, observable effects, potential exceptions and floating-point reductions retain their stages. In particular, an error during mapping prevents even the first filter callback. A terminal `error(Atom)` reports an exception. The `error_atoms` table distinguishes custom exception codes from the positive codes of returned `{error,Atom}` values.

### Varying the length between calls

An explicit scalar parameter can bound the length of an input array. The [varying-length examples](../tests/placement/sequences_dynamic.ebi) include this version of the reduction.

```erlang
-spec selected(array(N,u8()), ebi:val(N,0..4096)) -> 0..266342400.
selected(Data, _) ->
    Mapped = ebi_array:map(fun square/1, Data),
    Kept = ebi_array:filter(fun above_nine/1, Mapped),
    ebi_vector:sum(Kept).
```

Build it with `ebi build tests/placement/sequences_dynamic.ebi -O3 --emit-llvm -o varying`. The host passes the result slot, the data pointer, the array length and the scalar value of `N`. The last two must agree and be at most 4096. Both are checked even though the function head ignores the scalar. A null pointer is valid for length zero. The result is 0 for an empty input, 16 for `0,2,3,4`, and 266342400 for 4096 copies of 255.

The scalar may appear before or after the array. A separate range such as `0..4096` without the shared index cannot supply the bound. In `sequence_loops`, `length_index` identifies the shared index, `length_parameter` gives the position of the scalar starting at 1, and `capacity` gives the upper limit. Mapping visits exactly `N` elements. The filter exposes only the retained prefix. With `--no-sequence-fusion`, each of these steps reserves 8192 bytes for its output, even on a shorter call. The fused loop reserves no array storage.

Native local arrays and filtered prefixes require a fixed capacity. Each native frame has a 32 KiB limit for sequence temporaries, including indexed vectors. Functions that reserve this space keep their own frames. LLVM can still inline a fused reduction that needs no scratch. The compiler rejects excess scratch space before publishing an object. A recursive loop can continue with its original argument after using a local stage. It cannot carry a view of that stage into a reused frame or save its address across a suspension. These restrictions also apply with `--no-inline`.

The checked length must be available in the function that runs the stages. A private function may receive it together with its array. Higher-order calls that require expanding a separate function into the caller currently lack a local length parameter for that expansion. A same-named index in the caller cannot serve as evidence.

## Borrowing and origins

Run `ebi check window.ebi --dump-core` to see that the result of `tail/1` borrows `argument 1 [2,4)`. Nested slices refer to the original data by absolute ranges without copying the payload. The summary uses `?` for dynamic endpoints. The runtime retains the actual position and length. When several paths are possible, the summary keeps each origin. A function can use a slice of a local array internally. Any slice it returns must trace back to an input parameter.

An ordinary `-export` accepts read-only slices as inputs. An interface that returns a slice must use `-export_ebi`, and callers must also pass origin checks. A view cannot be hidden in `term()`, an unchecked generic argument, a message, an exception, or an escaping closure. The checker also rejects patterns that could include the view in a `badmatch` exception. Use `case` to separate success and failure paths explicitly. This subset conservatively rejects containers it cannot track, indirect callbacks, and handwritten external array signatures. Only a checked byte view can grant write access. Elements must be copyable numeric values.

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

- Creating a buffer view checks the bounds and requires the entire selected range to be initialized. Nested slices still refer to the same buffer. Reading an element fetches the corresponding byte from the buffer at that point. The independent snapshot returned by `ebi_mem:read/3` remains usable after the buffer is freed.
- While the borrow is active, you cannot free, freeze, or transfer the source. The checker rejects writes and `copy/5` operations unless it can prove that the destination range is disjoint from the borrow. It recognizes constant offsets and lengths and fixed-width binary literals. Passing the buffer through an arbitrary writable parameter counts as a possible write to the entire buffer.
- A slice returned across a function boundary must trace back to a borrowed parameter. If it could come from several parameters, the checker verifies each one. An escaping slice cannot depend on a local owner, an anonymous temporary, or a source that a branch is about to clean up. You may borrow a subbuffer inside an `arena`. Its slices cannot outlive the region.
- A `try` that successfully delivers a view keeps its source alive. A `catch` path that receives no view may clean up the source. An `after` block may free the buffer once the read is complete. The checker rejects the release if the pending result still contains a slice of that buffer. It also conservatively rejects unknown origins in recursion, and control flow it cannot track.
- Use `-export_ebi` to pass slices that may refer to buffers across module boundaries. LLVM accepts numeric views at native entry points. Native calls that return a view of a buffer handle are still unsupported. Native builds of both `bytes.ebi` and the earlier `window.ebi` report `E_LLVM_UNSUPPORTED`.

## Exclusive byte views

Use `ebi_slice:checked_sub_mut/3` to borrow an initialized range of a writable buffer or an existing exclusive view. Its successful result contains a slice. Use `ebi_slice:put/3` to replace a single byte in that range. The [native example](../tests/placement/mutable_views.ebi) includes the following private helper and two adjacent children of one parent.

```erlang
-module(editor).
-export([paired/1]).

-spec stamp(borrow_mut(slice(3,u8())), u8()) -> ok | {error,bounds}.
stamp(S,V) -> ebi_slice:put(S,2,V).

-spec paired(u8()) -> u8().
paired(V) ->
    {ok,B} = heap:zalloc(8),
    {ok,S} = ebi_slice:checked_sub_mut(B,1,6),
    {ok,L} = ebi_slice:checked_sub_mut(S,0,3),
    {ok,R} = ebi_slice:checked_sub_mut(S,3,3),
    ok = stamp(L,V),
    ok = ebi_slice:put(R,0,29),
    ebi_slice:get(S,2).
```

Save this as `editor.ebi` and run `ebi build editor.ebi --no-inline --emit-llvm -o out`. The children cover absolute ranges `[1,4)` and `[4,7)`. The writes reach bytes 3 and 4 of `B`. When both succeed, the final read returns `V`. Changing the start of `R` from 3 to 2 causes `E_BORROW_CONFLICT` because the write through `L` still has to run.

- Each child is checked against its immediate parent. Invalid offsets, lengths and indices return `{error,bounds}` without writing. A zero-length slice at the end is valid and has no writable index. The compiler rejects definite initialization gaps. A gap detected at runtime raises `badarg`.
- An exclusive loan excludes overlapping reads and writes through other paths until its last use. A shared subview temporarily restricts writes. Adjacent intervals and empty intervals have no bytes in common. When dynamic ranges may overlap, finish using the first loan before requesting the second.
- A failed request delivers no loan. A successful branch keeps the loan while its result is live. The compiler tracks exceptional paths and rejects a live exclusive loan across a suspension. You cannot return the exclusive view, capture it in an escaping closure, send it as a message or obtain write access from a read-only view.
- A private helper or a rechecked `-export_ebi` function can require `borrow_mut(slice(u8()))` or a fixed-length equivalent. The internal LLVM call passes the original handle, absolute offset and byte count. The caller retains ownership and cleanup responsibility. No public native entry point accepts this descriptor.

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
- This native path supports indexing and slicing input views. The [native reductions](#running-a-native-reduction) above also work on bounded inputs. The complete `window.ebi` example still requires front-end checks because it returns locally constructed array storage from `data/0`.

The [array tests](../tests/arrays.py) cover element types, lengths, and bounds. The [buffer borrow tests](../tests/slice_loans.py) cover returns across functions, last uses, and branch cleanup. The [interval comparison](../tests/slice_intervals.py) checks loans against byte sets. The [native write tests](../tests/llvm_mutable_slices.py) check offsets, failure paths and cleanup. The [native ABI tests](../tests/array_abi.py) check 14 machine formats, signed zeros, subnormal numbers, nonfinite values, and length constraints.
