// Run both Ebi objects against the selected runtime in the same context.
#include "ebi_runtime.h"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <cstdlib>
#include <iostream>
#include <source_location>

extern "C" int32_t ebi_10_local_size_reserve_1(__int128*, ebi_rt_context*, __int128);
extern "C" int32_t ebi_14_local_size_gap_reserve_1(__int128*, ebi_rt_context*, __int128);

static void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << "reserve check failed on line " << where.line() << '\n';
        std::exit(1);
    }
}

int main(int argc, char** argv) {
    // Tagged error atoms are assigned by the Ebi module, independently of
    // the numeric statuses returned by the runtime's C API.
    check(argc == 5);
    const int enomem = std::stoi(argv[1]), limit = std::stoi(argv[2]);
    const int gapEnomem = std::stoi(argv[3]), gapLimit = std::stoi(argv[4]);
    constexpr uint64_t maxAllocation = 1 << 26;
    ebi_rt_context* ctx{};
    check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 8, maxAllocation) == EBI_RT_OK);
    auto stats = [&] {
        ebi_rt_stats s{};
        check(ebi_rt_v1_stats(&s, ctx) == EBI_RT_OK);
        return s;
    };
    auto call = [&](auto reserve, uint64_t n, int status, uint64_t expectedBytes) {
        const auto before = stats();
        __int128 result = -1;
        check(reserve(&result, ctx, n) == status);
        check(result == (status ? -1 : __int128(n) + 1));
        const auto after = stats();
        check(after.quota == before.quota && after.charged_bytes == before.charged_bytes);
        check(after.live_handles == before.live_handles &&
              after.active_bytes == before.active_bytes);
        check(after.active_blocks == before.active_blocks);
        check(after.zeroed_bytes == before.zeroed_bytes + expectedBytes);
        check(after.allocations == before.allocations + (status == 0));
        check(after.releases == before.releases + (status == 0));
        check(after.implicit_drops == before.implicit_drops + (status == 0));
        check(after.explicit_frees == before.explicit_frees && after.exit_reclaims == 0);
    };
    auto reserve = ebi_10_local_size_reserve_1;
    auto gap = ebi_14_local_size_gap_reserve_1;
    call(reserve, 7, 0, 8);
    ebi_rt_handle other{};
    constexpr uint8_t byte = 42;
    check(ebi_rt_v1_alloc(&other, ctx, 1) == EBI_RT_OK);
    check(ebi_rt_v1_write(ctx, other, 0, &byte, 1) == EBI_RT_OK);
    auto checkOther = [&] {
        ebi_rt_binary snapshot{};
        check(ebi_rt_v1_read(&snapshot, ctx, other, 0, 1) == EBI_RT_OK);
        check(snapshot.size == 1 && snapshot.data[0] == byte);
        ebi_rt_v1_release_binary(&snapshot);
    };
    call(reserve, 7, enomem, 0);
    checkOther();
    call(gap, 7, 0, 7);
    checkOther();
#ifdef EBI_RT_TESTING
    // A one-shot failed allocation must leave the unrelated live byte intact.
    check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_ALLOC, EBI_RT_ENOMEM) == EBI_RT_OK);
    call(reserve, 6, enomem, 0);
    checkOther();
    check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_ALLOC, EBI_RT_SYSTEM_LIMIT) == EBI_RT_OK);
    call(reserve, 6, limit, 0);
    checkOther();
    call(reserve, 6, 0, 7);
    checkOther();
    std::cout << "PASS one-shot allocation faults, preserved contents and quota recovery\n";
    constexpr unsigned extra = 1;
#else
    constexpr unsigned extra = 0;
#endif
    check(ebi_rt_v1_free(ctx, other) == EBI_RT_OK);
    call(reserve, 7, 0, 8);
    check(ebi_rt_v1_set_quota(ctx, 0) == EBI_RT_OK);
    call(reserve, 0, enomem, 0);
    call(gap, 0, 0, 0);
    call(reserve, maxAllocation, limit, 0);
    call(gap, maxAllocation, gapEnomem, 0);
    call(gap, maxAllocation + 1, gapLimit, 0);
    const auto final = stats();
    check(!final.live_handles && !final.charged_bytes && !final.active_blocks);
    check(final.allocations == 5 + extra && final.releases == 5 + extra);
    check(final.explicit_frees == 1 && final.implicit_drops == 4 + extra);
    ebi_rt_v1_context_destroy(ctx);
    std::cout << "PASS LLVM capacities 8 and 7, preserved 42, drops and zero live handles\n";
}
