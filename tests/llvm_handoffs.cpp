// Keep real runtime storage and failure semantics. Interpose only at the
// boundaries under test, and check the backing allocation before each drop.
#include "tests/ebi_runtime_test.h"

#include <cassert>
#include <cstdlib>
#include <string>

using Context = ebi_rt_context;
using Handle = ebi_rt_handle;
static unsigned fault;
static std::string trace;

static unsigned allocation(Context* ctx, Handle h) {
    uint64_t ordinal{};
    assert(!ebi_rt_test_storage(&ordinal, ctx, h));
    return ordinal;
}

extern "C" {
int32_t ebi_5_entry_run_0(uint8_t*, Context*);
int32_t __real_ebi_rt_v1_require_initialized(Context*, Handle);
int32_t __real_ebi_rt_v1_write(Context*, Handle, uint64_t, const uint8_t*, uint64_t);
int32_t __real_ebi_rt_v1_drop(Context*, Handle);

int32_t __wrap_ebi_rt_v1_require_initialized(Context* ctx, Handle h) {
    assert(allocation(ctx, h) == 2);
    trace += 'p';
    return fault == 2 ? EBI_RT_TRAP : __real_ebi_rt_v1_require_initialized(ctx, h);
}

int32_t __wrap_ebi_rt_v1_write(Context* ctx, Handle h, uint64_t pos, const uint8_t* data,
                               uint64_t n) {
    assert(n == 1 && pos == 0);
    const bool argument = data[0] == 77;
    assert((argument || data[0] == 42) && allocation(ctx, h) == (argument ? 1 : 2));
    trace += argument ? 'a' : 'f';
    if (fault == (argument ? 1u : 3u))
        assert(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_WRITE, EBI_RT_TRAP));
    return __real_ebi_rt_v1_write(ctx, h, pos, data, n);
}

int32_t __wrap_ebi_rt_v1_drop(Context* ctx, Handle h) {
    trace += '0' + allocation(ctx, h);
    return __real_ebi_rt_v1_drop(ctx, h);
}
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const auto trap = std::atoi(argv[1]);
    for (fault = 0; fault < 4; ++fault) {
        trace.clear();
        Context* ctx{};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 2, 1));
        uint8_t out = 99;
        auto status = ebi_5_entry_run_0(&out, ctx);
        assert(status == (fault ? trap : 0) && out == (fault ? 99 : 42));
        assert(trace == (fault == 1 ? "a21" : fault == 2 ? "ap21" : "apf21"));
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        assert(stats.allocations == 2 && stats.releases == 2 && stats.implicit_drops == 2);
        assert(stats.copied_bytes == (fault == 1 ? 0 : fault ? 1 : 2));
        assert(!stats.charged_bytes && !stats.live_handles && !stats.exit_reclaims);
        ebi_rt_v1_context_destroy(ctx);
    }
}
