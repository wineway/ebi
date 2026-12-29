#pragma once

// Allocation sizes distinguish source evaluation, guards, fail, save, and
// the custom implementation's own effects. An exception ends the trace.
#include "ebi_runtime.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

using I = int32_t;
using Ctx = ebi_rt_context;
static std::string trace;
static size_t inject;

extern "C" {
I __real_ebi_rt_v1_alloc(ebi_rt_handle*, Ctx*, uint64_t);
I __wrap_ebi_rt_v1_alloc(ebi_rt_handle* out, Ctx* ctx, uint64_t bytes) {
    trace.push_back(static_cast<char>('0' + bytes));
    return trace.size() == inject ? EBI_RT_TRAP : __real_ebi_rt_v1_alloc(out, ctx, bytes);
}
}

template <class Word = I, class Fn, class... Args>
void run(const std::string& expected, I status, Word value, Fn fn, Args... args) {
    for (inject = 0; inject <= expected.size(); ++inject) {
        Ctx* ctx{};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 8, 8));
        trace.clear();
        constexpr Word untouched = static_cast<Word>(-99);
        Word output = untouched;
        I actual = fn(&output, ctx, args...);
        auto events = expected.substr(0, inject ? inject : expected.size());
        I code = inject ? 7 : status;
        if (trace != events || code != actual || output != (code ? untouched : value)) {
            std::fprintf(stderr, "expected %s status=%d value=%lld, got %s %d %lld\n",
                         events.c_str(), code, static_cast<long long>(value), trace.c_str(), actual,
                         static_cast<long long>(output));
            std::abort();
        }
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        assert(!stats.charged_bytes && !stats.live_handles && !stats.copied_bytes);
        assert(stats.allocations == events.size() - !!inject &&
               stats.releases == stats.allocations);
        ebi_rt_v1_context_destroy(ctx);
    }
}
