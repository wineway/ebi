#include "ebi_runtime.h"

#include <array>
#include <cassert>
#include <cstdlib>

extern "C" {
int32_t ebi_4_move_run_1(uint32_t*, ebi_rt_context*, uint32_t);
int32_t ebi_4_move_dynamic_2(uint32_t*, ebi_rt_context*, uint32_t, uint32_t);
int32_t ebi_4_move_small_1(uint8_t*, ebi_rt_context*, uint8_t);
int32_t ebi_4_move_before_1(uint32_t*, ebi_rt_context*, uint32_t);
int32_t ebi_4_move_inside_1(uint32_t*, ebi_rt_context*, uint32_t);
int32_t ebi_4_move_renew_1(uint32_t*, ebi_rt_context*, uint32_t);
int32_t ebi_4_move_buffer_0(uint8_t*, ebi_rt_context*);
}

struct Context {
    ebi_rt_context* ctx{};
    explicit Context(unsigned quota) {
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 4));
    }
    ~Context() { ebi_rt_v1_context_destroy(ctx); }

    void cells(uint64_t allocations, uint64_t loads, uint64_t stores, uint64_t takes,
               uint64_t frees, uint64_t drops, unsigned bytes = 4) const {
        ebi_rt_stats stats{};
        ebi_rt_cell_stats cell{};
        assert(!ebi_rt_v1_stats(&stats, ctx) && !ebi_rt_v1_cell_stats(&cell, ctx));
        assert(!stats.live_handles && !stats.charged_bytes && !stats.active_blocks &&
               !stats.active_bytes && !stats.exit_reclaims && !cell.exit_reclaims);
        assert(stats.allocations == allocations && stats.releases == allocations);
        assert(stats.copied_bytes == bytes * (allocations + loads + stores + takes));
        assert(cell.allocations == allocations && cell.loads == loads && cell.stores == stores &&
               cell.takes == takes && cell.frees == frees && cell.drops == drops);
    }
};

int main(int argc, char** argv) {
    assert(argc == 3);
    const int match = std::atoi(argv[1]), badarith = std::atoi(argv[2]);
    constexpr uint32_t sentinel = 0xdeadbeef;
    for (unsigned quota : {3u, 4u}) {
        Context c(quota);
        uint64_t count = 0;
        auto one = [&](uint32_t n) {
            uint32_t out = sentinel;
            const bool ok = quota == 4;
            assert(ebi_4_move_run_1(&out, c.ctx, n) == (ok ? 0 : match));
            assert(out == (ok ? n / 2 + 1 : sentinel));
            count += ok;
            c.cells(count, 2 * count, count, count, 0, 0);
        };
        for (uint32_t n = 0; n < 65536; ++n)
            one(n);
        for (uint32_t n : std::array<uint32_t, 8>{65536, 65537, 0x7ffffffe, 0x7fffffff, 0x80000000,
                                                  0x80000001, 0xfffffffe, 0xffffffff})
            one(n);
    }
    Context small(1);
    for (unsigned n = 0; n < 256; ++n) {
        uint8_t out{};
        assert(!ebi_4_move_small_1(&out, small.ctx, n) && out == n / 2 + 1);
        auto count = n + 1;
        small.cells(count, 2 * count, count, count, 0, 0, 1);
    }
    // A failed check of the retained field must release the delivered owner.
    for (unsigned d : {7u, 8u}) {
        Context c(4);
        uint32_t out = sentinel;
        assert(ebi_4_move_dynamic_2(&out, c.ctx, 82, d) == (d == 7 ? 0 : match));
        assert(out == (d == 7 ? 42 : sentinel));
        c.cells(1, 2, 1, d == 7, 0, d != 7);
    }
    for (auto run : {ebi_4_move_before_1, ebi_4_move_inside_1}) {
        Context c(4);
        uint32_t out = sentinel;
        assert(run(&out, c.ctx, 0) == badarith && out == sentinel);
        c.cells(1, run == ebi_4_move_before_1 ? 1 : 2, 0, 0, 0, 1);
    }
    for (unsigned quota : {4u, 8u}) {
        Context c(quota);
        uint32_t out = sentinel;
        assert(ebi_4_move_renew_1(&out, c.ctx, 82) == (quota == 8 ? 0 : match));
        assert(out == (quota == 8 ? 82 : sentinel));
        c.cells(quota / 4, 2, 0, quota == 8, quota == 8, quota == 4);
    }
    for (unsigned quota : {0u, 1u}) {
        Context c(quota);
        uint8_t out = 77;
        assert(ebi_4_move_buffer_0(&out, c.ctx) == (quota ? 0 : match));
        assert(out == (quota ? 42 : 77));
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, c.ctx));
        assert(stats.allocations == quota && stats.releases == quota &&
               stats.implicit_drops == quota);
        assert(!stats.charged_bytes && !stats.live_handles && !stats.exit_reclaims);
    }
}
