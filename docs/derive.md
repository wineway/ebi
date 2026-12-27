# Built-in derivation for maps and the EBI/1 format

```erlang
-module(users).
-type user() :: #{id := integer(), name := binary()}.
-derive(user, [encode, decode, compare]).
-export([encode_user/1, decode_user/1, compare_user/2]).
```

Save the module above as `users.ebi`. Run `ebi check users.ebi --dump-core --dump-runtime` to find three entries, including `derived encode for user/0 format EBI/1`, and check the field order and error branches.

The `-derive` attribute can list one or more operations. The compiler builds function signatures from a local type with no parameters, checks exports and fields, and looks for name conflicts. It then generates ordinary Core and runs the same type checker on it. The functions are private by default. You can export them with `-export` or `-export_ebi`. The table describes the generated functions. LLVM currently lacks a native ABI for this combination of map and result types, so `build` reports `E_LLVM_UNSUPPORTED`.

| Function | Result |
|---|---|
| `encode_user/1` | Returns `{ok, Binary}` on success or `{error, extra_field}` if the map contains an undeclared field. |
| `decode_user/1` | Returns `{ok, User}` on success, `{error, bad_format}` for a structural error, or `{error, bad_value}` for invalid field data. |
| `compare_user/2` | Compares fields in declaration order, first `id` and then `name`. Returns `lt`, `eq`, or `gt`. |

Derivation currently supports named, required map fields with atom keys. Field types can be integers, integer ranges, binaries, finite sets of atoms, or aliases of those types. The compiler diagnoses dynamic atoms, floating-point values, unrestricted `term()`, optional fields, duplicate keys, nested containers, and resource fields at compile time. Functions declared with `-export` must still meet the [external entry point requirements](../spec/11-runtime-interop.md).

## Wire format

Multibyte lengths and counts are unsigned big-endian integers. A packet starts with the ASCII bytes `EBI`, the version byte `01`, and a two-byte field count. The fields follow in declaration order.

| Field component | Size | Meaning |
|---|---|---|
| Key length | 2 bytes | Byte count of the UTF-8 key name |
| Key name | As given by the key length | Must match the declared name exactly |
| Type tag | 1 byte | `01` for an integer, `02` for a binary, `03` for an atom from a finite set |
| Data length | 8 bytes | Byte count of the data that follows |
| Data | As given by the data length | Decimal ASCII for integers, all original bytes for binaries, and the UTF-8 name for atoms |

Integers use the representation produced by `integer_to_binary/1`. Negative values and arbitrary precision are allowed. Leading zeros, a plus sign, and negative zero are invalid. The decoder accepts only atoms listed in the original type and never creates atoms from input. Field names, order, count, tags, and lengths must all match. The decoder rejects trailing bytes and truncated packets.

## Fixed test vector

The complete encoding of `#{id => 42, name => <<"Ebi">>}` occupies 39 bytes.

```text
45 42 49 01 00 02
00 02 69 64 01 00 00 00 00 00 00 00 02 34 32
00 04 6e 61 6d 65 02 00 00 00 00 00 00 00 03 45 62 69
```

Use this vector to check the encoding field by field. The header takes the first 6 bytes, the `id` field takes 15 bytes, and the `name` field takes 18 bytes. The [derivation tests](../tests/derive.py) check the header, field order, lengths, and error branches in Core. They also verify that a rejected native build publishes no object file.
