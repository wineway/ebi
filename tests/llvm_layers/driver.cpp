#include "ebi_runtime.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <source_location>
#include <thread>

extern "C" int32_t ebi_6_layers_outer_2(uint16_t*, ebi_rt_context*, uint8_t, uint8_t);

static void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "invalid nested interval at line %u\n", where.line());
        std::abort();
    }
}

// Attempt remote cleanup between the outer allocation and the inner push.
// The owner must still be able to proceed or cancel the active interval.
static unsigned pushes;
static bool cancelOnOwner;
extern "C" int32_t __real_ebi_rt_v1_stack_push(void**, ebi_rt_context*, uint64_t, uint64_t, void*);
extern "C" int32_t __wrap_ebi_rt_v1_stack_push(void** slot, ebi_rt_context* ctx, uint64_t size,
                                               uint64_t align, void* native) {
    if (++pushes == 2) {
        std::thread cancel([ctx] { check(ebi_rt_v1_context_exit(ctx) == EBI_RT_NOT_OWNER); });
        cancel.join();
        ebi_rt_stack_stats outer{};
        check(ebi_rt_v1_stack_stats(&outer, ctx) == EBI_RT_OK);
        check(outer.used_bytes == 2 && outer.frames == 1 && !outer.exit_reclaims);
        if (cancelOnOwner)
            check(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK);
    }
    return __real_ebi_rt_v1_stack_push(slot, ctx, size, align, native);
}

static void exercise(unsigned mode, uint64_t bytes, uint64_t work, unsigned quota, unsigned native,
                     unsigned process, unsigned fallbacks, bool cancel = false) {
    ebi_rt_context* ctx = nullptr;
    check(!ebi_rt_v1_context_create(&ctx, 1, 0, 0));
    std::unique_ptr<ebi_rt_context, decltype(&ebi_rt_v1_context_destroy)> owner(
        ctx, ebi_rt_v1_context_destroy);
    ebi_rt_stack_config config{quota, mode, bytes, work, EBI_RT_STACK_MIN_RESERVE};
    check(!ebi_rt_v1_stack_configure(ctx, &config));
    uint16_t result = UINT16_MAX;
    pushes = 0;
    cancelOnOwner = cancel;
    auto status = ebi_6_layers_outer_2(&result, ctx, 23, 61);
    check(pushes == 2 && status == (cancel ? 9 : quota < 4 ? 12 : 0));
    check(result == (status ? UINT16_MAX : 168));
    ebi_rt_stack_stats s{};
    check(!ebi_rt_v1_stack_stats(&s, ctx));
    check(s.peak_bytes == (status ? 2 : 4) && !s.used_bytes && !s.frames && !s.exit_reclaims);
    check(s.native_pushes == native && s.native_pops == native && s.native_peak == 2 * native);
    check(s.process_pushes == process && s.process_pops == process &&
          s.process_peak == 2 * process);
    check(s.sync_entries == (native ? 1u : 0u) && s.sync_leaves == s.sync_entries);
    check(s.sync_fallbacks == fallbacks && !s.sync_depth && !s.work_reserved && !s.native_reserved);
    check(s.process_allocations == s.process_releases && s.limit_failures == (quota < 4));
    std::printf("%u %u %u %u %u %d\n", mode, quota, native, process, fallbacks, status);
}

int main(int argc, char** argv) {
    check(argc == 5);
    auto value = [&](unsigned index) {
        return std::strtoull(argv[index], nullptr, 10);
    };
    auto outer = value(1), child = value(2), work = value(3), inner = value(4);
    check(outer > child && work > inner && inner && child);
    constexpr auto sync = EBI_RT_MODE_NONPREEMPTIVE;
    // Full grant, one byte or work unit short, then both guards declined.
    exercise(sync, outer, work, 4, 2, 0, 0);
    exercise(sync, outer - 1, work, 4, 1, 1, 1);
    exercise(sync, outer, work - 1, 4, 1, 1, 1);
    exercise(sync, child, inner, 4, 1, 1, 1);
    exercise(sync, child - 1, work, 4, 0, 2, 2);
    exercise(sync, outer, inner - 1, 4, 0, 2, 2);
    exercise(EBI_RT_MODE_PREEMPTIVE, outer, work, 4, 0, 2, 2);
    exercise(EBI_RT_MODE_UNKNOWN, outer, work, 4, 0, 2, 2);
    // A logical quota failure in the inner call cannot retry the outer call.
    exercise(sync, outer, work, 3, 1, 0, 0);
    exercise(sync, 0, work, 3, 0, 1, 2);
    exercise(sync, outer, work, 4, 1, 0, 0, true);
    exercise(sync, 0, work, 4, 0, 1, 2, true);
}
