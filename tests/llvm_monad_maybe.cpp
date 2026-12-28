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
I ebi_5_steps_direct_2(I*, Ctx*, I, I);
I ebi_5_steps_explicit_2(I*, Ctx*, I, I);
I ebi_5_steps_statement_2(I*, Ctx*, I, I);
I ebi_5_steps_field_2(I*, Ctx*, I, I);
I ebi_5_steps_chain_1(I*, Ctx*, I);
I ebi_5_steps_version_1(I*, Ctx*, I);
I ebi_5_steps_compare_2(I*, Ctx*, I, I);
I ebi_5_steps_shadow_2(I*, Ctx*, I, I);
I ebi_5_steps_repeated_2(I*, Ctx*, I, I);
I ebi_5_steps_plain_1(I*, Ctx*, I);
I ebi_5_steps_nested_1(I*, Ctx*, I);
I ebi_5_steps_keep_1(I*, Ctx*, I);
I __real_ebi_rt_v1_alloc(ebi_rt_handle*, Ctx*, uint64_t);
I __wrap_ebi_rt_v1_alloc(ebi_rt_handle* out, Ctx* ctx, uint64_t bytes) {
    trace.push_back(static_cast<char>('0' + bytes));
    return trace.size() == inject ? EBI_RT_TRAP : __real_ebi_rt_v1_alloc(out, ctx, bytes);
}
}

template <class Fn, class... Args>
void run(const std::string& expected, I status, I value, Fn fn, Args... args) {
    for (inject = 0; inject <= expected.size(); ++inject) {
        Ctx* ctx{};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 8, 8));
        trace.clear();
        I output = -99;
        I actual = fn(&output, ctx, args...);
        auto events = expected.substr(0, inject ? inject : expected.size());
        I code = inject ? 7 : status;
        if (trace != events || code != actual || output != (code ? -99 : value)) {
            std::fprintf(stderr, "expected %s status=%d value=%d, got %s %d %d\n", events.c_str(),
                         code, value, trace.c_str(), actual, output);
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

int main(int argc, char** argv) {
    assert(argc == 6);
    std::string mode = argv[1];
    I missing = std::atoi(argv[2]), mismatch = std::atoi(argv[3]), later = std::atoi(argv[4]);
    bool repeat = mode == "repeat", redirect = mode == "redirect";
    I translated = std::atoi(argv[5]);
    std::string bind = mode == "standard" ? "" : "5";
    for (auto fn : {ebi_5_steps_direct_2, ebi_5_steps_explicit_2, ebi_5_steps_statement_2,
                    ebi_5_steps_field_2}) {
        run("73", mismatch, 0, fn, -1, 7);
        run("71", missing, 0, fn, 0, 7);
        run("71" + bind + (repeat ? "2323" : "23"), redirect ? translated : mismatch, 0, fn, 1, 7);
        run("71" + bind + (repeat ? "2424" : "24"), redirect ? translated : later, 0, fn, 2, 7);
        run("71" + bind + "24", 0, -7, fn, 42, -7);
        run("71" + bind + "24", 1, 0, fn, 2, 0);
    }
    auto pass = "1" + bind;
    run(pass + pass + pass + pass, 0, 7, ebi_5_steps_chain_1, 7);
    run(pass, 0, 10, ebi_5_steps_version_1, 10);
    run(pass, 0, 7, ebi_5_steps_shadow_2, 10, 7);
    for (auto fn : {ebi_5_steps_compare_2, ebi_5_steps_repeated_2}) {
        run(pass, 0, 7, fn, 7, 7);
        run(pass + (repeat ? "33" : "3"), redirect ? translated : mismatch, 0, fn, 10, 7);
    }
    run(pass + "6", 0, 7, ebi_5_steps_plain_1, 7);
    run(pass, 0, 7, ebi_5_steps_nested_1, 7);
    run("1", 0, 7, ebi_5_steps_keep_1, 7);
    run("1", missing, 0, ebi_5_steps_keep_1, 0);
}
