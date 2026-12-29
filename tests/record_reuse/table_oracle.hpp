#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>

// Direct slot model for valid tables with unique keys. Use the same native
// six-word layout as live.ebi without its group masks or probe algorithm.
namespace table_oracle {
using Byte = std::uint8_t;
using Word = std::uint64_t;
using Table = std::array<Word, 6>;

inline unsigned home(Byte key) {
    return (key * 0x9e3779b97f4a7c15ULL) >> 63;
}

inline Byte tag(Byte key) {
    return 128 + (key * 0x15u) % 128;
}

inline Byte lane(Word word, unsigned index) {
    return Byte(word >> (8 * index));
}

inline void set(Word& word, unsigned index, Byte value) {
    const unsigned shift = 8 * index;
    word = (word & ~(Word{255} << shift)) | (Word{value} << shift);
}

inline int put(Table& t, Byte key, Byte value) {
    // A tombstone cannot hide a duplicate. Check all occupied lanes by
    // their actual keys, even when another key has the same fingerprint.
    for (unsigned g : {0u, 3u}) {
        for (unsigned i = 0; i < 8; ++i) {
            if (lane(t[g], i) >= 128 && lane(t[g + 1], i) == key) {
                set(t[g + 2], i, value);
                return 0;
            }
        }
    }

    const unsigned first = 3 * home(key);
    for (unsigned g : {first, 3 - first}) {
        for (unsigned i = 0; i < 8; ++i) {
            if (lane(t[g], i) < 128) {
                set(t[g], i, tag(key));
                set(t[g + 1], i, key);
                set(t[g + 2], i, value);
                return 0;
            }
        }
    }
    return -1;
}
} // namespace table_oracle
