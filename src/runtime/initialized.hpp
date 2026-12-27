#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>

namespace ebi::runtime {
// One bit per byte, relative to a single live buffer, including each child
// of an arena. Reserve the metadata before publishing the handle so a write
// never needs to allocate after it has started to modify the payload.
class InitializedBytes {
    const uint64_t length;
    uint64_t missing;
    std::unique_ptr<uint64_t[], decltype(&std::free)> bits;

    // The caller has already established offset <= length and n <= length - offset.
    template <class F>
    static bool visit(uint64_t offset, uint64_t n, F action) {
        while (n) {
            const auto bit = offset % 64;
            const auto count = std::min(n, 64 - bit);
            const auto mask = (UINT64_MAX >> (64 - count)) << bit;
            if (!action(offset / 64, mask))
                return false;
            offset += count;
            n -= count;
        }
        return true;
    }

public:
    explicit InitializedBytes(uint64_t size)
        : length(size), missing(size),
          bits(static_cast<uint64_t*>(std::calloc(size / 64 + (size % 64 != 0), sizeof(uint64_t))),
               &std::free) {
        if (!bits)
            throw std::bad_alloc();
    }

    bool covers(uint64_t offset, uint64_t n) const {
        if (!missing)
            return true;
        // In particular the whole-buffer check for freeze is constant time.
        if (n > length - missing)
            return false;
        return visit(offset, n, [&](auto word, auto mask) { return (bits[word] & mask) == mask; });
    }

    void commit(uint64_t offset, uint64_t n) {
        if (!missing)
            return;
        if (n == length)
            missing = 0;
        else
            visit(offset, n, [&](auto word, auto mask) {
                missing -= std::popcount(mask & ~bits[word]);
                bits[word] |= mask;
                return true;
            });
        if (!missing)
            bits.reset();
    }
};
} // namespace ebi::runtime
