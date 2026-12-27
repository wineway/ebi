// Observe the effects of two successive binds in the actual native program.
#include "ebi_runtime.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

using I = int32_t;
using Ctx = ebi_rt_context;
extern "C" {
I ebi_9_law_trace_run_option_4(I*, Ctx*, I, I, I, I);
I ebi_9_law_trace_run_result_4(uint8_t*, Ctx*, I, I, I, I);
I __real_ebi_rt_v1_alloc(ebi_rt_handle*, Ctx*, uint64_t);
}

namespace {
constexpr I badarith = 1, trap = 7, untouched = 93;
std::string events;
unsigned base, fault;

template <typename T>
void observe(I (*entry)(T*, Ctx*, I, I, I, I), I flag, I input, I a, I b, std::string_view expected,
             I status, I result) {
    base = sizeof(T) == 1 ? 10 : 0;
    events.clear();
    Ctx* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 15, 15));
    T slot[] = {41, untouched, 42};
    auto actual = entry(slot + 1, ctx, flag, input, a, b);
    assert(slot[0] == 41 && slot[2] == 42);
    assert(events == expected && actual == status && slot[1] == (status ? untouched : result));
    ebi_rt_stats stats{};
    assert(!ebi_rt_v1_stats(&stats, ctx));
    auto count = expected.size() - (fault != 0);
    assert(stats.allocations == count && stats.explicit_frees == count && stats.releases == count);
    assert(!stats.live_handles && !stats.charged_bytes && !stats.active_blocks);
    uint64_t bytes{};
    for (char digit : expected.substr(0, count))
        bytes += base + digit - '0';
    assert(stats.zeroed_bytes == bytes && !stats.copied_bytes);
    std::printf("%u %d %d %d %d %u %s %d %d\n", base, flag, input, a, b, fault, events.c_str(),
                actual, slot[1]);
    ebi_rt_v1_context_destroy(ctx);
}
} // namespace

extern "C" I __wrap_ebi_rt_v1_alloc(ebi_rt_handle* out, Ctx* ctx, uint64_t amount) {
    assert(amount > base && amount <= base + 5);
    events.push_back(char('0' + amount - base));
    if (amount - base == fault)
        return EBI_RT_TRAP;
    return __real_ebi_rt_v1_alloc(out, ctx, amount);
}

int main(int argc, char** argv) {
    assert(argc == 5);
    I missing = std::atoi(argv[1]), denied = std::atoi(argv[2]);
    I first = std::atoi(argv[3]), last = std::atoi(argv[4]);
    auto both = [](I flag, I input, I a, I b, std::string_view trace, I status, I result = 0) {
        // The Option client converts none to -1. Result retains the atom as its status.
        bool none = status >= 16;
        observe(ebi_9_law_trace_run_option_4, flag, input, a, b, trace, none ? 0 : status,
                none ? -1 : result);
        observe(ebi_9_law_trace_run_result_4, flag, input, a, b, trace, status, result);
    };

    // Inputs (1) and makers (2, 4) run even when a callback (3, 5) is skipped.
    both(0, 0, 1, 1, "124", missing);
    both(1, 11, 1, 1, "124", denied);
    both(2, 11, 1, 1, "1234", first);
    both(2, 22, 1, 1, "12345", last);
    both(2, 55, 1, 1, "12345", last); // first changes 55 to 22
    both(2, 44, 1, 1, "12345", 0, 0); // first changes 44 to -3
    both(2, INT32_MIN, 1, 1, "12345", 0, 0);
    both(2, INT32_MAX, 1, 1, "12345", 0, 1);
    both(0, 0, 0, 1, "12", badarith);
    both(0, 0, 1, 0, "124", badarith);
    both(2, 11, 1, 0, "1234", badarith);
    both(2, 0, 1, 1, "12345", badarith);
    for (fault = 1; fault <= 5; ++fault)
        both(2, 1, 1, 1, std::string_view("12345").substr(0, fault), trap);
}
