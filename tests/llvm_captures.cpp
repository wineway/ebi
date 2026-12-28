#include "tests/ebi_runtime_test.h"

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <string>

using Context = ebi_rt_context;
using Word = uint32_t;
using Entry = int32_t(Word*, Context*, Word);

namespace {
std::string drops;
}

extern "C" {
Entry ebi_8_captures_reader_1, ebi_8_captures_writer_1, ebi_8_captures_keep_take_1,
    ebi_8_captures_borrowed_1, ebi_8_captures_unused_1, ebi_8_captures_ignored_1,
    ebi_8_captures_deferred_1, ebi_8_captures_unwind_1, ebi_8_captures_nested_1,
    ebi_8_captures_chain_1, ebi_8_captures_delayed_run_1, ebi_8_captures_fields_1,
    ebi_8_captures_temporary_1, ebi_8_captures_before_entry_1, ebi_8_captures_make_late_1;
int32_t ebi_8_captures_mixed_2(Word*, Context*, uint8_t, Word);
int32_t ebi_8_captures_conditional_2(Word*, Context*, uint8_t, Word);

int32_t __real_ebi_rt_v1_drop(Context*, ebi_rt_handle);
int32_t __wrap_ebi_rt_v1_drop(Context* ctx, ebi_rt_handle h) {
    uint64_t ordinal{};
    assert(!ebi_rt_test_storage(&ordinal, ctx, h));
    drops += char('0' + ordinal);
    return __real_ebi_rt_v1_drop(ctx, h);
}
}

struct Trace {
    unsigned allocations, loads, stores, takes;
    std::string dropped;
    unsigned quota{4};
};

template <typename F, typename... Args>
void exercise(F entry, const Trace& trace, int status, Word expected, Args... args) {
    drops.clear();
    Context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, trace.quota, 4));
    Word out[] = {1, 0xaabbccdd, 3};
    assert(entry(&out[1], ctx, args...) == status);
    assert(out[0] == 1 && out[1] == (status ? 0xaabbccdd : expected) && out[2] == 3);
    ebi_rt_stats stats{};
    ebi_rt_cell_stats cells{};
    assert(!ebi_rt_v1_stats(&stats, ctx) && !ebi_rt_v1_cell_stats(&cells, ctx));
    assert(drops == trace.dropped && stats.allocations == trace.allocations &&
           stats.releases == trace.allocations);
    assert(!stats.charged_bytes && !stats.live_handles && !stats.exit_reclaims);
    assert(cells.loads == trace.loads && cells.stores == trace.stores &&
           cells.takes == trace.takes);
    assert(cells.drops == drops.size() && !cells.exit_reclaims);
    assert(stats.copied_bytes ==
           4 * (trace.allocations + trace.loads + trace.stores + trace.takes));
    ebi_rt_v1_context_destroy(ctx);
}

void fault(Entry* entry, unsigned point, int status) {
    Context* ctx{};
    drops.clear();
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 4, 4));
    assert(!ebi_rt_test_fail_next(ctx, point, EBI_RT_TRAP));
    Word out = 17;
    assert(entry(&out, ctx, 42) == status && out == 17);
    ebi_rt_stats stats{};
    ebi_rt_cell_stats cells{};
    assert(!ebi_rt_v1_stats(&stats, ctx) && !ebi_rt_v1_cell_stats(&cells, ctx));
    assert(stats.releases == 1 && !stats.live_handles && !stats.exit_reclaims);
    // Take has already consumed the handle at the injected failure.
    assert(cells.drops + cells.takes == 1 && !cells.exit_reclaims);
    assert(drops == (point == EBI_RT_TEST_CELL_TAKE ? "" : "1"));
    ebi_rt_v1_context_destroy(ctx);
}

int main(int argc, char** argv) {
    assert(argc == 3);
    int arithmetic = std::atoi(argv[1]);
    int trap = std::atoi(argv[2]);
    fault(ebi_8_captures_reader_1, EBI_RT_TEST_CELL_LOAD, trap);
    fault(ebi_8_captures_writer_1, EBI_RT_TEST_CELL_STORE, trap);
    fault(ebi_8_captures_deferred_1, EBI_RT_TEST_CELL_TAKE, trap);
    for (Word n : {0u, 1u, 42u, UINT32_MAX}) {
        exercise(ebi_8_captures_reader_1, {1, 2, 0, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_writer_1, {1, 0, 2, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_mixed_2, {3, 1, 1, 3, "", 12}, 0, n, 1, n);
        exercise(ebi_8_captures_mixed_2, {3, 0, 0, 2, "3", 12}, 0, 0, 0, n);
        exercise(ebi_8_captures_keep_take_1, {1, 0, 0, 1, ""}, 0, n, n);
        exercise(ebi_8_captures_borrowed_1, {1, 2, 0, 1, ""}, 0, n, n);
        exercise(ebi_8_captures_unused_1, {1, 0, 0, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_conditional_2, {1, 0, 0, 1, ""}, 0, n, 1, n);
        exercise(ebi_8_captures_conditional_2, {1, 1, 0, 0, "1"}, 0, n, 0, n);
        exercise(ebi_8_captures_deferred_1, {1, 0, 0, 1, ""}, 0, n, n);
        exercise(ebi_8_captures_nested_1, {1, 2, 0, 1, ""}, 0, n, n);
        if (n)
            exercise(ebi_8_captures_unwind_1, {1, 0, 0, 1, ""}, 0, n, n);
        else
            exercise(ebi_8_captures_unwind_1, {1, 0, 0, 0, "1"}, arithmetic, 0, n);
        exercise(ebi_8_captures_chain_1, {3, 1, 0, 1, "12"}, 0, n, n);
        exercise(ebi_8_captures_delayed_run_1, {1, 2, 0, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_fields_1, {3, 1, 1, 3, "", 12}, 0, n, n);
        exercise(ebi_8_captures_ignored_1, {2, 0, 0, 1, "1"}, 0, n, n);
        exercise(ebi_8_captures_temporary_1, {3, 2, 0, 1, "12"}, 0, n, n);
        exercise(ebi_8_captures_before_entry_1, {1, 0, 0, !!n, n ? "" : "1"}, n ? 0 : arithmetic, n,
                 n);
        exercise(ebi_8_captures_make_late_1, {1, !!n, 0, 0, "1"}, n ? 0 : arithmetic, n, n);
    }
}
