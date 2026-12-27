#include "ebi_runtime.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <source_location>

using Context = ebi_rt_context;
using Status = int32_t;
using Entry = Status (*)(void*, Context*, const uint8_t*, uint64_t);
extern "C" {
Status ebi_4_main_demo_1(void*, Context*, const uint8_t*, uint64_t);
Status ebi_4_main_peek_1(void*, Context*, const uint8_t*, uint64_t);
Status ebi_4_main_pair_1(void*, Context*, const uint8_t*, uint64_t);
Status ebi_4_main_empty_0(void*, Context*);
Status ebi_4_main_ordered_1(void*, Context*, const uint8_t*, uint64_t);
Status ebi_4_main_scope_1(void*, Context*, const uint8_t*, uint64_t);
Status ebi_4_main_region_1(void*, Context*, const uint8_t*, uint64_t);
}

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "legacy handoff failed on line %u\n", at.line());
        std::exit(1);
    }
}

int main(int argc, char** argv) {
    check(argc == 2);
    const auto ok = static_cast<uint32_t>(std::atoi(argv[1]));
    const uint8_t data[] = {11, 22, 33, 44};
    constexpr Status badarg = 2, noMatch = 3;
    for (Entry call : {ebi_4_main_demo_1, ebi_4_main_peek_1, ebi_4_main_pair_1, Entry{},
                       ebi_4_main_ordered_1, ebi_4_main_scope_1, ebi_4_main_region_1}) {
        bool ordered = call == ebi_4_main_ordered_1;
        bool pair = ordered || call == ebi_4_main_pair_1;
        bool scope = call == ebi_4_main_scope_1;
        bool arena = call == ebi_4_main_region_1;
        bool borrow = scope || arena || call == ebi_4_main_peek_1;
        for (unsigned size = call ? 0 : 4; size <= 4; ++size) {
            Context* ctx{};
            check(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 5, 5));
            std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> release(
                ctx, ebi_rt_v1_context_destroy);
            bool full = size == 4;
            uint32_t out = 1234;
            Status status = call ? call(&out, ctx, data, size) : ebi_4_main_empty_0(&out, ctx);
            // On odd sizes the second argument's write fails its match.
            // That failure precedes checking the first buffer's coverage.
            bool failedMatch = ordered && size % 2;
            check(status == (failedMatch ? noMatch : full ? 0 : badarg));
            check(out == (full ? ok : 1234));
            ebi_rt_stats stats{};
            check(!ebi_rt_v1_stats(&stats, ctx));
            check(!stats.active_blocks && !stats.charged_bytes && !stats.live_handles &&
                  !stats.active_bytes && !stats.exit_reclaims);
            uint64_t count = pair ? 2 : 1;
            check(stats.allocations == count && stats.releases == count);
            // Even a valid first argument stays with the caller if the second
            // check fails. A borrowed legacy callee cannot observe the prefix.
            uint64_t frees = scope ? 1 : (full && !borrow ? count : 0);
            check(stats.explicit_frees == frees);
            check(stats.arena_closes == arena);
            check(stats.implicit_drops == count - frees - arena);
            check(stats.snapshots == (full && borrow));
            check(stats.copied_bytes ==
                  (call ? size : 0) + stats.snapshots + (ordered && !failedMatch));
        }
    }
}
