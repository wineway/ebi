// Observe the ordinary owner and a checked call borrowing a host-owned buffer.
#include "ebi_runtime.h"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <vector>

using Context = ebi_rt_context;
using Handle = ebi_rt_handle;
using Binary = ebi_rt_binary;
using Size = uint64_t;
using Bytes = std::vector<int>; // A negative entry marks an uninitialized byte.

extern "C" {
int32_t ebi_9_write_mut_run_2(Binary*, Context*, Size, const uint8_t*, Size);
#ifdef EBI_CHECKED_PROBE
int32_t ebi_9_write_mut_put_3(uint32_t*, Context*, Handle, Size, const uint8_t*, Size);
#endif
int32_t __real_ebi_rt_v1_write(Context*, Handle, Size, const uint8_t*, Size);
int32_t __real_ebi_rt_v1_drop(Context*, Handle);
}

namespace {
constexpr uint8_t data[]{0xa2, 0, 0xff, 7, 0x12, 0, 0x60, 0xe4, 0x93};
constexpr uint32_t marker = 0xabcdef01, ok = 17;
constexpr int32_t match = 3, trap = 7, enomem = 11, bounds = 16;
enum Input { Local, Full, Partial, Blank, Empty };
enum Fault { None, ShortQuota, WriteTrap, WriteMemory, FreezeFailure, AllocFailure };

struct Trial {
    Input input;
    Fault fault;
    Size offset, length;
    Bytes bytes;
    Handle owner{};
    unsigned writes{}, drops{}, transfers{};
    int32_t status{-1};
};
Trial trial;
bool observing{};

void check(bool valid, const char* why = "write check failed",
           std::source_location at = std::source_location::current()) {
    if (!valid) {
        std::cerr << why << " at line " << at.line() << " input " << trial.input << " fault "
                  << trial.fault << " offset " << trial.offset << " length " << trial.length
                  << '\n';
        std::exit(1);
    }
}

Handle seed(Context* ctx, const Bytes& bytes) {
    Handle h{};
    check(ebi_rt_v1_alloc_uninit(&h, ctx, bytes.size()) == EBI_RT_OK);
    for (Size i = 0; i < bytes.size(); ++i)
        if (bytes[i] >= 0) {
            auto byte = static_cast<uint8_t>(bytes[i]);
            check(ebi_rt_v1_write(ctx, h, i, &byte, 1) == EBI_RT_OK);
        }
    return h;
}

// Query coverage separately from values. Zeroed backing storage cannot
// establish that the caller has initialized a gap.
void inspect(Context* ctx, Handle h, const Bytes& bytes) {
    for (Size i = 0; i <= bytes.size(); ++i) {
        int32_t range = EBI_RT_OK;
        for (Size end = i; end <= bytes.size(); ++end) {
            if (end > i && bytes[end - 1] < 0)
                range = EBI_RT_BADARG;
            check(ebi_rt_v1_check_range(ctx, h, i, end - i) == range);
        }
        if (!i)
            check(ebi_rt_v1_require_initialized(ctx, h) == range);
        uint8_t byte = 0xb9;
        auto status = ebi_rt_v1_load_u8(&byte, ctx, h, i);
        if (i == bytes.size())
            check(status == EBI_RT_BOUNDS && byte == 0xb9);
        else if (bytes[i] < 0)
            check(status == EBI_RT_BADARG && byte == 0xb9);
        else
            check(status == EBI_RT_OK && byte == bytes[i], "wrong buffer contents");
    }
}

ebi_rt_stats stats(Context* ctx) {
    ebi_rt_stats out{};
    check(ebi_rt_v1_stats(&out, ctx) == EBI_RT_OK);
    return out;
}

#ifdef EBI_RT_TESTING
Size storage(Context* ctx, Handle h) {
    Size id{};
    check(ebi_rt_test_storage(&id, ctx, h) == EBI_RT_OK);
    return id;
}
#endif
} // namespace

// Forward the actual operands unchanged. Observe before the ordinary caller
// can freeze the owner on return or drop it during exception propagation.
extern "C" int32_t __wrap_ebi_rt_v1_write(Context* ctx, Handle h, Size offset, const uint8_t* src,
                                          Size n) {
    if (!observing)
        return __real_ebi_rt_v1_write(ctx, h, offset, src, n);
    auto& t = trial;
    if (t.input == Local)
        t.owner = h;
    check(++t.writes == 1 && h == t.owner, "wrong write count or owner");
    check(offset == t.offset && n == t.length && (!n || (src && std::equal(src, src + n, data))),
          "wrong write operands");
    inspect(ctx, h, t.bytes);
#ifdef EBI_RT_TESTING
    auto original = storage(ctx, h);
#endif
    t.status = __real_ebi_rt_v1_write(ctx, h, offset, src, n);
    if (t.status == EBI_RT_OK) {
        check(__uint128_t(offset) + n <= t.bytes.size());
        std::copy_n(data, n, t.bytes.begin() + offset);
    }
    inspect(ctx, h, t.bytes);
#ifdef EBI_RT_TESTING
    check(storage(ctx, h) == original);
#endif
    return t.status;
}

extern "C" int32_t __wrap_ebi_rt_v1_drop(Context* ctx, Handle h) {
    check(observing && trial.input == Local && h == trial.owner && ++trial.drops == 1,
          "unexpected destructor");
    inspect(ctx, h, trial.bytes);
    return __real_ebi_rt_v1_drop(ctx, h);
}

namespace {
#ifdef EBI_CHECKED_PROBE
void reclaim(Context* ctx) {
    constexpr int32_t closed = 9;
    const auto& t = trial;
    auto capacity = t.bytes.size();
    inspect(ctx, t.owner, t.bytes);
    Handle blocked{};
    check(ebi_rt_v1_alloc(&blocked, ctx, 1) == EBI_RT_ENOMEM && !blocked);
    // The same holder may lend this generation again on every exit.
    uint32_t result = marker;
    check(ebi_9_write_mut_put_3(&result, ctx, t.owner, 0, data, capacity) == 0 && result == ok);
    inspect(ctx, t.owner, Bytes(data, data + capacity));
    check(ebi_rt_v1_free(ctx, t.owner) == EBI_RT_OK);
    Handle next{};
    check(ebi_rt_v1_alloc_uninit(&next, ctx, capacity) == EBI_RT_OK && next != t.owner);
    result = marker;
    check(ebi_9_write_mut_put_3(&result, ctx, t.owner, 0, data, capacity) == closed);
    check(result == marker);
    inspect(ctx, next, Bytes(capacity, -1));
    check(ebi_rt_v1_free(ctx, next) == EBI_RT_OK);
}
#endif

void exercise(Input input, Fault fault, Size offset, Size n) {
    const bool local = input == Local;
    const Bytes neighbor{0x8e, -1, 0xce};
    trial = {input, fault, offset, n, Bytes(5, 0)};
    auto& t = trial;
    if (input == Full)
        t.bytes = {0x81, 1, 2, 3, 0xfe};
    if (input == Partial)
        t.bytes = {0x82, -1, -1, 0x85, -1, 0x87, -1, 0x89};
    if (input == Blank)
        t.bytes.assign(5, -1);
    if (input == Empty)
        t.bytes.clear();
    const Size capacity = t.bytes.size();
    const Size quota = capacity + neighbor.size() - (fault == ShortQuota);
    Context* ctx{};
    check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 32) == EBI_RT_OK);
    Handle other = seed(ctx, neighbor);
    if (!local)
        t.owner = seed(ctx, t.bytes);

    const auto before = stats(ctx);
    const int32_t injected = fault == WriteTrap     ? EBI_RT_TRAP
                             : fault == WriteMemory ? EBI_RT_ENOMEM
                                                    : EBI_RT_OK;
#ifdef EBI_RT_TESTING
    auto original = local ? 0 : storage(ctx, t.owner);
    auto separate = storage(ctx, other);
    check(original != separate);
    if (injected)
        check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_WRITE, injected) == EBI_RT_OK);
    if (fault == AllocFailure)
        check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_ALLOC, EBI_RT_ENOMEM) == EBI_RT_OK);
    if (fault == FreezeFailure)
        check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_FREEZE, EBI_RT_ENOMEM) == EBI_RT_OK);
    check(ebi_rt_test_before_bytes(
              ctx, EBI_RT_TEST_WRITE, [](void*) { ++trial.transfers; }, nullptr) == EBI_RT_OK);
#endif
    Binary result{data, UINT64_MAX};
    uint32_t atom = marker;
    const auto* bytes = n ? data : nullptr;
    int32_t status{};
    observing = true;
#ifdef EBI_CHECKED_PROBE
    if (!local)
        status = ebi_9_write_mut_put_3(&atom, ctx, t.owner, offset, bytes, n);
    else
#endif
        status = ebi_9_write_mut_run_2(&result, ctx, offset, bytes, n);
    observing = false;

    const bool acquired = fault != ShortQuota && fault != AllocFailure;
    const bool outside = __uint128_t(offset) + n > capacity;
    const auto raw = !acquired ? -1 : outside ? EBI_RT_BOUNDS : injected;
    check(t.writes == acquired && t.status == raw);
    // The ordinary caller discards the returned bounds error and freezes
    // its original buffer. A storage exception unwinds that owner instead.
    int32_t expected{};
    if (!acquired)
        expected = match;
    else if (raw == EBI_RT_TRAP || fault == FreezeFailure)
        expected = trap;
    else if (raw == EBI_RT_ENOMEM)
        expected = enomem;
    else if (!local && outside)
        expected = bounds;
    check(status == expected, "wrong entry status");
    check(atom == (!local && !status ? ok : marker));
    const bool committed = raw == EBI_RT_OK;
    const bool dropped = local && (raw == EBI_RT_TRAP || raw == EBI_RT_ENOMEM);
    const bool frozen = local && acquired && !dropped;
    const bool snapshot = local && !status;
    check(t.drops == dropped);
    const auto after = stats(ctx);
    check(before.charged_bytes == neighbor.size() + (local ? 0 : capacity));
    check(before.live_handles == (local ? 1u : 2u));
    check(after.quota == quota && after.charged_bytes == before.charged_bytes &&
          after.live_handles == before.live_handles && after.active_bytes == before.active_bytes &&
          after.active_blocks == before.active_blocks);
    check(after.allocations == before.allocations + (acquired && local) &&
          after.releases == before.releases + (acquired && local) &&
          after.implicit_drops == dropped && !after.explicit_frees && after.freezes == frozen);
    check(after.zeroed_bytes == (acquired && local ? capacity : 0) && after.snapshots == snapshot &&
          after.copied_bytes ==
              before.copied_bytes + (committed ? n : 0) + (snapshot ? capacity : 0));
    if (snapshot) {
        check(result.data && result.size == capacity &&
              std::equal(t.bytes.begin(), t.bytes.end(), result.data));
        ebi_rt_v1_release_binary(&result);
    } else
        check(result.data == data && result.size == UINT64_MAX);
    if (local && acquired)
        check(ebi_rt_v1_require_initialized(ctx, t.owner) == EBI_RT_CLOSED);
#ifdef EBI_RT_TESTING
    check(t.transfers == committed);
    check(storage(ctx, other) == separate);
    if (!local)
        check(storage(ctx, t.owner) == original);
    // An invalid range must leave the one-shot storage fault pending.
    if (injected && outside) {
        check(ebi_rt_v1_write(ctx, other, 0, data, 1) == injected);
        check(!t.transfers);
    }
#endif
#ifdef EBI_CHECKED_PROBE
    if (!local)
        reclaim(ctx);
#endif
    inspect(ctx, other, neighbor);
    check(ebi_rt_v1_free(ctx, other) == EBI_RT_OK);
    const auto final = stats(ctx);
    check(!final.live_handles && !final.active_blocks && !final.active_bytes &&
          !final.charged_bytes && !final.exit_reclaims && final.allocations == final.releases);
    check(final.explicit_frees == (local ? 1u : 3u) && final.implicit_drops == dropped);
    ebi_rt_v1_context_destroy(ctx);
    std::cout << input << ' ' << fault << ' ' << capacity << ' ' << offset << ' ' << n << ' '
              << t.writes << ' ' << t.status << ' ' << status << ' ' << t.drops << ' '
              << after.freezes << ' ' << after.snapshots << ' ' << after.copied_bytes << ' '
              << after.charged_bytes << ' ' << after.live_handles << '\n';
}
} // namespace

int main() {
    constexpr Size high = Size(1) << 63;
    constexpr Size offsets[]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, high, UINT64_MAX - 1, UINT64_MAX};
    for (auto input : {Local, Full, Partial, Blank, Empty}) {
#ifndef EBI_CHECKED_PROBE
        if (input != Local)
            continue;
#endif
        for (auto offset : offsets)
            for (Size n = 0; n <= sizeof(data); ++n) {
                exercise(input, None, offset, n);
#ifdef EBI_RT_TESTING
                exercise(input, WriteTrap, offset, n);
                exercise(input, WriteMemory, offset, n);
#endif
            }
    }
    exercise(Local, ShortQuota, 2, 3);
#ifdef EBI_RT_TESTING
    exercise(Local, AllocFailure, 2, 3);
    exercise(Local, FreezeFailure, 2, 3);
    exercise(Local, FreezeFailure, 5, 1);
#endif
}
