#include "table_oracle.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>
#include <type_traits>

using table_oracle::Byte;
using table_oracle::Table;
using table_oracle::Word;
using Count = std::uint32_t;

struct Tray {
    std::uint16_t first;
    Count middle;
    std::uint16_t last;
    bool operator==(const Tray&) const = default;
};

struct Panel {
    std::uint16_t low, high;
    Count upper, lower;
    bool operator==(const Panel&) const = default;
};

struct Pair {
    Table previous, latest;
    bool operator==(const Pair&) const = default;
};

static_assert(sizeof(Tray) == 12 && offsetof(Tray, middle) == 4 && offsetof(Tray, last) == 8);
static_assert(sizeof(Panel) == 12 && offsetof(Panel, high) == 2 && offsetof(Panel, upper) == 4 &&
              offsetof(Panel, lower) == 8);
static_assert(sizeof(Table) == 48 && sizeof(Pair) == 96 && offsetof(Pair, latest) == 48);

extern "C" {
int ebi_5_turns_advance_2(Tray*, Count, const Tray*);
int ebi_5_turns_exchange_3(Tray*, Count, const Tray*, const Tray*);
int ebi_5_turns_ring_4(Tray*, Count, const Tray*, const Tray*, const Tray*);
int ebi_5_turns_paths_3(Tray*, Count, const Tray*, const Tray*);
int ebi_5_turns_earlier_3(Tray*, Count, Count, const Tray*);
int ebi_5_turns_later_3(Tray*, Count, const Tray*, Count);
int ebi_5_turns_shared_3(Tray*, Count, const Tray*, const Tray*);
int ebi_5_turns_joined_3(Tray*, Count, const Tray*, const Tray*);
int ebi_5_turns_duplicate_2(Tray*, Count, const Tray*);
int ebi_5_turns_pause_3(Tray*, Count, const Tray*, Byte);
int ebi_5_turns_checked_4(Tray*, Count, const Tray*, Count, Count);
int ebi_5_turns_rescued_4(Tray*, Count, const Tray*, Count, Count);
int ebi_5_turns_pending_2(Tray*, Count, const Tray*);
int ebi_4_zero_other_3(Tray*, Count, const Tray*, const Tray*);
int ebi_4_zero_checked_3(Tray*, Count, const Tray*, Count);
int ebi_4_zero_cleanup_4(Tray*, Count, const Tray*, Count, Count);
int ebi_6_meters_act_3(Panel*, Count, const Panel*, Byte);
int ebi_7_batches_batch_4(Table*, Byte, const Table*, Word, Word);
int ebi_7_batches_previous_4(Pair*, Byte, const Table*, Word, Word);
int ebi_7_batches_alternate_5(Table*, Byte, const Table*, const Table*, Word, Word);
int ebi_7_batches_caught_4(Table*, Byte, const Table*, Word, Word);
}

constexpr int badarith = 1, badarg = 2;
static unsigned calls, failures;

template <class T>
static auto saved(T x) {
    if constexpr (std::is_pointer_v<T>)
        return x ? *x : std::remove_pointer_t<T>{};
    else
        return x;
}

// On success compare logical values only. On failure preserve the entire
// undelivered result, including padding. Recheck every read-only input.
template <class T, class... Args>
static void check(const char* name, auto entry, int status, T expected, Count n, Args... args) {
    const auto before = std::tuple{saved(args)...};
    T actual;
    std::memset(&actual, 0xa5, sizeof(T));
    unsigned char sentinel[sizeof(T)];
    std::memcpy(sentinel, &actual, sizeof(T));
    int result = entry(&actual, n, args...);
    ++calls;
    failures += status != 0;
    const bool changed = before != std::tuple{saved(args)...};
    const bool wrong = status ? std::memcmp(sentinel, &actual, sizeof(T)) != 0 : actual != expected;
    if (result != status || changed || wrong) {
        std::fprintf(stderr,
                     "%s call %u with count %u returned %d, expected %d, input changed %d, wrong "
                     "output %d\n",
                     name, calls, n, result, status, changed, wrong);
        std::exit(1);
    }
}

static void noResult(const char* name, auto entry, auto... args) {
    int result = entry(nullptr, 0, args...);
    ++calls;
    ++failures;
    if (result != badarg) {
        std::fprintf(stderr, "%s with null result returned %d, expected badarg\n", name, result);
        std::exit(1);
    }
}

static Tray step(Tray t, Count n) {
    t.middle = 33u * t.middle + n;
    return t;
}

static void turns(Count n, const Tray* a, const Tray* b, const Tray* c, Count f, Count d) {
    // Index a ring of independent copies, including when the host passes
    // one address more than once. Never perform sequential assignments to
    // simulate the simultaneous parameter permutation.
    Tray two[]{*a, *b}, three[]{*a, *b, *c}, paths[]{*a, *b};
    unsigned side = 0;
    Tray current = *a, old = *b, paused = *a, recovered = *a;
    Tray left = *a, right = *b;
    int firstError = 0;
    for (Count i = 0; i < n; ++i) {
        Count k = n - i;
        old = current;
        current = step(current, k);
        two[i % 2] = step(two[i % 2], k);
        three[i % 3] = step(three[i % 3], k);
        paths[side] = step(paths[side], k);
        if (k % 2 == 0)
            side ^= 1;

        Tray selected = k % 2 ? right : left;
        left = right;
        right = step(selected, k);
        if (i || n % 2)
            paused = step(paused, k);
        paused = step(paused, k);

        if (k != f && k != d)
            recovered = step(recovered, k);
        else if (!firstError)
            firstError = k == f ? badarg : badarith;
    }
    constexpr Count initial = 0xd00dcafe;
    const Tray savedField{a->first, n ? old.middle : initial, a->last};
    check("advance", ebi_5_turns_advance_2, 0, current, n, a);
    check("exchange", ebi_5_turns_exchange_3, 0, two[n % 2], n, a, b);
    check("other", ebi_4_zero_other_3, 0, two[(n + 1) % 2], n, a, b);
    check("zero_checked", ebi_4_zero_checked_3, d ? 0 : badarith, current, n, a, d);
    check("cleanup", ebi_4_zero_cleanup_4, !f ? badarg : !d ? badarith : 0, current, n, a, f, d);
    check("ring", ebi_5_turns_ring_4, 0, three[n % 3], n, a, b, c);
    check("paths", ebi_5_turns_paths_3, 0, paths[side], n, a, b);
    check("earlier", ebi_5_turns_earlier_3, 0, savedField, n, initial, a);
    check("later", ebi_5_turns_later_3, 0, savedField, n, a, initial);
    check("shared", ebi_5_turns_shared_3, 0, old, n, a, b);
    check("joined", ebi_5_turns_joined_3, 0, left, n, a, b);
    check("duplicate", ebi_5_turns_duplicate_2, 0, current, n, a);
    check("pause", ebi_5_turns_pause_3, 0, paused, n, a, Byte(n % 2));
    check("checked", ebi_5_turns_checked_4, firstError, current, n, a, f, d);
    check("rescued", ebi_5_turns_rescued_4, 0, recovered, n, a, f, d);
    check("pending", ebi_5_turns_pending_2, 0, *a, n, a);
}

static void meters(Count n, const Panel* input, Byte selector) {
    Panel expected = *input;
    for (Count i = 0; i < n; ++i) {
        // Index the destination directly by the initial channel and turn.
        const bool top = (selector + i) % 2;
        const auto phase = std::uint16_t(expected.low + expected.high + (n - i));
        const Word sum = Word{3} * expected.upper + expected.lower;
        (top ? expected.upper : expected.lower) = Count(sum / 4 + phase);
        if (phase % 2 == 0)
            (top ? expected.high : expected.low) = phase;
    }
    check("act", ebi_6_meters_act_3, 0, expected, n, input, selector);
}

static void batches(Byte n, const Table* a, const Table* b, Word keys, Word values) {
    // A full miss aborts batch and previous. Only caught can carry the old
    // table to the following iteration and overwrite a later match.
    Table current = *a, previous = *a, alternating[]{*a, *b};
    int status = 0, alternate = 0;
    Word k = keys, v = values;
    for (unsigned i = 0; i < n; ++i) {
        previous = current;
        int result = table_oracle::put(current, Byte(k), Byte(v));
        if (!status)
            status = result;
        if (!alternate)
            alternate = table_oracle::put(alternating[i % 2], Byte(k), Byte(v));
        k >>= 8;
        v >>= 8;
    }
    check("batch", ebi_7_batches_batch_4, status, current, n, a, keys, values);
    check("previous", ebi_7_batches_previous_4, status, Pair{previous, current}, n, a, keys,
          values);
    check("caught", ebi_7_batches_caught_4, 0, current, n, a, keys, values);
    check("alternate", ebi_7_batches_alternate_5, alternate, alternating[n % 2], n, a, b, keys,
          values);
}

static void tables(Byte key) {
    using namespace table_oracle;
    // Stale keys and values in vacant lanes must survive unrelated writes.
    Table empty{0x0100010001000100, 0x0123456789abcdef, 0xfedcba9876543210,
                0x0001000100010001, 0x1122334455667788, 0x8899aabbccddeeff};
    Table full = empty;
    Byte members[16];
    Byte absent = key;
    for (unsigned i = 0, used = 0; used < 16; ++i) {
        Byte next = key + i;
        if (home(next) != home(key)) {
            absent = next;
            continue;
        }
        members[used++] = next;
        if (put(full, next, next ^ 0x5a))
            std::abort();
    }
    Table deleted = full;
    set(deleted[3 * home(key)], key % 8, 1);

    // The first key is a cross-group hit even after a tombstone at home.
    // In the empty table, exercise two keys with the same fingerprint.
    Word hits = 0, twins = 0;
    for (unsigned i = 0; i < 8; ++i) {
        set(hits, i, members[8 + i]);
        set(twins, i, key ^ (i % 2 ? 128 : 0));
    }
    const Word values = 0x1020304050607080ULL + key * 0x0101010101010101ULL;
    Word insert = hits;
    set(insert, 1, absent);
    for (unsigned n = 0; n <= 8; ++n) {
        batches(n, &empty, &empty, twins, values);
        batches(n, &full, &full, hits, values);
        batches(n, &deleted, &empty, insert, values);
    }

    // Force failure at each position, including after seven successful hits.
    // The recovery case must continue from exactly the pre-failure table.
    for (unsigned i = 0; i < 8; ++i) {
        Word stream = hits;
        set(stream, i, absent);
        batches(8, &full, &deleted, stream, values);
    }
    // Once the packed inputs are exhausted, every later key and value is 0.
    batches(255, &empty, &full, twins, values);
}

int main() {
    static constexpr Tray a{1, 0xfffffffe, 65535}, b{2, 0x12345678, 42}, c{3, 17, 55};
    Tray copy = a;
    for (Count n = 0; n <= 16; ++n) {
        for (Count f = 0; f <= 17; ++f) {
            for (Count d = 0; d <= 17; ++d)
                turns(n, &a, &b, &c, f, d);
        }
        turns(n, &a, &a, &a, 0, n);
        turns(n, &copy, &a, &b, n, 0);
        turns(n, &a, &b, &b, 0, 0);
        turns(n, &c, &b, &c, n, n);
    }
    for (Count n : {255u, 256u, 65535u, 65536u, 100001u})
        turns(n, &b, &c, &a, n / 2, 1);

    // Exercise the full u32 initial bound, with failure on the first or
    // second iteration. An earlier badarg wins a simultaneous badarith.
    check("checked", ebi_5_turns_checked_4, badarg, a, UINT32_MAX, &a, UINT32_MAX, UINT32_MAX);
    check("checked", ebi_5_turns_checked_4, badarith, a, UINT32_MAX, &a, 0u, UINT32_MAX - 1);
    // Check immutable shared inputs and validation before any loop-carried
    // field can be loaded, including a zero-iteration entry.
    static constexpr Table frozen{};
    batches(8, &frozen, &frozen, 0x0380038003800380, 0x123456789abcdef0);
    check("advance", ebi_5_turns_advance_2, badarg, a, 0, nullptr);
    check("exchange", ebi_5_turns_exchange_3, badarg, a, 1, &a, nullptr);
    check("exchange", ebi_5_turns_exchange_3, badarg, a, 0, &a, nullptr);
    check("ring", ebi_5_turns_ring_4, badarg, a, 0, &a, nullptr, &c);
    check("ring", ebi_5_turns_ring_4, badarg, a, 0, &a, &b, nullptr);
    check("other", ebi_4_zero_other_3, badarg, b, 0, nullptr, &b);
    check("other", ebi_4_zero_other_3, badarg, b, 0, &a, nullptr);
    check("zero_checked", ebi_4_zero_checked_3, badarg, a, 0, nullptr, 0);
    check("cleanup", ebi_4_zero_cleanup_4, badarg, a, 0, nullptr, 1, 0);
    check("batch", ebi_7_batches_batch_4, badarg, frozen, 2, nullptr, 0, 0);
    check("alternate", ebi_7_batches_alternate_5, badarg, frozen, 0, &frozen, nullptr, 0, 0);
    // Even the zero-count path requires writable result storage. Reject a
    // missing result before the checked division could report badarith.
    noResult("other", ebi_4_zero_other_3, &a, &b);
    noResult("zero_checked", ebi_4_zero_checked_3, &a, 0);
    noResult("batch", ebi_7_batches_batch_4, &frozen, 0, 0);
    static constexpr Panel edge{65535, 65534, UINT32_MAX, UINT32_MAX - 1}, split{1, 3, 17, 90007};
    check("act", ebi_6_meters_act_3, badarg, edge, 0, nullptr, 0);
    for (unsigned k = 0; k < 256; ++k) {
        for (Count n : {0u, 1u, 2u, 3u, 8u, 31u, 257u}) {
            meters(n, &edge, Byte(k));
            meters(n, &split, Byte(k));
        }
        tables(k);
    }
    std::printf("PASS %u calls to 21 entries, %u expected failures\n", calls, failures);
}
