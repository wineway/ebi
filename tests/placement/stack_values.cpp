#include "ebi_mailbox.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <source_location>

using Context = ebi_rt_context;
extern "C" {
int32_t ebi_12_stack_values_ok_value_1(uint8_t*, Context*, uint8_t);
int32_t ebi_12_stack_values_error_value_1(uint8_t*, Context*, uint8_t);
int32_t ebi_12_stack_values_flags_2(uint8_t*, Context*, uint8_t, uint8_t);
int32_t ebi_12_stack_values_records_1(uint8_t*, Context*, uint8_t);
int32_t ebi_12_stack_values_ordered_2(uint64_t*, Context*, uint8_t, uint8_t);
int32_t ebi_12_stack_values_empty_1(uint8_t*, Context*, uint8_t);
int32_t ebi_12_stack_values_unused_1(uint8_t*, Context*, uint8_t);
int32_t ebi_12_stack_values_ordinary_2(uint8_t*, Context*, uint8_t, uint8_t);
int32_t ebi_12_stack_values_pause_1(uint8_t*, Context*, uint8_t);
}

namespace {
constexpr int32_t badarith = 1, systemLimit = 12;

void check(bool ok, std::source_location loc = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "stack placement failed in %s at line %u\n", loc.function_name(),
                     loc.line());
        std::exit(1);
    }
}

struct Trial {
    Context* ctx{};
    uint64_t cells;

    Trial(uint64_t mode, uint64_t quota, uint64_t heap = 0) : cells(heap) {
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, heap, heap) == EBI_RT_OK);
        ebi_rt_stack_config config{quota, mode, 1 << 20, 1 << 20, 0};
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    }

    void stack(uint64_t pushes, uint64_t peak, uint64_t failures = 0, bool bounded = true) const {
        ebi_rt_stack_stats s{};
        check(ebi_rt_v1_stack_stats(&s, ctx) == EBI_RT_OK);
        check(!s.frames && !s.used_bytes && !s.native_bytes && !s.process_bytes);
        check(!s.sync_depth && !s.native_reserved && !s.work_reserved);
        check(s.process_pushes == s.process_pops && s.native_pushes == s.native_pops);
        check(s.sync_entries == s.sync_leaves && s.process_allocations == s.process_releases);
        check(s.native_pushes + s.process_pushes == pushes);
        check(s.peak_bytes == peak && s.limit_failures == failures);
        if (!cells)
            check(s.native_pushes == (bounded && s.mode == EBI_RT_MODE_NONPREEMPTIVE ? pushes : 0));
    }

    void effects(uint64_t loads) const {
        ebi_rt_cell_stats s{};
        check(ebi_rt_v1_cell_stats(&s, ctx) == EBI_RT_OK);
        check(s.allocations == 1 && s.stores == 1 && s.loads == loads && s.drops == 1);
    }

    ~Trial() {
        ebi_rt_stats s{};
        check(ebi_rt_v1_stats(&s, ctx) == EBI_RT_OK);
        check(!s.charged_bytes && !s.live_handles && !s.active_bytes && !s.exit_reclaims);
        check(s.allocations == cells && s.releases == cells);
        ebi_rt_v1_context_destroy(ctx);
    }
};

void values(uint64_t mode, int32_t missing) {
    for (auto function : {ebi_12_stack_values_ok_value_1, ebi_12_stack_values_error_value_1}) {
        Trial exact(mode, 8);
        for (unsigned x = 0; x < 256; ++x) {
            uint8_t out = 255 - x;
            check(!function(&out, exact.ctx, x) && out == x);
        }
        exact.stack(256, 8);
        Trial shortByOne(mode, 7);
        uint8_t out = 99;
        check(function(&out, shortByOne.ctx, 42) == systemLimit && out == 99);
        shortByOne.stack(0, 0, 1);
    }
    uint8_t out{};
    Trial flags(mode, 8);
    for (uint8_t b : {1, 0})
        check(!ebi_12_stack_values_flags_2(&out, flags.ctx, b, 71) && out == b);
    flags.stack(2, 8);

    Trial records(mode, 2);
    check(!ebi_12_stack_values_records_1(&out, records.ctx, 203) && out == 203);
    records.stack(2, 2);

    Trial unused(mode, 4);
    check(!ebi_12_stack_values_unused_1(&out, unused.ctx, 96) && out == 96);
    unused.stack(1, 4);
    Trial shortByOne(mode, 3);
    check(ebi_12_stack_values_unused_1(&out, shortByOne.ctx, 17) == systemLimit && out == 96);
    shortByOne.stack(0, 0, 1);

    Trial ordinary(mode, 0);
    check(!ebi_12_stack_values_ordinary_2(&out, ordinary.ctx, 1, 84) && out == 84);
    check(ebi_12_stack_values_ordinary_2(&out, ordinary.ctx, 0, 49) == missing && out == 84);
    ordinary.stack(0, 0);
}

void initialization(uint64_t mode) {
    for (uint64_t quota : {7, 8}) {
        for (uint8_t divisor : {0, 1}) {
            Trial run(mode, quota, 1);
            uint64_t out = UINT64_MAX;
            const auto expected = !divisor ? badarith : quota == 7 ? systemLimit : 0;
            check(ebi_12_stack_values_ordered_2(&out, run.ctx, 73, divisor) == expected);
            check(out == (expected ? UINT64_MAX : 42 * 256 + 73));
            run.effects(divisor);
            run.stack(!expected, expected ? 0 : 8, expected == systemLimit);
        }
    }
    Trial empty(mode, 0, 1);
    uint8_t out = 255;
    check(!ebi_12_stack_values_empty_1(&out, empty.ctx, 39) && out == 0);
    empty.effects(1);
    empty.stack(2, 0);
}

void suspension(uint64_t mode) {
    Trial run(mode, 8);
    uint8_t out = 99;
    auto status = ebi_12_stack_values_pause_1(&out, run.ctx, 31);
    for (auto expected : {EBI_RT_PENDING_YIELD, EBI_RT_PENDING_RECEIVE}) {
        check(status == EBI_RESUME_WAITING && out == 99);
        uint32_t actual{};
        check(!ebi_rt_v1_pending_kind(&actual, run.ctx) && actual == expected);
        ebi_rt_stack_stats s{};
        check(!ebi_rt_v1_stack_stats(&s, run.ctx));
        check(s.frames == 1 && s.process_bytes == 8 && s.process_pushes == 1 && !s.native_pushes);
        if (expected == EBI_RT_PENDING_RECEIVE)
            check(!ebi_rt_v1_send_atom(run.ctx, "ready"));
        status = ebi_rt_v1_resume(&out, run.ctx);
    }
    check(!status && out == 31);
    run.stack(1, 8, 0, false);
}
} // namespace

int main(int argc, char** argv) {
    check(argc == 2);
    for (auto mode : {EBI_RT_MODE_UNKNOWN, EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        values(mode, std::atoi(argv[1]));
        initialization(mode);
        suspension(mode);
    }
}
