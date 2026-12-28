#include "tests/ebi_runtime_test.h"

#include <cassert>
#include <cstdlib>
#include <string>

using Context = ebi_rt_context;
static std::string drops;
extern "C" {
int32_t ebi_5_paths_branch_2(uint32_t*, Context*, uint8_t, uint32_t);
int32_t ebi_5_paths_choose_2(uint32_t*, Context*, uint8_t, uint32_t);
int32_t ebi_5_paths_consume_2(uint32_t*, Context*, uint8_t, uint32_t);
int32_t ebi_5_paths_after_call_1(uint32_t*, Context*, uint32_t);
int32_t ebi_5_paths_rebuild_1(uint32_t*, Context*, uint32_t);
int32_t ebi_5_paths_direct_1(uint32_t*, Context*, uint32_t);
int32_t ebi_5_paths_deliver_1(uint32_t*, Context*, uint32_t);
int32_t ebi_5_paths_nested_1(uint32_t*, Context*, uint32_t);
int32_t ebi_5_paths_local_1(uint32_t*, Context*, uint32_t);
int32_t ebi_5_paths_throw_1(uint32_t*, Context*, uint32_t);
int32_t ebi_5_paths_sibling_1(uint32_t*, Context*, uint32_t);
int32_t __real_ebi_rt_v1_drop(Context*, ebi_rt_handle);
int32_t __wrap_ebi_rt_v1_drop(Context* ctx, ebi_rt_handle h) {
    uint64_t ordinal{};
    assert(!ebi_rt_test_storage(&ordinal, ctx, h));
    drops += '0' + ordinal;
    return __real_ebi_rt_v1_drop(ctx, h);
}
}

struct Run {
    Context* ctx{};
    explicit Run(unsigned quota = 4) {
        drops.clear();
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 4));
    }
    ~Run() { ebi_rt_v1_context_destroy(ctx); }

    void check(unsigned allocations, unsigned loads, unsigned stores, unsigned takes,
               const std::string& trace) {
        ebi_rt_stats stats{};
        ebi_rt_cell_stats cells{};
        assert(!ebi_rt_v1_stats(&stats, ctx) && !ebi_rt_v1_cell_stats(&cells, ctx));
        assert(drops == trace && stats.allocations == allocations && stats.releases == allocations);
        assert(!stats.charged_bytes && !stats.live_handles && !stats.exit_reclaims);
        assert(cells.loads == loads && cells.stores == stores && cells.takes == takes);
        assert(cells.drops == trace.size() && !cells.exit_reclaims);
        assert(stats.copied_bytes == 4 * (allocations + loads + stores + takes));
    }

    template <typename F, typename... Args>
    void call(F function, int status, uint32_t expected, Args... args) {
        uint32_t value = 99;
        assert(function(&value, ctx, args...) == status);
        assert(value == expected);
    }
};

int main(int argc, char** argv) {
    assert(argc == 4);
    int badarith = std::atoi(argv[1]), match = std::atoi(argv[2]), zero = std::atoi(argv[3]);
    for (bool choose : {true, false}) {
        Run local;
        local.call(ebi_5_paths_branch_2, 0, 82, choose, 82);
        local.check(1, 0, 0, 1, "");
        Run select(8);
        select.call(ebi_5_paths_choose_2, 0, 82, choose, 82);
        select.check(2, 0, 0, 1, choose ? "2" : "1");
        Run consume;
        consume.call(ebi_5_paths_consume_2, 0, 82, choose, 82);
        consume.check(1, !choose, 0, choose, choose ? "" : "1");
    }
    for (auto fn : {ebi_5_paths_direct_1, ebi_5_paths_deliver_1}) {
        Run attempt;
        attempt.call(fn, zero, 99, 0);
        attempt.check(1, 1, 0, 0, "1");
        attempt.call(fn, 0, 42, 82);
        attempt.check(2, 2, 1, 1, "1");
        Run shortQuota(3);
        shortQuota.call(fn, match, 99, 82);
        shortQuota.check(0, 0, 0, 0, "");
    }
    for (auto fn : {ebi_5_paths_nested_1, ebi_5_paths_local_1}) {
        Run inner;
        inner.call(fn, 0, 73, 0);
        inner.call(fn, 0, 42, 82);
        inner.check(2, 2, 1, 1, "1");
    }
    Run pending;
    pending.call(ebi_5_paths_after_call_1, badarith, 99, 0);
    pending.check(1, 1, 1, 0, "1");
    pending.call(ebi_5_paths_after_call_1, 0, 42, 82);
    pending.check(2, 2, 2, 1, "1");
    Run failure;
    failure.call(ebi_5_paths_throw_1, badarith, 99, 0);
    failure.check(1, 1, 1, 0, "1");
    Run rebuilt;
    rebuilt.call(ebi_5_paths_rebuild_1, 0, 0, 0);
    rebuilt.call(ebi_5_paths_rebuild_1, 0, 42, 82);
    rebuilt.check(2, 1, 1, 2, "");
    Run sibling(8);
    sibling.call(ebi_5_paths_sibling_1, 0, 73, 0);
    sibling.check(2, 1, 0, 1, "2");
    sibling.call(ebi_5_paths_sibling_1, 0, 22, 82);
    sibling.check(4, 3, 2, 3, "2");
}
