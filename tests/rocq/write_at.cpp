// Observe Ebi's writes and cleanup at the runtime boundary. The wrappers
// always call the library, including for the injected failures.
#include "ebi_runtime.h"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <string_view>
#include <vector>

using Context = ebi_rt_context;
using Handle = ebi_rt_handle;
using Binary = ebi_rt_binary;
using Bytes = std::vector<int>; // -1 means the byte cannot be read.

extern "C" {
int32_t ebi_8_write_at_run_2(Binary*, Context*, uint64_t, const uint8_t*, uint64_t);
int32_t ebi_8_write_at_probe_3(Binary*, Context*, uint64_t, const uint8_t*, uint64_t, uint64_t);
#ifdef EBI_CHECKED_PROBE
int32_t ebi_8_write_at_set_3(Handle*, Context*, Handle, uint64_t, const uint8_t*, uint64_t);
#endif
int32_t __real_ebi_rt_v1_write(Context*, Handle, uint64_t, const uint8_t*, uint64_t);
int32_t __real_ebi_rt_v1_drop(Context*, Handle);
}

enum Entry { Run, Probe, Set };
enum Fault { None, WriteBounds, WriteTrap, ReadTrap, FreezeTrap, AllocFail, CoverageFail };
static constexpr uint8_t data[] = {0x83, 0, 0xff, 42, 3, 0xa1, 2, 8, 4};
static constexpr int32_t badarg = 2, match = 3, trap = 7, bounds = 18;

struct Trial {
    Entry entry;
    Fault fault;
    uint64_t offset, length, position;
    Bytes bytes;
    Handle owner{};
    uint64_t writes{}, drops{};
    int32_t writeStatus{-1};
};
static Trial trial;

static void check(bool ok, std::string_view reason = "Check failed",
                  std::source_location site = std::source_location::current()) {
    if (!ok) {
        std::cerr << reason << " at line " << site.line() << " for entry " << trial.entry
                  << " fault " << trial.fault << " capacity " << trial.bytes.size() << " offset "
                  << trial.offset << " length " << trial.length << " probe " << trial.position
                  << " writes " << trial.writes << " drops " << trial.drops << '\n';
        std::exit(1);
    }
}

// Inspect through checked, non-snapshotting operations. Check the capacity,
// the value of each readable byte and the exact coverage of every interval.
static void inspect(Context* ctx, Handle h, const Bytes& bytes) {
    for (size_t i = 0; i <= bytes.size(); ++i) {
        int32_t status = EBI_RT_OK;
        for (size_t end = i; end <= bytes.size(); ++end) {
            if (end > i && bytes[end - 1] < 0)
                status = EBI_RT_BADARG;
            check(ebi_rt_v1_check_range(ctx, h, i, end - i) == status);
        }
        if (i == 0)
            check(ebi_rt_v1_require_initialized(ctx, h) == status);
        uint8_t byte = 0xe3;
        auto actual = ebi_rt_v1_load_u8(&byte, ctx, h, i);
        if (i == bytes.size())
            check(actual == EBI_RT_BOUNDS && byte == 0xe3);
        else if (bytes[i] < 0)
            check(actual == EBI_RT_BADARG && byte == 0xe3);
        else
            check(actual == EBI_RT_OK && byte == bytes[i], "Unexpected byte");
    }
}

extern "C" int32_t __wrap_ebi_rt_v1_write(Context* ctx, Handle h, uint64_t offset, const uint8_t* p,
                                          uint64_t n) {
    auto& t = trial;
    if (!t.owner)
        t.owner = h;
    check(h == t.owner);
    ++t.writes;
    inspect(ctx, h, t.bytes);
    bool setup = t.entry == Probe && t.writes <= 2;
    auto intended = setup ? (t.writes == 1 ? 0 : 4) : t.offset;
    int32_t expected = EBI_RT_OK;
    if (setup) {
        check(n == 1 && p && p[0] == intended + 1);
    } else {
        check(n == t.length && (!n || p == data));
        // Widen before adding, independently of the runtime's bounds check.
        if (__uint128_t(intended) + n > t.bytes.size())
            expected = EBI_RT_BOUNDS;
#ifdef EBI_RT_TESTING
        if (t.fault == WriteBounds || t.fault == WriteTrap) {
            check(expected == EBI_RT_OK);
            expected = t.fault == WriteBounds ? EBI_RT_BOUNDS : EBI_RT_TRAP;
            check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_WRITE, expected) == EBI_RT_OK);
        }
#endif
    }
    auto status = __real_ebi_rt_v1_write(ctx, h, offset, p, n);
    check(status == expected);
    if (status == EBI_RT_OK && n)
        std::copy_n(p, n, t.bytes.begin() + intended);
    inspect(ctx, h, t.bytes);
    check(offset == intended);
    if (!setup) {
        t.writeStatus = status;
#ifdef EBI_RT_TESTING
        // Arm this only after the observer's own loads.
        if (t.fault == ReadTrap)
            check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_READ, EBI_RT_TRAP) == EBI_RT_OK);
#endif
    }
    return status;
}

extern "C" int32_t __wrap_ebi_rt_v1_drop(Context* ctx, Handle h) {
    check(h == trial.owner && ++trial.drops == 1);
    inspect(ctx, h, trial.bytes);
    auto status = __real_ebi_rt_v1_drop(ctx, h);
    check(status == EBI_RT_OK && ebi_rt_v1_check_range(ctx, h, 0, 0) == EBI_RT_CLOSED);
    return status;
}

static Handle seed(Context* ctx, const Bytes& bytes) {
    Handle h{};
    check(ebi_rt_v1_alloc_uninit(&h, ctx, bytes.size()) == EBI_RT_OK);
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] >= 0) {
            auto byte = static_cast<uint8_t>(bytes[i]);
            check(__real_ebi_rt_v1_write(ctx, h, i, &byte, 1) == EBI_RT_OK);
        }
    }
    return h;
}

static void exercise(Entry entry, uint64_t capacity, uint64_t offset, uint64_t n,
                     uint64_t position = 0, Fault fault = None) {
    trial = {entry, fault, offset, n, position, Bytes(capacity, entry == Run ? 0 : -1)};
    auto& t = trial;
    Context* ctx{};
    const Bytes neighbor = {0xc1, -1, 0xd2};
    check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, capacity + neighbor.size(), 32) ==
          EBI_RT_OK);
    auto separate = seed(ctx, neighbor);
    if (entry == Set) {
        if (capacity)
            t.bytes = {0x91, 0x92, -1, -1, -1, -1, -1, 0x97, 0x98};
        t.owner = seed(ctx, t.bytes);
    }
    ebi_rt_stats before{}, after{};
    check(ebi_rt_v1_stats(&before, ctx) == EBI_RT_OK);
#ifdef EBI_RT_TESTING
    if (fault == AllocFail)
        check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_ALLOC, EBI_RT_ENOMEM) == EBI_RT_OK);
    if (fault == CoverageFail)
        check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_INIT_BITS, EBI_RT_ENOMEM) == EBI_RT_OK);
    if (fault == FreezeTrap)
        check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_FREEZE, EBI_RT_ENOMEM) == EBI_RT_OK);
    uint64_t original{};
    if (entry == Set)
        check(ebi_rt_test_storage(&original, ctx, t.owner) == EBI_RT_OK);
#endif

    Binary result{data, UINT64_MAX};
    Handle returned = UINT64_MAX;
    const auto* input = n ? data : nullptr;
    int32_t status;
#ifdef EBI_CHECKED_PROBE
    if (entry == Set)
        status = ebi_8_write_at_set_3(&returned, ctx, t.owner, offset, input, n);
    else
#endif
        if (entry == Run)
        status = ebi_8_write_at_run_2(&result, ctx, offset, input, n);
    else
        status = ebi_8_write_at_probe_3(&result, ctx, offset, input, n, position);

    bool acquired = fault != AllocFail && fault != CoverageFail;
    check(t.writes == (acquired ? entry == Probe ? 3 : 1 : 0));
    check((t.owner != 0) == acquired);
    int32_t expected = 0;
    if (!acquired || t.writeStatus == EBI_RT_BOUNDS)
        expected = match;
    else if (t.writeStatus == EBI_RT_TRAP || fault == FreezeTrap || fault == ReadTrap)
        expected = trap;
    else if (entry == Probe)
        expected = position >= capacity ? bounds : t.bytes[position] < 0 ? badarg : 0;
    check(status == expected, "Unexpected entry status");

    bool committed = t.writeStatus == EBI_RT_OK;
    bool frozen = entry == Run && committed;
    bool transferred = entry == Set && committed;
    check(t.drops == (acquired && !frozen && !transferred));
    check(ebi_rt_v1_stats(&after, ctx) == EBI_RT_OK);
    check(after.implicit_drops == t.drops && after.freezes == frozen && !after.explicit_frees);
    check(after.live_handles == 1u + transferred && after.active_blocks == after.live_handles);
    check(after.charged_bytes == neighbor.size() + (transferred ? capacity : 0) &&
          after.active_bytes == after.charged_bytes);
    check(after.allocations == before.allocations + (entry != Set && fault != AllocFail));
    check(after.zeroed_bytes == (entry == Run && acquired ? capacity : 0));
    uint64_t snapshot = !status && entry != Set ? (entry == Run ? capacity : 1) : 0;
    check(after.snapshots == (snapshot != 0));
    check(after.copied_bytes == before.copied_bytes + (entry == Probe && acquired ? 2 : 0) +
                                    (committed ? n : 0) + snapshot);

    if (snapshot) {
        check(result.data && result.size == snapshot);
        auto first = t.bytes.begin() + (entry == Run ? 0 : position);
        check(std::equal(result.data, result.data + snapshot, first));
        ebi_rt_v1_release_binary(&result);
    } else {
        check(result.data == data && result.size == UINT64_MAX);
    }
    if (transferred) {
        check(returned == t.owner);
        inspect(ctx, returned, t.bytes);
#ifdef EBI_RT_TESTING
        uint64_t storage{};
        check(ebi_rt_test_storage(&storage, ctx, returned) == EBI_RT_OK && storage == original);
#endif
        check(ebi_rt_v1_free(ctx, returned) == EBI_RT_OK);
    } else {
        check(returned == UINT64_MAX);
    }
    if (acquired)
        check(ebi_rt_v1_require_initialized(ctx, t.owner) == EBI_RT_CLOSED);
    inspect(ctx, separate, neighbor);
    check(ebi_rt_v1_free(ctx, separate) == EBI_RT_OK);
    check(ebi_rt_v1_stats(&after, ctx) == EBI_RT_OK);
    check(!after.live_handles && !after.active_blocks && !after.charged_bytes &&
          !after.active_bytes && !after.exit_reclaims && after.allocations == after.releases);
    ebi_rt_v1_context_destroy(ctx);
    std::cout << entry << ' ' << fault << ' ' << capacity << ' ' << offset << ' ' << n << ' '
              << position << ' ' << t.writeStatus << ' ' << status << ' ' << t.drops << ' '
              << after.freezes << ' ' << after.snapshots << ' ' << after.copied_bytes << '\n';
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--sample") {
        exercise(Run, 4, 2, 2);
        exercise(Run, 4, 3, 2);
        return 0;
    }
    constexpr uint64_t offsets[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, UINT64_MAX - 1, UINT64_MAX};
    constexpr uint64_t positions[] = {0, 1, 2, 3, 4, 5, UINT64_MAX};
    for (auto offset : offsets) {
        for (uint64_t n = 0; n <= sizeof(data); ++n) {
            exercise(Run, 4, offset, n);
            for (auto p : positions)
                exercise(Probe, 5, offset, n, p);
#ifdef EBI_CHECKED_PROBE
            exercise(Set, 9, offset, n);
            exercise(Set, 0, offset, n);
#endif
        }
    }
#ifdef EBI_RT_TESTING
    for (auto fault : {WriteBounds, WriteTrap}) {
        exercise(Run, 4, 1, 2, 0, fault);
        exercise(Probe, 5, 1, 2, 1, fault);
#ifdef EBI_CHECKED_PROBE
        exercise(Set, 9, 1, 7, 0, fault);
#endif
    }
    exercise(Run, 4, 1, 2, 0, AllocFail);
    exercise(Probe, 5, 1, 2, 1, CoverageFail);
    exercise(Run, 4, 1, 2, 0, FreezeTrap);
    exercise(Probe, 5, 1, 2, 1, ReadTrap);
#endif
}
