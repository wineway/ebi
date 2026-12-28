#include "ebi_runtime.h"

#include <cassert>
#include <cstdint>
#include <cstdlib>

extern "C" int32_t ebi_6_client_compute_2(__int128*, ebi_rt_context*, int32_t, int32_t);
extern "C" int32_t ebi_6_client_send_out_1(ebi_rt_binary*, ebi_rt_context*, int32_t);

int main(int argc, char** argv) {
    assert(argc == 4);
    const auto badarith = std::atoi(argv[1]);
    const auto match = std::atoi(argv[2]);
    const auto stopped = std::atoi(argv[3]);
    ebi_rt_context* ctx = nullptr;
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 1));
    const int32_t values[] = {INT32_MIN, -257, -7, -1, 0, 1, 3, 255, INT32_MAX};
    for (auto x : values) {
        for (auto y : values) {
            __int128 slot[] = {10, 11, 12};
            auto status = ebi_6_client_compute_2(&slot[1], ctx, x, y);
            assert(status == (y ? 0 : badarith));
            assert(slot[1] == (y ? static_cast<__int128>(x) / y : 11));
            assert(slot[0] == 10 && slot[2] == 12);
        }
    }
    ebi_rt_v1_context_destroy(ctx);

    // Both owners must be released if the checked callee throws. A quota
    // failure instead drops only the arguments allocated before that point.
    for (unsigned quota = 0; quota <= 2; ++quota) {
        for (auto n : values) {
            ctx = nullptr;
            assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 1));
            const uint8_t guard = 23;
            ebi_rt_binary result{&guard, 77};
            auto status = ebi_6_client_send_out_1(&result, ctx, n);
            const bool success = quota == 2 && n != 0;
            assert(status == (quota < 2 ? match : n == 0 ? stopped : 0));
            ebi_rt_stats stats{};
            assert(!ebi_rt_v1_stats(&stats, ctx));
            assert(!stats.charged_bytes && !stats.live_handles && !stats.active_blocks &&
                   !stats.active_bytes && !stats.explicit_frees && !stats.exit_reclaims);
            assert(stats.allocations == quota && stats.releases == quota);
            assert(stats.freezes == success && stats.snapshots == success);
            assert(stats.implicit_drops == quota - success);
            assert(stats.copied_bytes == (quota == 2 ? 2 + success : 0));
            ebi_rt_v1_context_destroy(ctx);
            if (success) {
                assert(result.size == 1 && result.data[0] == 90);
                ebi_rt_v1_release_binary(&result);
                assert(!result.data && !result.size);
            } else {
                assert(result.data == &guard && result.size == 77);
            }
        }
    }
}
