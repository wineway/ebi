// VM03, VM04, VM14, VM15. Record effects in the emitted code, including
// callbacks whose values are discarded and makers on the error path.
#include "ebi_runtime.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

using Ctx = ebi_rt_context;
using I = int32_t;
extern "C" {
I ebi_11_bind_events_via_case_2(uint8_t*, Ctx*, I, I);
I ebi_11_bind_events_via_maybe_2(uint8_t*, Ctx*, I, I);
I ebi_11_bind_events_via_hkt_2(uint8_t*, Ctx*, I, I);
I ebi_11_bind_events_eager_3(uint8_t*, Ctx*, I, I, I);
I ebi_11_bind_events_owned_3(uint8_t*, Ctx*, I, I, I);
I ebi_11_bind_events_custom_3(uint8_t*, Ctx*, I, I, I);
I ebi_11_bind_events_redirect_2(uint8_t*, Ctx*, I, I);
I ebi_11_bind_events_chain_2(uint8_t*, Ctx*, I, I);
I __real_ebi_rt_v1_alloc(ebi_rt_handle*, Ctx*, uint64_t);
}

namespace {
// Digits 1, 2, 3, 4 denote input, maker, custom bind and callback.
// Digits 5, 6, 7 identify the three successive steps of a chain.
// A denotes a 10-byte local owner dropped implicitly at tail transfer.
std::string trace;
unsigned failAt;
constexpr I badarith = 1, trap = 7;
constexpr uint8_t untouched = 0xa5;

template <class Fn, class... Args>
void run(std::string_view expected, I status, uint8_t value, Fn fn, Args... args) {
    Ctx* ctx{};
    bool owned = expected.front() == 'A';
    auto quota = owned ? 12 : 7;
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, quota));
    trace.clear();
    uint8_t slot[] = {untouched, untouched, untouched};
    I actual = fn(slot + 1, ctx, args...);
    uint8_t out = slot[1];
    assert(slot[0] == untouched && slot[2] == untouched);
    if (trace != expected || actual != status || out != value) {
        std::fprintf(stderr, "expected trace=%s status=%d byte=%u, got %s %d %u\n", expected.data(),
                     status, value, trace.c_str(), actual, out);
        std::abort();
    }
    ebi_rt_stats stats{};
    assert(!ebi_rt_v1_stats(&stats, ctx));
    auto n = expected.size() - (failAt != 0);
    assert(!stats.live_handles && !stats.charged_bytes && !stats.active_blocks);
    assert(stats.allocations == n && stats.releases == n);
    assert(stats.implicit_drops == owned && stats.explicit_frees == n - owned);
    uint64_t bytes{};
    for (char event : expected.substr(0, n))
        bytes += event == 'A' ? 10 : event - '0';
    assert(stats.zeroed_bytes == bytes && !stats.copied_bytes);
    ebi_rt_v1_context_destroy(ctx);
    std::printf("trace=%s status=%d byte=%u fail=%u args", trace.c_str(), actual, out, failAt);
    (std::printf(" %d", args), ...);
    std::putchar('\n');
}
} // namespace

extern "C" I __wrap_ebi_rt_v1_alloc(ebi_rt_handle* out, Ctx* ctx, uint64_t n) {
    assert((n && n <= 7) || n == 10);
    if (!trace.empty() && trace.front() == 'A') {
        // A premature release could fit under the same quota. Check both
        // argument evaluations while the local is still live.
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        assert(stats.charged_bytes == (n == 4 ? 0u : 10u));
    }
    trace.push_back(n == 10 ? 'A' : char('0' + n));
    if (trace.size() == failAt)
        return EBI_RT_TRAP;
    return __real_ebi_rt_v1_alloc(out, ctx, n);
}

int main(int argc, char** argv) {
    assert(argc == 7);
    I missing = std::atoi(argv[1]), denied = std::atoi(argv[2]), translated = std::atoi(argv[3]);
    for (auto fn : {ebi_11_bind_events_via_case_2, ebi_11_bind_events_via_maybe_2,
                    ebi_11_bind_events_via_hkt_2}) {
        run("1", missing, untouched, fn, 0, 0);
        run("1", denied, untouched, fn, 1, 0);
        run("14", 0, 0, fn, 2, INT32_MIN);
        run("14", 0, 1, fn, -1, INT32_MAX);
        run("14", badarith, untouched, fn, 2, 0);
    }

    auto eager = ebi_11_bind_events_eager_3;
    auto custom = ebi_11_bind_events_custom_3;
    for (auto fn : {eager, custom}) {
        failAt = 1;
        run("1", trap, untouched, fn, 0, 1, 0);
        failAt = 0;
        run("12", badarith, untouched, fn, 0, 0, 0);
        run("12", badarith, untouched, fn, 2, 1, 0);
    }
    run("12", missing, untouched, eager, 0, 0, 1);
    run("12", denied, untouched, eager, 1, 0, 1);
    run("124", badarith, untouched, eager, 2, 0, 1);
    run("124", 0, 1, eager, 2, 1, 1);
    run("123", translated, untouched, custom, 0, 0, 1);
    run("1234", badarith, untouched, custom, 2, 0, 1);
    run("12344", 0, 0, custom, 2, -1, 1);
    run("12344", 0, 1, custom, 2, 1, 1);
    failAt = 5;
    run("12344", trap, untouched, custom, 2, 1, 1);
    failAt = 0;

    auto redirect = ebi_11_bind_events_redirect_2;
    run("1", translated, untouched, redirect, 0, 0);
    run("1", translated, untouched, redirect, 1, 0);
    run("14", 0, 1, redirect, 2, 1);
    run("14", badarith, untouched, redirect, 2, 0);

    auto owned = ebi_11_bind_events_owned_3;
    run("A12", missing, untouched, owned, 0, 0, 1);
    run("A12", badarith, untouched, owned, 0, 1, 0);
    run("A124", 0, 1, owned, 2, 1, 1);
    run("A124", badarith, untouched, owned, 2, 0, 1);
    failAt = 2;
    run("A1", trap, untouched, owned, 2, 1, 1);
    failAt = 3;
    run("A12", trap, untouched, owned, 2, 1, 1);
    failAt = 0;

    auto chain = ebi_11_bind_events_chain_2;
    run("1", missing, untouched, chain, 0, 11);
    run("1", denied, untouched, chain, 1, 22);
    run("15", std::atoi(argv[4]), untouched, chain, 2, 11);
    run("156", std::atoi(argv[5]), untouched, chain, 2, 22);
    run("1567", std::atoi(argv[6]), untouched, chain, 2, 33);
    run("1567", 0, 0, chain, 2, 0);
    run("1567", 0, 1, chain, 2, INT32_MIN);
}
