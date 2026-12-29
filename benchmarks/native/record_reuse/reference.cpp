#include "entries.hpp"

#include <cstddef>
#include <cstring>

// The slot-by-slot oracle belongs to the host. This code implements the
// same two-group algorithm as live.ebi, including reusable tombstones.
namespace {
struct Group {
    Word ctrl, keys, vals;
};
struct Table {
    Group a, b;
};
struct Location {
    Byte found, which;
    Word factor;
};
static_assert(sizeof(Group) == 24 && offsetof(Group, keys) == 8 && offsetof(Group, vals) == 16);
static_assert(sizeof(Table) == 48 && offsetof(Table, b) == 24 && alignof(Table) == 8);

#ifdef REUSE_NO_INLINE
#define HELPER [[gnu::noinline]]
#else
#define HELPER
#endif

constexpr Word high = 0x8080808080808080ULL;

HELPER Word hash(Byte key) {
    return key * 0x9e3779b97f4a7c15ULL;
}
HELPER Byte tag(Word h) {
    return 128 + (h & 127);
}
HELPER Word match(Word ctrl, Byte byte) {
    const Word x = ctrl ^ (byte * 0x0101010101010101ULL);
    constexpr Word low = 0x7f7f7f7f7f7f7f7fULL;
    const Word nonzero = ((x & low) + low) | x;
    return (nonzero & high) ^ high;
}
HELPER Word factor(Word mask) {
    return (mask & (Word{0} - mask)) / 128;
}
HELPER Word replace_byte(Word word, Word f, Byte byte) {
    return (word & ~(f * 255)) | (f * byte);
}
HELPER Group group(const Table& table, bool second) {
    return second ? table.b : table.a;
}
HELPER void replace_group(Table& table, bool second, const Group& next, bool found) {
    auto& dest = second ? table.b : table.a;
    if (!found) {
        dest.ctrl = next.ctrl;
        dest.keys = next.keys;
    }
    dest.vals = next.vals;
}
HELPER Word hits(const Group& g, Byte fingerprint, Byte key) {
    const Word candidates = match(g.ctrl, fingerprint);
    return candidates ? candidates & match(g.keys, key) : 0;
}
HELPER Word vacant(const Group& g) {
    return (g.ctrl & high) ^ high;
}
HELPER Byte bit(bool flag) {
    return flag ? 1 : 0;
}
HELPER Location locate(const Table& table, Byte key, Word h) {
    const bool home = h >> 63;
    const Byte fingerprint = tag(h);
    const Group g = group(table, home);
    const Word hit = hits(g, fingerprint, key);
    const Word empty = match(g.ctrl, 0);
    const Word free = vacant(g);
    if (hit)
        return {1, bit(home), factor(hit)};
    if (empty)
        return {0, bit(home), factor(free)};
    const Group other = group(table, !home);
    if (const Word hit2 = hits(other, fingerprint, key))
        return {1, bit(!home), factor(hit2)};
    if (free)
        return {0, bit(home), factor(free)};
    return {0, bit(!home), factor(vacant(other))};
}
HELPER int put(Table& table, Byte key, Byte value) {
    const Word h = hash(key);
    const auto [found, which, f] = locate(table, key, h);
    if (!found && !f)
        return -1;
    Group next = group(table, which);
    next.vals = replace_byte(next.vals, f, value);
    if (!found) {
        next.ctrl = replace_byte(next.ctrl, f, tag(h));
        next.keys = replace_byte(next.keys, f, key);
    }
    replace_group(table, which, next, found);
    return 0;
}

HELPER int remember(Word* out, Byte count, const Word* table, Word keys, Word values) {
    Table current;
    std::memcpy(&current, table, sizeof(current));
    Table before = current;
    for (; count; --count, keys >>= 8, values >>= 8) {
        before = current;
        if (put(current, Byte(keys), Byte(values)))
            return -1;
    }
    std::memcpy(out, &before, sizeof(before));
    std::memcpy(out + 6, &current, sizeof(current));
    return 0;
}
} // namespace

extern "C" int ebi_5_reuse_batch_4(Word* out, Byte count, const Word* table, Word keys,
                                   Word values) {
    if (!out || !table)
        return 2;
    Table current;
    std::memcpy(&current, table, sizeof(current));
    for (; count; --count, keys >>= 8, values >>= 8)
        if (put(current, Byte(keys), Byte(values)))
            return -1;
    std::memcpy(out, &current, sizeof(current));
    return 0;
}

extern "C" int ebi_5_reuse_previous_4(Word* out, Byte count, const Word* table, Word keys,
                                      Word values) {
    if (!out || !table)
        return 2;
    return remember(out, count, table, keys, values);
}
