#include "tests/ebi_runtime_test.h"

#include <cassert>
#include <cstdlib>
#include <string>

using Context = ebi_rt_context;
static std::string drops;

extern "C" {
int32_t ebi_4_flow_chain_1(uint32_t*, Context*, uint32_t);
int32_t ebi_4_flow_nested_1(uint32_t*, Context*, uint32_t);
int32_t ebi_4_flow_adjacent_1(uint32_t*, Context*, uint32_t);
int32_t ebi_4_flow_pair_1(uint32_t*, Context*, uint32_t);
int32_t ebi_4_flow_swapped_1(uint32_t*, Context*, uint32_t);
int32_t __real_ebi_rt_v1_drop(Context*, ebi_rt_handle);
int32_t __wrap_ebi_rt_v1_drop(Context* ctx, ebi_rt_handle handle) {
    uint64_t ordinal{};
    assert(!ebi_rt_test_storage(&ordinal, ctx, handle));
    drops += '0' + ordinal;
    return __real_ebi_rt_v1_drop(ctx, handle);
}
}

int main(int argc, char** argv) {
    assert(argc == 2);
    auto run = [](auto function, uint32_t n, int status, uint32_t expected, unsigned allocations,
                  unsigned loads, unsigned stores, unsigned takes, const std::string& trace) {
        Context* ctx{};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 4 * allocations, 4));
        drops.clear();
        uint32_t result = 99;
        assert(function(&result, ctx, n) == status && result == expected);
        assert(drops == trace);
        ebi_rt_stats stats{};
        ebi_rt_cell_stats cells{};
        assert(!ebi_rt_v1_stats(&stats, ctx) && !ebi_rt_v1_cell_stats(&cells, ctx));
        assert(stats.allocations == allocations && stats.releases == allocations);
        assert(!stats.charged_bytes && !stats.live_handles && !stats.exit_reclaims);
        assert(cells.loads == loads && cells.stores == stores && cells.takes == takes);
        assert(cells.drops == trace.size() && !cells.frees && !cells.exit_reclaims);
        assert(stats.copied_bytes == 4 * (allocations + loads + stores + takes));
        ebi_rt_v1_context_destroy(ctx);
    };
    const auto badarith = std::atoi(argv[1]);
    run(ebi_4_flow_chain_1, 82, 0, 19, 1, 3, 2, 1, "");
    run(ebi_4_flow_chain_1, 0, badarith, 99, 1, 2, 1, 0, "1");
    run(ebi_4_flow_nested_1, 82, 0, 42, 1, 2, 1, 1, "");
    run(ebi_4_flow_adjacent_1, 82, 0, 42, 2, 2, 2, 2, "");
    run(ebi_4_flow_adjacent_1, UINT32_MAX, 0, 2147483648u, 2, 2, 2, 2, "");
    for (auto pair : {ebi_4_flow_pair_1, ebi_4_flow_swapped_1}) {
        run(pair, 82, 0, 42, 2, 1, 1, 2, "");
        // The updated field was delivered last in either allocation order.
        run(pair, 0, badarith, 99, 2, 1, 1, 0, pair == ebi_4_flow_pair_1 ? "12" : "21");
    }
}
