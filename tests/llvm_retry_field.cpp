// Trace physical cell identities through the inner retry and the outer
// continuation. A take consumes its handle even if the snapshot fails.
#include "tests/ebi_runtime_test.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

using Context = ebi_rt_context;
using Type = ebi_rt_cell_type;
using Handle = ebi_rt_handle;
using Word = uint32_t;
using Status = int32_t;
using Entry = Status(Word*, Context*, Word, Word);

namespace {
std::string events;
unsigned inject, position;
int trap, arithmetic, match, exhausted, saveFailed;

void event(Context* ctx, Handle h, char op, unsigned point = 0) {
    uint64_t ordinal{};
    assert(!ebi_rt_test_storage(&ordinal, ctx, h));
    events += op;
    events += char('0' + ordinal);
    if (point && ++position == inject)
        assert(!ebi_rt_test_fail_next(ctx, point, EBI_RT_TRAP));
}
} // namespace

extern "C" {
Entry ebi_11_retry_field_direct_2, ebi_11_retry_field_explicit_2, ebi_11_retry_field_statement_2,
    ebi_11_retry_field_field_2, ebi_11_retry_field_chain_2, ebi_11_retry_field_guarded_2,
    ebi_11_retry_field_same_2, ebi_11_retry_field_both_2, ebi_11_retry_field_selected_2,
    ebi_11_retry_field_early_2, ebi_11_retry_field_late_2, ebi_11_retry_field_early_direct_2,
    ebi_11_retry_field_late_direct_2;
Status __real_ebi_rt_v1_cell_load(Word*, Context*, Handle, const Type*);
Status __real_ebi_rt_v1_cell_store(Context*, Handle, const Type*, const Word*);
Status __real_ebi_rt_v1_cell_take(Word*, Context*, Handle, const Type*);
Status __real_ebi_rt_v1_drop(Context*, Handle);
Status __wrap_ebi_rt_v1_cell_load(Word* out, Context* ctx, Handle h, const Type* t) {
    event(ctx, h, 'L', EBI_RT_TEST_CELL_LOAD);
    return __real_ebi_rt_v1_cell_load(out, ctx, h, t);
}
Status __wrap_ebi_rt_v1_cell_store(Context* ctx, Handle h, const Type* t, const Word* in) {
    event(ctx, h, 'W', EBI_RT_TEST_CELL_STORE);
    return __real_ebi_rt_v1_cell_store(ctx, h, t, in);
}
Status __wrap_ebi_rt_v1_cell_take(Word* out, Context* ctx, Handle h, const Type* t) {
    event(ctx, h, 'T', EBI_RT_TEST_CELL_TAKE);
    return __real_ebi_rt_v1_cell_take(out, ctx, h, t);
}
Status __wrap_ebi_rt_v1_drop(Context* ctx, Handle h) {
    event(ctx, h, 'D');
    return __real_ebi_rt_v1_drop(ctx, h);
}
}

void test(Entry* entry, Word initial, Word saved, Status status, const std::string& expected,
          unsigned fail = 0, unsigned quota = 8) {
    events.clear();
    position = 0;
    inject = fail;
    Context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 4));
    Word result[] = {7, 17, 27};
    const auto code = entry(&result[1], ctx, initial, saved);
    if (code != status || expected != events || result[1] != (status ? 17 : 42)) {
        std::fprintf(stderr, "input=(%u,%u), fault %u, expected %s %d, got %s %d value %u\n",
                     initial, saved, fail, expected.c_str(), status, events.c_str(), code,
                     result[1]);
        std::abort();
    }
    assert(result[0] == 7 && result[2] == 27 && position >= fail);
    ebi_rt_stats stats{};
    ebi_rt_cell_stats cells{};
    assert(!ebi_rt_v1_stats(&stats, ctx) && !ebi_rt_v1_cell_stats(&cells, ctx));
    const auto count = [&](char op) {
        uint64_t n{};
        for (char c : expected)
            n += c == op;
        return n;
    };
    assert(!stats.live_handles && !stats.charged_bytes && !stats.exit_reclaims);
    assert(!cells.exit_reclaims && cells.drops == count('D') && cells.takes == count('T'));
    assert(stats.allocations == cells.takes + cells.drops && stats.releases == stats.allocations);
    if (!fail) {
        assert(cells.loads == count('L') && cells.stores == count('W'));
        assert(stats.copied_bytes ==
               4 * (stats.allocations + cells.loads + cells.stores + cells.takes));
    }
    ebi_rt_v1_context_destroy(ctx);
}

int main(int argc, char** argv) {
    assert(argc == 6);
    trap = std::atoi(argv[1]);
    arithmetic = std::atoi(argv[2]);
    match = std::atoi(argv[3]);
    exhausted = std::atoi(argv[4]);
    saveFailed = std::atoi(argv[5]);
    for (auto fn :
         {ebi_11_retry_field_direct_2, ebi_11_retry_field_explicit_2,
          ebi_11_retry_field_statement_2, ebi_11_retry_field_field_2, ebi_11_retry_field_chain_2,
          ebi_11_retry_field_early_2, ebi_11_retry_field_early_direct_2, ebi_11_retry_field_late_2,
          ebi_11_retry_field_late_direct_2, ebi_11_retry_field_selected_2}) {
        test(fn, 42, 7, 0, "L1T2T1");
        test(fn, 0, 7, 0, "L1W1L1T2T1");
        test(fn, 0, UINT32_MAX, 0, "L1W1L1T2T1");
        test(fn, 1, 7, exhausted, "L1W1L1D1D2");
        test(fn, UINT32_MAX, 0, exhausted, "L1W1L1D1D2");
        test(fn, 5, 7, arithmetic, "L1D1D2");
        test(fn, 0, 1, saveFailed, "L1W1L1T2D1");
        test(fn, 42, 0, arithmetic, "L1T2D1");
        test(fn, 0, 7, match, "", 0, 3);
        test(fn, 0, 7, match, "D1", 0, 7);
        test(fn, 0, 7, trap, "L1D1D2", 1);
        test(fn, 0, 7, trap, "L1W1D1D2", 2);
        test(fn, 0, 7, trap, "L1W1L1D1D2", 3);
        test(fn, 0, 7, trap, "L1W1L1T2D1", 4);
        test(fn, 0, 7, trap, "L1W1L1T2T1", 5);
    }
    auto same = ebi_11_retry_field_same_2, both = ebi_11_retry_field_both_2;
    test(same, 0, 7, 0, "L1W1L1L1T2T1");
    test(same, 1, 7, exhausted, "L1W1L1D1D2");
    test(same, 42, 7, trap, "L1L1D1D2", 2);
    test(both, 0, 0, 0, "L1W1L1L2W2L2T2T1");
    test(both, 1, 0, exhausted, "L1W1L1D1D2");
    test(both, 42, 1, exhausted, "L1L2W2L2D2D1");
    test(both, 42, 0, trap, "L1L2W2D2D1", 3);
    auto guarded = ebi_11_retry_field_guarded_2;
    test(guarded, 42, 7, 0, "L1T2T1T3");
    test(guarded, 0, 1, saveFailed, "L1W1L1T2D1T3");
    test(guarded, 1, 7, exhausted, "L1W1L1D1D2T3");
    test(guarded, 42, 0, arithmetic, "L1T2D1T3");
    test(guarded, 5, 7, arithmetic, "L1D1T3D2");
    test(guarded, 42, 0, trap, "L1T2D1T3", 3);
}
