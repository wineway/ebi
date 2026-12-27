// Isolate a source-level call inside an Ebi loop from a complete host entry.
// Read validation data and runtime counters outside the measured interval.
#include "ebi_mailbox.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sched.h>

using Context = ebi_rt_context;
using Entry = int32_t(uint8_t*, Context*, uint32_t, uint8_t, uint8_t);

extern "C" {
Entry ebi_5_calls_direct_3, ebi_5_calls_ordinary_3, ebi_5_calls_resident_3;
Entry ebi_5_calls_placed_3, ebi_5_calls_pause_3, ebi_5_calls_immediate_3;
}

namespace {
enum Case { Direct, Ordinary, Resident, Placed, Pause, Immediate };
constexpr std::array<Entry*, 6> entries{ebi_5_calls_direct_3,   ebi_5_calls_ordinary_3,
                                        ebi_5_calls_resident_3, ebi_5_calls_placed_3,
                                        ebi_5_calls_pause_3,    ebi_5_calls_immediate_3};

[[noreturn, gnu::cold]] void fail(const char* message) {
    std::fprintf(stderr, "%s\n", message);
    std::abort();
}

uint8_t expected(uint32_t n, uint8_t x, uint8_t y) {
    while (n--) {
        auto z = (x + y) % 251;
        x = y;
        y = static_cast<uint8_t>(z);
    }
    return x;
}

uint8_t execute(Context* ctx, unsigned which, uint32_t n, uint8_t x, uint8_t y) {
    uint8_t result = 255;
    if (which == Immediate) {
        // This is deliberately a *public* invocation and includes one
        // immediately completing child. The caller never returns Waiting.
        while (n--) {
            if (ebi_5_calls_immediate_3(&result, ctx, 1, x, y))
                fail("unexpected immediate status");
            x = y;
            y = result;
        }
        return x;
    }
    int32_t code = entries[which](&result, ctx, n, x, y);
    while (code == EBI_RESUME_WAITING)
        code = ebi_rt_v1_resume(&result, ctx);
    if (code)
        fail("unexpected loop status");
    return result;
}

void measure(unsigned which, uint32_t n, uint8_t x, uint8_t y) {
    Context* ctx{};
    if (which >= entries.size() || !n || ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0))
        fail("invalid trial");
    std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> owner(ctx,
                                                                         ebi_rt_v1_context_destroy);
    const ebi_rt_stack_config config{2, EBI_RT_MODE_NONPREEMPTIVE, 0, 1 << 20,
                                     EBI_RT_STACK_MIN_RESERVE};
    if (ebi_rt_v1_stack_configure(ctx, &config))
        fail("configure stack");

    constexpr uint32_t warm = 128;
    if (execute(ctx, which, warm, x, y) != expected(warm, x, y))
        fail("warmup result");
    const auto answer = expected(n, x, y);
    const auto cpu = sched_getcpu();
    auto start = std::chrono::steady_clock::now();
    auto value = execute(ctx, which, n, x, y);
    auto stop = std::chrono::steady_clock::now();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(stop - start).count();
    if (answer != value || ns <= 0 || cpu < 0 || sched_getcpu() != cpu)
        fail("incorrect result, clock or processor");
    ebi_rt_mailbox_stats m{};
    ebi_rt_stack_stats s{};
    const uint64_t total = n + warm;
    const uint64_t yields = which == Pause ? total : which == Resident || which == Placed ? 2 : 0;
    if (ebi_rt_v1_mailbox_stats(&m, ctx) || m.pending || m.saved_bytes || m.resumes != yields ||
        m.suspensions != yields || m.timeouts != (which == Immediate ? total : 0))
        fail("mailbox counts");
    if (ebi_rt_v1_stack_stats(&s, ctx) || s.used_bytes || s.frames || s.native_pushes ||
        s.process_pushes != (which == Placed ? total : 0) || s.process_pops != s.process_pushes)
        fail("language stack counts");
    ebi_rt_frame_stats f{};
#ifndef EBI_BASELINE
    const auto frames = which == Pause ? total + 2 : which == Immediate ? 2 * total : yields;
    if (ebi_rt_v1_frame_stats(&f, ctx) || f.frames || f.used_bytes || f.exit_reclaims ||
        f.pushes != frames || f.pops != frames || f.allocations != (frames != 0) ||
        s.sync_entries || s.sync_fallbacks != (which == Placed ? total : 0u) ||
        s.process_allocations != (which == Placed ? 2u : 0u))
        fail("unexpected resident activation or native dispatch");
#endif
    std::printf(
        "%u %d %lld %u %llu %llu %llu %llu %llu %llu\n", which, cpu, static_cast<long long>(ns),
        unsigned(value), static_cast<unsigned long long>(m.resumes),
        static_cast<unsigned long long>(s.process_pushes),
        static_cast<unsigned long long>(s.process_allocations),
        static_cast<unsigned long long>(f.peak_bytes), static_cast<unsigned long long>(f.pushes),
        static_cast<unsigned long long>(f.allocations));
}
} // namespace

int main() {
    unsigned which, n, x, y;
    while (std::scanf("%u %u %u %u", &which, &n, &x, &y) == 4) {
        measure(which, n, x, y);
        std::fflush(stdout);
    }
    return std::feof(stdin) ? 0 : 1;
}
