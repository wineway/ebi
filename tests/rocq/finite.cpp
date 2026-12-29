#include "ebi_runtime.h"

#include <cassert>
#include <initializer_list>

extern "C" int ebi_6_finite_round_1(uint32_t*, ebi_rt_context*, uint32_t);

int main() {
    ebi_rt_context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 40, 40));
    for (auto input : {0u, 17u, UINT32_MAX}) {
        uint32_t output = ~input;
        assert(!ebi_6_finite_round_1(&output, ctx, input));
        assert(output == input);
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        assert(!stats.charged_bytes && !stats.live_handles && !stats.active_bytes);
        assert(stats.allocations == stats.releases);
    }
    ebi_rt_v1_context_destroy(ctx);
}
