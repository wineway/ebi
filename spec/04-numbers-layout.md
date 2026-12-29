# 04 Numbers, native layouts, arrays, and slices

[Specification](README.md) · [Previous — Generics](03-generics.md) · [Next — Ownership](05-ownership.md)

This chapter draws on `approved-plan.md`, section 2 (lines 407–569), section 4 (lines 1036–1039 and 1060–1075), section 5 (lines 1390–1406), and section 6 (lines 1683–1701). V1.2 specifies machine numeric types. V1.3 specifies aggregates and layout queries. V1.5 supports arrays of static length and dynamic views. V1.7 verifies mandatory native entry points and stack layouts. V2.2 introduces symbolic lengths and the associated proofs.

## Value domains and formats

| Type | Meaning |
|---|---|
| `integer()`, `float()`, `number()` | Arbitrary-precision integers, ordinary floating-point numbers, and the union of the two |
| `42`, `byte()`, `0..65535`, `pos_integer()`, `neg_integer()` | Constants or value domains. Integer ranges include both endpoints |
| `nat()`, `nat(N)`, `fin(N)` | Nonnegative integers, the single natural number N, and integers satisfying `0 ≤ I < N` |
| `i8()` through `i128()`, `u8()` through `u128()` | The bit width W is 8, 16, 32, 64, or 128. The signed range is −2^(W−1) through 2^(W−1)−1. The unsigned range is 0 through 2^W−1 |
| `isize()`, `usize()` | Signed and unsigned ranges based on the pointer width of the target ABI. Portable data formats must specify their own fixed widths |
| `f32()`, `f64()` | IEEE 754 binary32 and binary64 precision. The initial version permits only finite values |

An unbounded endpoint in an integer range is a constant part of the domain. Neither substitution nor proof quantification binds an endpoint. Thus `integer()` and `non_neg_integer()` are closed domains even in a callback signature.

`byte()` and `u8()` have the same value domain. The latter also fixes the machine format. The declaration `-type uint32() :: 0..4294967295.` constrains only the range. Explicit encodings and matching native ABIs use the specified number of significant bits. The encoding operation or ABI determines byte order. A type name alone cannot establish an ordinary value’s actual size, alignment, allocation, or register use.

### Integer refinements

An ordered match can split a single integer domain into several intervals. After a pattern for `11` fails on an `i32()`, the remaining domain is `-2147483648..10 | 12..2147483647`. The remaining value keeps its integer format. All intervals of that value share one integer representation, with no interval tag. Preserve every excluded value in type checking, specialization, matching and proofs. The extreme endpoints determine the range the storage must cover. Removing 11 from `integer()` gives two intervals with open ends. They share the [signed native limit](11-runtime-interop.md#integer-domain-abi) even though the second interval contains only positive values. The mathematical intervals remain unbounded.

For an already established refinement, passing the same value, returning it or placing it in a constructor incurs no further runtime range test, including across a call without inlining. Evidence must hold on every incoming path that supplies an active value. The compiler must establish both membership in the destination domain and lossless representation of the value. A destination annotation alone establishes neither. Keep the original source tests, explicit checked operations and [validation of external inputs](11-runtime-interop.md#integer-domain-abi). Insufficient evidence at a static call remains a type error.

### Integer arithmetic and conversions

```erlang
-spec sum32(u32(), u32()) -> u64().
sum32(A, B) -> A + B.

-spec product(u64(), u32()) -> u128().
product(P, Q) -> P * Q.
```

- Integer `+`, `-`, and `*` compute the mathematical result at each step. Adding two maximum `u32` values yields `8589934590`. Changing the result of `sum32/2` to `u32()` requires stronger input constraints. Otherwise the compiler must reject it. The maximum result of `product/2` is less than 2^96.
- Ordinary integer results can grow or become negative. No intermediate machine operation may wrap around, even when the final result is representable. See [Integer division](#integer-division) for `div` and `rem` and [Floating-point division](#floating-point-division) for `/`.
- Machine integers can participate in ordinary integer arithmetic. Writing a literal, a value from a range, or another machine integer to a different machine format requires it to fall within the destination domain. For dynamic inputs, first narrow the value with a guard or use a checked conversion specifying the target. The conversion returns `{ok, Value}` on success and `{error, overflow}` outside the range. The main plan leaves the conversion function names open. By default, conversions never truncate, wrap, or saturate.
- Validate unchecked external values before relying on their format. The type `usize()` alone cannot establish that an access falls within a particular buffer. Subtraction of natural number indices also requires a proof that the result is nonnegative. See [Dependent types](08-dependent-types.md).

### Integer division

Both operands of `div` and `rem` must be integers. For a nonzero divisor `Y`, the quotient `Q = X div Y` truncates toward zero. The remainder `R = X rem Y` satisfies `X = Q * Y + R` and `abs(R) < abs(Y)`. A nonzero remainder has the sign of `X`.

| X | Y | X div Y | X rem Y |
|---:|---:|---:|---:|
| 7 | 2 | 3 | 1 |
| −7 | 2 | −3 | −1 |
| 7 | −2 | −3 | 1 |
| −7 | −2 | 3 | −1 |
| −1 | 2 | 0 | −1 |
| −6 | 2 | −3 | 0 |

Evaluate both operands once, left to right. An exception in either operand propagates before the division can take place. A zero divisor raises `badarith` for either operation, including in a [guard](01-syntax.md#guard-evaluation) or when the result is discarded. An unselected short-circuit operand is never evaluated.

The quotient of the minimum signed `N`-bit value and −1 is the positive integer `2^(N-1)`. The remainder is zero. Preserve both results exactly, even when the quotient needs a wider representation. The usual range rules still apply to a declared result or a checked conversion. A [native result slot](11-runtime-interop.md#native-integer-division) can have a smaller domain than an intermediate value.

### Floating-point arithmetic

For machine floating-point operands of the same format, each `+`, `-`, and `*` operation rounds to the nearest value at the specified precision, breaking ties toward the even significand. Preserve signed zero. A conversion between precisions or from an integer to a machine floating-point type must explicitly specify the destination precision. Converting the integer `16777217` to `f32` and `f64` yields floating-point values representing `16777216` and `16777217`, respectively. Reject nonfinite inputs at the boundary. A nonfinite arithmetic result raises `badarith`.

Constant folding and both scalar and vector implementations must preserve rounding at each step. For example, `X * X + Y * Y` must retain separate rounding points for both multiplications and the addition. Contracting operations into a fused instruction or reordering a reduction must never change the result. A proof that depends on these rounding steps cannot treat floating-point numbers as real numbers.

### Floating-point division

Both operands of `/` and its result have the same floating-point type `T`. After resolving aliases, `T` must be one of `float()`, `f32()` or `f64()`. Ordinary `float()` and machine `f64()` remain distinct even though both use binary64 precision. Type-check both operands before constant folding, including in guards. Reject mismatched types at the operator. Division never converts an integer literal or an integer value to a float implicitly. To change a value's type, use an explicit checked conversion and handle failure before dividing.

| Expression or operand types | Result |
|---|---|
| `7.0 / 2.0` | `3.5` of type `float()` |
| `f32() / f32()` | `f32()`, rounded directly to binary32 |
| `f64() / f64()` | `f64()`, rounded directly to binary64 |
| `7 / 2`, `7 / 2.0`, `2.0 / 7`, `i32() / i32()` | Type error. Integer operands require an explicit conversion for `/` |
| `f32() / f64()`, `float() / f64()` | Type error. Both operands must have the same type |

Evaluate each operand once, left to right. Round the quotient once to the precision of `T`, using round-to-nearest with ties to even. Preserve the sign of a zero quotient. A divisor of either `0.0` or `-0.0`, or a nonfinite result, raises `badarith` in expressions and [guards](01-syntax.md#guard-evaluation) alike. A failed division must leave the native result slot untouched.

### Numeric comparisons

The two numeric arguments of `==`, `/=`, `<`, `=<`, `>` and `>=` require one comparison type. Check the declared numeric format independently of range inclusion. For example, `i32()` and `i64()` differ, as do `u64()` and `usize()` even on a 64-bit target. To compare an `i32()` with a `u64()`, explicitly convert both to `i128()`. To compare an `f32()` with an `f64()`, explicitly convert the former to `f64()`. Handle conversion failures before comparing.

A direct literal can be typed by either operand position. For `X : u8()`, `X < 255` is valid and `256 > X` fails with `E_NUMERIC_RANGE` at the literal. For `F : f32()`, `F == 1.1` uses the binary32 rounding of the decimal spelling. `F == 1` is a type error. These rules do not change the widening of ordinary integer arithmetic or Ebi's exact comparisons. See [Observable equality](02-types.md#observable-equality).

<a id="numeric-union"></a>

### Mixed numeric unions

An alternative of `i32() | f64()` carries either an integer or a binary64 value. Choosing an alternative preserves the value and its format. The same rule applies when a [generic substitution](03-generics.md#generic-consistency) or a branch join produces the union. For example, choosing between `9007199254740993` and `1.0` preserves every bit of the integer on the integer branch. The representation must distinguish integer zero, positive floating zero and negative floating zero.

Only the selected alternative contributes a value. Evaluate a matched expression once, in source order. Carry the selected alternative through local bindings, tuple fields, calls, normal exits of protected expressions and [ordered matches](02-types.md#ordered-pattern-coverage). An exceptional exit supplies no value. An inactive field cannot justify a match, trigger a conversion failure or supply the result of a projection.

`is_number/1` accepts every numeric alternative. `is_integer/1` and `is_float/1` test the active kind. After narrowing, use the remaining formats for [ordinary comparisons](#numeric-comparisons) and arithmetic. Exact tests and literal patterns follow [observable equality](02-types.md#observable-equality). In particular, the pattern `1` cannot match the floating value `1.0`. The [native encoding](11-runtime-interop.md#numeric-union-abi) adds no conversion to the language.

A decimal pattern with a single known precision rounds directly to that precision. When both floating-point precisions remain possible, the literal keeps ordinary `float()` precision for the exact match.

## Native aggregates and representations

Native values can participate alongside other values in calls, returns, pattern matching, generics, and dependent types. When no particular layout is required, the compiler may choose any equivalent representation. It must honor explicit layouts. A layout alone grants no ownership, selects neither stack nor heap placement, and makes no guarantee of zero allocation.

```erlang
-record(point, {x :: f32(), y :: f32()}).
-layout(point, native).
-type coords() :: {f32(), f32()}.
-layout(coords, native).

-spec fields(#point{}) -> coords().
fields(#point{x = X, y = Y}) -> {X, Y}.
```

If the target gives `f32` a size and alignment of 4 bytes, `point` occupies 8 bytes with fields at offsets 0 and 4. At the source level, the record is still `{point,X,Y}` and the result is still `{X,Y}`. Even after scalar replacement, matching, comparison, `tuple_size/1`, and proofs must preserve the tag, arity at each level, and nesting. A pattern may list only the fields it needs. Every field omitted during construction must have a type-compatible default.

`-layout` applies to a named declaration in the current module. Use the record name for a record and `name/arity` for a type. A zero-arity type can omit `/0`. If names conflict, specify `name/0` to select the type or rename the record. The layout binds to its declaration and survives alias expansion and structural conversion. When checked parameters or results explicitly require a native record representation, verify the actual declaration of the value. The target signature alone cannot confer that representation on a record of another type or a bare tuple. Callback boundaries must preserve these constraints too. Check callback parameters against the values the actual caller might supply. Callback results must satisfy the receiver’s requirements. When field evaluation order differs from declaration order, reordering must preserve each value’s actual origin. An expected type alone provides no evidence that a record was constructed. Ordinary structural subtyping, source record tags, and source field order remain unchanged. Pass native entry arguments according to the verified layout.

| Option | Required layout |
|---|---|
| `native` | Declaration order, natural alignment, and trailing padding, subject to the target and ABI version |
| `c` | The C struct ABI for the specified target. Verify the representation and argument passing convention of each field |
| `packed` | No gaps between fields. Use safe unaligned accesses and never create a borrow with insufficient alignment |
| `{align, 32}` | Raise the minimum alignment of a native layout. The number must be a power of two supported by the target. The stride includes padding |
| `transparent` | Exactly one field contributes storage. Use its layout and ABI while preserving the source type constraints |

Comparisons and serialization must never read uninitialized padding. The `packed` option leaves byte order unspecified. Derived encodings are also independent of physical layout. Account separately for reordering, boxing, and array representation conversions. Ownership transfer must never introduce hidden copies.

```erlang
-type option(A) :: none | {some, A}.
-layout(option/1, native).
```

Compute the tag, payload, and alignment separately for each algebraic data type instance. Scan and destroy only fields owned by the active variant. The type `option(u32())` must distinguish `none` from `{some,0}`. Using 0 to represent the empty variant requires a proof that the payload is nonzero. Without that evidence, keep an explicit tag. Validate external inputs before use. Preserve the tags specified by C layouts and protocols. Recursive objects must have finite size.

<a id="variants"></a>

### Tagged tuples and alternatives

A closed set of alternatives distinguishes a bare atom from a tuple with a literal atom in its first position. Keep the tag, arity and field types of every alternative. Resolve a particular constructor in the context of its consumer. A shared tag and arity alone cannot identify an alternative when the payload domains overlap. Honor explicit record layouts and placement requirements independently.

An ordinary tuple whose first field has a checked finite domain of atom literals can supply tagged alternatives. For example, `{K,N}` with `K` in `a | b` and `N` in `u8()` can supply `{a,u8()} | {b,u8()}`. Consider each possible literal head with its own field domains and arity. Prove coverage and declaration identity on every arm. An open atom domain, missing case or overlapping destination cannot establish this mapping. A tag never supplies a record declaration.

Records with distinct tags can join as separate alternatives. Each retains its declaration, physical field storage and checked domains. A shared positional projection requires that position in every live alternative. Select the corresponding logical field of the active record. A projection cannot confer another record's identity. Storing a record in a slot or cell still requires the declared record at that position on every reachable path.

A single known tuple such as `{ok,I}` may carry just `I` in a register. Its logical arity remains two, `element(1,{ok,I})` returns `ok`, and `is_integer({ok,I})` is false even if `I` is an integer. Preserve these observations for any tag. A control-flow join must preserve the selected value and each exported binding. Only a path that establishes the active alternative may read its fields.

The representation of `none | {ok,1..255}` may reserve zero for `none`. In `none | {ok,u8()}`, all 256 byte values are legal payloads. The implementation must distinguish 257 cases. Across boundaries, require a compatible [published representation](11-runtime-interop.md#aggregate-abi) or [private calling convention](11-runtime-interop.md#variant-abi). Preserve every logical value when changing between them.

A [native aggregate call](11-runtime-interop.md#aggregate-abi) can carry nested tuples and closed tagged alternatives. When two paths build the same constructor with different refinements, keep the checked domains on each incoming edge and join corresponding fields within that constructor. A join may share storage between paths without introducing new combinations of fields into the logical type. An exported binding has its own incoming values, independent of the value returned by its branch. Preserve any definite correlation between the tag and the fields on a subsequent match.

<a id="cell-layout"></a>

## Layout of typed heap objects

`ebi_heap:cell(T)` requires a resolved `T`. A payload is a machine integer or float, a tuple of eligible values, a record with an explicit native layout and eligible fields, a finite tagged sum with distinct constructors and eligible payloads, or a fixed-length array with a supported element representation. Apply the rule recursively after type substitution. Use the declaration's storage types for record fields. Cells use natural alignment. A layout declaration on a stored type must specify `native`. The other layout modes remain available for separate layout queries. A sum stores its constructor ordinal and the active payload. Its size accommodates the largest arm. Arrays store their elements inline at the target stride, including the case of zero elements. An array descriptor or a borrowed pointer cannot serve as its contents. Check the entire value domain of the initial value and every write without truncation. Exclude integers with no fixed bit width, GC references, closures, slices, region references, recursive objects, nested resources, and unspecialized parameters.

The type alias declaration `-type box(T) :: ebi_heap:cell(T).` is valid. A template can carry the storage constraint through nested types. Recheck every concrete instance before use. A materialized signature, operation, or layout requires a resolved instance such as `box(u32())`. When expanding nested aliases, check the payload constraints at each level. An outer alias that ignores an argument cannot make an invalid instance valid. A parameter of an exported alias supplies no evidence of a concrete layout.

A checked `-export_ebi` storage template and the private templates it statically uses can be published before any client supplies a concrete instance. Preserve their checked source, storage constraints and permission requirements. They supply no native entry or runtime operation. On import recheck those definitions. For each use, substitute its own arguments and check the concrete type, layout, permissions, cleanup and proof obligations. Ordinary native exports still require a complete entry. Reject unresolved runtime calls and escaping references.

Storage constraints follow a call through forwarding definitions and statically resolved function references. Each use must establish its own concrete instance, including all element types and length indices. A specialization for one call cannot supply missing evidence at another. Check the concrete constraints before erasure. A target must diagnose any layout that it cannot represent before publishing the batch.

Preserve the source index and its arithmetic obligations through verification. When a length expression evaluates to a closed natural number, use that number consistently in runtime signatures, nested storage types and operations. For example, after substituting `N = 2`, `array(ebi:succ(N),T)` has length 3 at every access and at the entry boundary. Check the supplied element count against that length. Keep unresolved indices symbolic and retain their existing evidence requirements.

Number the constructors from zero in declaration order. On Linux x86-64 the unsigned ordinal occupies one byte for up to 256 constructors, two bytes for up to 65536, and four bytes for larger representable counts. Place the payload at the first offset after the ordinal that satisfies the alignment of every arm. Include trailing alignment in the size of the union. A bare atom has no fields. A tagged tuple stores the fields after its head. A record arm keeps its declared field layout. Pattern matching a snapshot uses the same tags, arities, field domains and declaration identities as pattern matching the original value.

A tagged value produced by an existing status-returning function has the same storage representation as the corresponding source constructor. Distinguish the atom `ok` from the tuple `{ok,V}`. For `{error,Reason}`, store the active reason according to its declared field type. Resolve all ordinals from the storage declaration independently of the calling convention and local atom numbers.

Compute the layout from the target, declaration identity, field order, and types. Both size and alignment must be finite and realizable. For `#sample{tag :: u8(), count :: u32()}` on a target with natural alignments of 1 and 4, the fields have offsets 0 and 4. The record has alignment 4 and occupies 8 bytes. Charges include padding. Reads, writes, comparisons, and serialization observe only the tag and field values. Equal-width records remain distinct even if their layouts coincide. The physical layout in the target ABI must agree with the declaration, access descriptor, and [quota rules](10-library.md#heap).

## Contiguous arrays and views

| Type | Storage and length |
|---|---|
| `vec(N, A)` | A list of length N that retains list patterns and recursion |
| `array(N, A)` | N contiguous elements with a fixed element layout and stride |
| `slice(A)` | A view whose length is obtained at runtime |
| `slice(N, A)` | A view with a constrained length. The length field can be omitted when the length is recoverable |

Measure lengths, offsets, and counts in **elements**. Check length, capacity, stride multiplication, address offsets, and overflow. A zero-length array has no valid index. The range for `ebi_slice:sub(Data, Offset, Count)` must be known to be valid. An empty slice at the end is valid. Use `ebi_slice:checked_sub/3` for dynamic validation. A view borrows the underlying storage without copying the payload. Track its origin, interval, permissions, and lifetime. For result shapes, see [Library interfaces](10-library.md).

```erlang
-spec zeros() -> array(4, u32()).
zeros() -> ebi_array:fill(4, 0).

-spec pair() -> array(2, u32()).
pair() -> ebi_array:from_tuple({1, 2}).
```

`fill/2` evaluates the initial value once. Repeated filling requires a copyable value. The function `from_tuple/1` evaluates each item once. The expected type or fields of a common format determine the element format. Ordinary integer literals alone require an annotation when there is no type context. V1.5 can verify constant indices. Use `ebi_array:at/2` for an unknown index. V2.2 gives static access the following signature.

```erlang
-spec get(borrow(array(N, A)), fin(N)) -> A
    when A :: ebi:copy().
```

For a noncopyable element, an operation can lend a reference constrained by its origin or take ownership of the container to extract the element. Writes require an exclusive writable borrow.

### Bounded array lengths at runtime

The length in `array(N, A)` can vary between calls. A parameter such as `ebi:val(N, 0..4096)` in the same signature bounds the array length by 4096. The two parameters can occur in either order. The bound applies only to the same resolved index. An ordinary entry checks the scalar's range and its equality to the supplied length before using the input. A checked call must establish the same relationship.

Use the upper bound for capacity, stride checks and the mathematical range of every prefix sum. Iterate over the actual length. Mapping preserves this length. Filtering exposes only the retained prefix, including when no element passes. Validate the length against capacity before accessing storage. For `u8()` inputs of length at most 4096, the squares fit in `u16()` and any selection of them sums to at most 266342400.

The native implementation may reserve fixed scratch space for the bound. The current limit is 32 KiB across the local sequence temporaries of one native frame, including indexed vector storage. Inlining must preserve this limit. The bound does not authorize an unchecked variable-size stack allocation or a charge against a user reservation. Reject a materialization without a safe capacity or lifetime. Apply the [sequence evaluation rules](10-library.md#evaluation-order-for-sequence-operations) to both fused and staged execution.

### Writable byte slices

`ebi_slice:checked_sub_mut/3` selects a byte range of a writable independent buffer, an arena buffer or a writable byte slice. Establish a fresh exclusive loan on success. Each range is half open. First check the offset against the parent length, then the count against the remaining length. A valid empty view at the end permits no element access. The entire visible range must already be initialized. A subview can never expose bytes outside its parent. All ordinary `sub/3` and `checked_sub/3` operations yield read-only views.

`ebi_slice:put/3` accepts only an exclusive byte view, an integer index and a `u8()` value. Check the relative index before forming the backing position. Use the same byte storage and ownership as the source. The operation changes no other byte and allocates no new backing store. Negative or unrepresentable positions and indices at or beyond the length report `{error,bounds}`. See [permissions](05-ownership.md#exclusive-slice-loans).

### Invariance of writable locations

`borrow_mut(T)` is invariant in `T`, and `borrow_mut(slice(A))` is invariant in `A`. Types must be compatible in both directions, and layouts, strides, alignments, and lifetimes must also be compatible. A read-only borrow can be covariant when the values read satisfy the target type, the representations are compatible, and the lifetime stays within its original bounds. An exclusive borrow can be reborrowed temporarily for reading. Suspend conflicting writes during that interval. A read-only borrow cannot be upgraded. Provably disjoint intervals can be borrowed separately.

Assume the same eight-bit layout for two types. `A` permits only 0 and 1, and `B` permits 0 through 255.

| Change to the borrow | Decision |
|---|---|
| Read-only `slice(A)` used as read-only `slice(B)` | Allow if the other conditions are compatible |
| Writable `slice(A)` used as writable `slice(B)` | Reject because this would permit writing 2 |
| Writable `slice(B)` used as writable `slice(A)` | Reject because a read might produce a value outside A |
| Write a valid value through a writable view of the same type | Allow with exclusive access and a valid range. Invalidate previous facts about potentially overlapping contents. See [Path-sensitive narrowing](02-types.md) |

## Layout queries

`ebi:sizeof(T)`, `ebi:alignof(T)`, and `ebi:offsetof(T, Field)` query the physical size, alignment, and field offset, respectively, in bytes. The result must be representable as `usize()`. These compile-time queries resolve by type and include applicable padding. These queries cannot measure an ordinary value’s actual footprint, register use, or graph of references. Reject incomplete layouts, missing fields, unsupported targets, and circular layout dependencies.

For example, suppose `-type header() :: {u32(), u32(), u64()}.` has the declaration `-layout(header, native).`. The proof function’s goal `-spec header_size() -> ebi:eq(ebi:sizeof(header()), 16).` can succeed only if the physical size on the chosen target is 16 bytes. If the current ABI gives a different size, even `ebi:auto()` cannot establish that proposition. See [Proofs and erasure](09-proof-erasure.md).

Query constants must agree with the target ABI, the actual LLVM data layout, and the published descriptors. When these constants affect return values, exceptions, branches, messages, visible allocation and cleanup, or serialization, optimizations must preserve those observable outcomes. After a change of target, layout, or ABI, reverify any interfaces, specializations, and proofs that depend on the constants. See the [native entry point for `order:value/1`](11-runtime-interop.md).
