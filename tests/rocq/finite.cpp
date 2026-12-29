#include "ebi_runtime.h"

#include <cassert>
#include <initializer_list>

struct Item {
    uint8_t tag;
    uint32_t payload;
};

extern "C" int ebi_6_finite_round_1(uint32_t*, ebi_rt_context*, uint32_t);
extern "C" int ebi_6_finite_choose_3(Item*, ebi_rt_context*, uint8_t, const Item*, const Item*);
extern "C" int ebi_6_finite_inspect_1(uint64_t*, ebi_rt_context*, const Item*);
extern "C" int ebi_6_finite_paint_1(uint8_t*, ebi_rt_context*, const uint8_t*);

int main() {
    ebi_rt_context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 40, 40));
    for (auto input : {0u, 17u, UINT32_MAX}) {
        uint32_t output = ~input;
        assert(!ebi_6_finite_round_1(&output, ctx, input));
        assert(output == input);
        Item absent{0, 999}, present{1, input}, selected{};
        for (bool flag : {false, true}) {
            assert(!ebi_6_finite_choose_3(&selected, ctx, flag, &present, &absent));
            assert(selected.tag == flag && selected.payload == (flag ? input : 0));
            uint64_t loaded = 99;
            assert(!ebi_6_finite_inspect_1(&loaded, ctx, &selected));
            assert(loaded == (flag ? input : UINT64_C(4294967296)));
        }
        Item invalid{2, 0};
        selected = present;
        assert(ebi_6_finite_choose_3(&selected, ctx, 1, &present, &invalid) == 2);
        assert(selected.tag == present.tag && selected.payload == input);
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        assert(!stats.charged_bytes && !stats.live_handles && !stats.active_bytes);
        assert(stats.allocations == stats.releases);
    }
    for (uint8_t tag = 0; tag < 4; ++tag) {
        uint8_t result = 99;
        assert(ebi_6_finite_paint_1(&result, ctx, &tag) == (tag < 3 ? 0 : 2));
        assert(result == (tag < 3 ? tag : 99));
    }
    ebi_rt_v1_context_destroy(ctx);
}
