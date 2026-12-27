#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <limits>

namespace {
using Int = __int128;
std::array<Int, 4> values;
unsigned next, failAt;
uint32_t failure;

void scenario(Int input, unsigned fail = 0, uint32_t reason = 1) {
    values = {input, 10, 20, 30};
    next = 0;
    failAt = fail;
    failure = reason;
}

extern "C" uint32_t ENTRY(uint32_t*);
#ifdef FEED
extern "C" uint32_t ebi_4_feed_both_0(uint32_t*);
#endif
} // namespace

extern "C" uint32_t ebi_host_integer_v1_3_ext_pos_0(Int* out) {
    assert(next < values.size() && out && uintptr_t(out) % alignof(Int) == 0);
    if (++next == failAt)
        return failure; // No write on failure.
    *out = values[next - 1];
    return 0;
}

int main() {
    for (Int index : {Int(0), Int(1), Int(2), Int(3), Int(-1), Int(1) << 80,
                      std::numeric_limits<Int>::min(), std::numeric_limits<Int>::max()}) {
        scenario(index);
        uint32_t out = 0;
        assert(ENTRY(&out) == 0);
#ifdef PROJECT
        bool valid = index >= 0 && index < 3;
        assert(next == (valid ? 4 : 1));
        assert(out == (valid ? 100 * (index + 1) : 500));
#else
        assert(next == 1 && out == (index == 0 ? OK : BAD_INDEX));
#endif
    }

    for (unsigned reason : {1u, 10u, 13u, 16u, UINT32_MAX}) {
        // Failures do not write the caller's slot. A selected element
        // cannot bypass evaluation of the rest of the list.
        for (unsigned site = 1; site <= SITES; ++site) {
            scenario(0, site, reason);
            uint32_t out = 0xface;
            assert(ENTRY(&out) == ABI_MISMATCH && next == site && out == 0xface);
        }
    }

#ifdef FEED
    for (unsigned stop : {0u, 1u, 2u}) {
        scenario(-1, stop);
        uint32_t out = 0xface;
        auto status = ebi_4_feed_both_0(&out);
        if (stop)
            assert(status == ABI_MISMATCH && next == stop && out == 0xface);
        else
            assert(status == 0 && next == 2 && out == CORRECT);
    }
#endif

    scenario(0);
    assert(ENTRY(nullptr) == BADARG && next == 0);
    std::puts("ok");
}
