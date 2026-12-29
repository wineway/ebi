#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using Byte = std::uint8_t;
using Word = std::uint64_t;
using Table = std::array<Word, 6>;

struct Snapshot {
    Table before, after;
};

struct Tray {
    std::uint16_t left, right;
    std::uint32_t first, last;
};

static_assert(sizeof(Table) == 48 && sizeof(Snapshot) == 96 && offsetof(Snapshot, after) == 48);
static_assert(sizeof(Tray) == 12 && offsetof(Tray, first) == 4 && offsetof(Tray, last) == 8);

extern "C" {
int ebi_6_probes_step_3(Table*, const Table*, Byte, Byte);
int ebi_6_probes_borrowed_3(Table*, const Table*, Byte, Byte);
int ebi_6_probes_retain_3(Snapshot*, const Table*, Byte, Byte);
int ebi_6_probes_chain_5(Table*, const Table*, Byte, Byte, Byte, Byte);
int ebi_6_probes_snapshot_5(Snapshot*, const Table*, Byte, Byte, Byte, Byte);
int ebi_6_probes_recover_5(Table*, const Table*, Byte, Byte, Byte, Byte);
int ebi_6_probes_ordered_4(Table*, const Table*, Byte, Byte, Byte);
int ebi_5_weave_woven_2(Tray*, Byte, Byte);
int ebi_5_weave_selector_2(Tray*, Byte, Byte);
int ebi_5_weave_index_2(Tray*, Byte, Byte);
int ebi_5_weave_version_2(Tray*, Byte, Byte);
int ebi_5_weave_late_2(Tray*, Byte, Byte);
}

constexpr int full = -1, badarith = 1, badarg = 2;
static unsigned calls, failures;

// The oracle works on valid tables with unique keys. Search every occupied
// slot by key, independently of the implementation's fingerprint masks.
struct Slot {
    Byte control, key, value;
};

using Slots = std::array<Slot, 16>;

static unsigned home(Byte key) {
    return (key * 0x9e3779b97f4a7c15ULL) >> 63;
}

static int put(Slots& slots, Byte key, Byte value) {
    for (auto& slot : slots)
        if (slot.control >= 128 && slot.key == key) {
            slot.value = value;
            return 0;
        }

    // Insertion starts in the preferred group and wraps around once.
    for (unsigned i = 0; i < slots.size(); ++i) {
        auto& slot = slots[(home(key) * 8 + i) % slots.size()];
        if (slot.control < 128) {
            // The low seven bits of the multiplicative hash use 0x15.
            slot = {Byte(128 + (0x15 * key) % 128), key, value};
            return 0;
        }
    }
    return full;
}

static Table pack(const Slots& slots) {
    Table result{};
    for (unsigned i = 0; i < slots.size(); ++i) {
        const auto [control, key, value] = slots[i];
        const unsigned group = i / 8 * 3;
        const unsigned shift = i % 8 * 8;
        result[group] |= Word(control) << shift;
        result[group + 1] |= Word(key) << shift;
        result[group + 2] |= Word(value) << shift;
    }
    return result;
}

// Each native call gets a fresh output. All these layouts have no padding,
// so failure must preserve the sentinel byte for byte.
template <class T>
static void verify(const char* name, Byte a, Byte b, int status, T expected, auto invoke) {
    T result;
    std::memset(&result, 0xa5, sizeof(T));
    if (status)
        expected = result;
    const int actual = invoke(&result);
    ++calls;
    failures += status != 0;
    if (actual != status || std::memcmp(&result, &expected, sizeof(T))) {
        std::fprintf(stderr, "%s(%u,%u) status %d, expected %d\n", name, unsigned(a), unsigned(b),
                     actual, status);
        for (unsigned i = 0; i < sizeof(T); ++i) {
            auto byte = reinterpret_cast<const Byte*>(&result)[i];
            auto wanted = reinterpret_cast<const Byte*>(&expected)[i];
            if (byte != wanted)
                std::fprintf(stderr, "  byte %u returned %02x, expected %02x\n", i, unsigned(byte),
                             unsigned(wanted));
        }
        std::exit(1);
    }
}

static int probe(Slots& slots, Byte k, Byte v, Byte next, Byte value) {
    const Table before = pack(slots);
    const int first = put(slots, k, v);
    const Table current = pack(slots);
    auto second = slots;
    const int both = first ? first : put(second, next, value);
    const Table after = pack(second);

    auto check = [&](const char* name, auto entry, int status, auto expected, auto... rest) {
        Table input = before;
        verify(name, k, v, status, expected,
               [&](auto* out) { return entry(out, &input, k, v, rest...); });
        if (input != before) {
            std::fprintf(stderr, "%s(%u,%u) changed the host's input\n", name, unsigned(k),
                         unsigned(v));
            std::exit(1);
        }
    };
    check("step", ebi_6_probes_step_3, first, current);
    check("borrowed", ebi_6_probes_borrowed_3, first, current);
    check("retain", ebi_6_probes_retain_3, first, Snapshot{before, current});
    check("chain", ebi_6_probes_chain_5, both, after, next, value);
    check("snapshot", ebi_6_probes_snapshot_5, both, Snapshot{current, after}, next, value);
    // Only the second put is covered by the handler. A missing key there
    // returns the entire intermediate version, including the first write.
    check("recover", ebi_6_probes_recover_5, first, both ? current : after, next, value);
    // A missing key on a full table takes priority over the later division.
    check("ordered", ebi_6_probes_ordered_4, first ? first : badarith, current, Byte(0));
    check("ordered", ebi_6_probes_ordered_4, first, current, Byte(1));
    return first;
}

static void hostBoundary() {
    // Constant storage also catches a transient write to the argument that
    // would evade a final comparison if its original bytes were restored.
    static constexpr Table frozen{};
    Slots slots{};
    put(slots, 3, 255);
    const Table expected = pack(slots);
    verify("step", 3, 255, 0, expected,
           [](Table* out) { return ebi_6_probes_step_3(out, &frozen, 3, 255); });
    verify("borrowed", 3, 255, 0, expected,
           [](Table* out) { return ebi_6_probes_borrowed_3(out, &frozen, 3, 255); });
    verify("retain", 3, 255, 0, Snapshot{frozen, expected},
           [](Snapshot* out) { return ebi_6_probes_retain_3(out, &frozen, 3, 255); });
    verify("step", 0, 0, badarg, Table{},
           [](Table* out) { return ebi_6_probes_step_3(out, nullptr, 0, 0); });
    verify("borrowed", 0, 0, badarg, Table{},
           [](Table* out) { return ebi_6_probes_borrowed_3(out, nullptr, 0, 0); });
}

static void exercise(Byte start) {
    // Empty and deleted slots have distinct stale data, including a stale
    // copy of the key. The second key has the same seven-bit fingerprint.
    Slots initial{};
    for (unsigned i = 0; i < initial.size(); ++i)
        initial[i] = {Byte(i % 2), Byte(start + i * 23), Byte(start + 37 + i * 11)};
    for (unsigned v = 0; v < 256; ++v) {
        auto slots = initial;
        probe(slots, start, v, start ^ 128, 255 - v);
    }

    // Fill all 16 lanes with keys at the same home, forcing eight spills
    // into the other group. The second operation overwrites the new key.
    auto slots = initial;
    unsigned count = 0;
    Byte missing = start;
    for (unsigned i = 0; count < slots.size(); ++i) {
        Byte key = start + i;
        if (home(key) != home(start)) {
            missing = key;
            continue;
        }
        const Byte value = start + count * 17;
        if (probe(slots, key, value, key, 255 - value))
            std::abort();
        ++count;
    }
    // Try every key against the same full table. All 16 overwrites must
    // succeed, and the next put always fails because its key is absent.
    unsigned hits = 0;
    for (unsigned key = 0; key < 256; ++key) {
        auto copy = slots;
        hits += probe(copy, key, start ^ key, missing, start) == 0;
    }
    if (hits != 16)
        std::abort();

    // A tombstone at home cannot hide an existing key in the other group.
    // A genuinely absent key can subsequently reuse that exact lane.
    unsigned lane = home(start) * 8 + (start % 8);
    slots[lane].control = 1;
    const Byte spill = slots[lane ^ 8].key;
    if (probe(slots, spill, 255 - start, missing, start) ||
        probe(slots, missing, start, spill, 0) || slots[lane].key != missing)
        std::abort();
}

static void weave(Byte s, Byte b) {
    const Tray initial{std::uint16_t(256 + b), std::uint16_t(1024 + b), 70000u + b, 90000u + b};
    auto expected = [&](bool destination, unsigned source) {
        Tray t = initial;
        (destination ? t.right : t.left) = b ? source : 42;
        (destination ? t.first : t.last) = 80000 + b;
        return t;
    };
    const bool side = s == 1;
    const auto original = side ? initial.right : initial.left;
    const auto woven = expected(side, original);
    auto check = [&](const char* name, auto entry, Tray result, int status = 0) {
        verify(name, s, b, status, result, [&](Tray* out) { return entry(out, s, b); });
    };
    check("woven", ebi_5_weave_woven_2, woven);
    check("selector", ebi_5_weave_selector_2, expected(b == 1, original));
    check("index", ebi_5_weave_index_2, expected(side, side ? initial.left : initial.right));
    check("version", ebi_5_weave_version_2, expected(side, side ? 1025 : 257));
    check("late", ebi_5_weave_late_2, woven, !b ? badarith : !s ? badarg : 0);
}

int main() {
    hostBoundary();
    for (unsigned a = 0; a < 256; ++a) {
        exercise(a);
        for (unsigned b = 0; b < 256; ++b)
            weave(a, b);
    }
    std::printf("PASS %u calls to 12 entries, %u expected failures\n", calls, failures);
}
