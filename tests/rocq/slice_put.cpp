// Exercise the generated caller and the checked entry using real runtime handles.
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
using Binary = ebi_rt_binary;
using Handle = ebi_rt_handle;
using Size = uint64_t;
using Byte = uint8_t;
using Status = int32_t;
using Bytes = std::vector<int>; // A negative byte is an uninitialized position.

extern "C" {
Status ebi_9_slice_put_run_4(Binary*, Context*, Size, Size, Size, Byte);
#ifdef EBI_CHECKED_PROBE
Status ebi_9_slice_put_put_5(uint32_t*, Context*, Handle, Size, Size, Size, Byte);
#endif
decltype(ebi_rt_v1_alloc) __real_ebi_rt_v1_alloc;
decltype(ebi_rt_v1_check_range) __real_ebi_rt_v1_check_range;
decltype(ebi_rt_v1_write) __real_ebi_rt_v1_write;
decltype(ebi_rt_v1_drop) __real_ebi_rt_v1_drop;
decltype(ebi_rt_v1_freeze) __real_ebi_rt_v1_freeze;
}

namespace {
constexpr uint32_t marker = 0x1a3fcd02, ok = 17;
constexpr Status bounds = 16, badarg = 2, match = 3, trap = 7;
constexpr Byte tag = 197;
enum Input { Local, Full, Partial, Blank, Empty };
// Values 1 through 7 inject the corresponding runtime status at the store.
constexpr Status shortQuota = 8, allocFault = 9, freezeFault = 10;
struct Trial {
    Input input;
    Size offset, count, index;
    Byte value;
    Status fault;
    Bytes bytes;
    Handle owner{};
    Size storage{};
    Status range{-1}, write{-1};
    unsigned drops{}, freezes{}, transfers{};
};
Trial t;
bool observing{};

void check(bool valid, const char* why = "slice check failed",
           std::source_location at = std::source_location::current()) {
    if (!valid) {
        std::cerr << why << " at line " << at.line() << " input " << t.input << " offset "
                  << t.offset << " count " << t.count << " index " << t.index << " fault "
                  << t.fault << '\n';
        std::exit(1);
    }
}

ebi_rt_stats stats(Context* ctx) {
    ebi_rt_stats s{};
    check(!ebi_rt_v1_stats(&s, ctx));
    return s;
}

Handle seed(Context* ctx, const Bytes& bytes) {
    Handle h{};
    check(!ebi_rt_v1_alloc_uninit(&h, ctx, bytes.size()));
    for (Size i = 0; i < bytes.size(); ++i)
        if (bytes[i] >= 0) {
            Byte value = bytes[i];
            check(!__real_ebi_rt_v1_write(ctx, h, i, &value, 1));
        }
    return h;
}

void inspect(Context* ctx, Handle h, const Bytes& bytes) {
    for (Size i = 0; i <= bytes.size(); ++i) {
        Status expected = EBI_RT_OK;
        for (Size end = i; end <= bytes.size(); ++end) {
            if (end > i && bytes[end - 1] < 0)
                expected = EBI_RT_BADARG;
            check(__real_ebi_rt_v1_check_range(ctx, h, i, end - i) == expected,
                  "wrong initialized range");
        }
        Byte value = tag;
        auto status = ebi_rt_v1_load_u8(&value, ctx, h, i);
        if (i == bytes.size())
            check(status == EBI_RT_BOUNDS && value == tag);
        else if (bytes[i] < 0)
            check(status == EBI_RT_BADARG && value == tag);
        else
            check(!status && value == bytes[i], "wrong buffer contents");
    }
}

#ifdef EBI_RT_TESTING
Size storage(Context* ctx, Handle h) {
    Size id{};
    check(!ebi_rt_test_storage(&id, ctx, h) && id);
    return id;
}
#endif

void owner(Context* ctx, Handle h) {
    check(h && h == t.owner && !t.drops && !t.freezes, "wrong owner or lifetime");
    const auto s = stats(ctx);
    check(s.live_handles == 2 && s.active_blocks == 2 && s.active_bytes == s.quota &&
          s.charged_bytes == s.quota);
#ifdef EBI_RT_TESTING
    check(t.storage == storage(ctx, h), "changed backing storage");
#endif
}
} // namespace

extern "C" Status __wrap_ebi_rt_v1_alloc(Handle* out, Context* ctx, Size n) {
    check(observing && t.input == Local && !t.owner && n == 5);
    auto status = __real_ebi_rt_v1_alloc(out, ctx, n);
    if (!status) {
        t.owner = *out;
#ifdef EBI_RT_TESTING
        t.storage = storage(ctx, *out);
#endif
        owner(ctx, *out);
    }
    return status;
}

extern "C" Status __wrap_ebi_rt_v1_check_range(Context* ctx, Handle h, Size offset, Size n) {
    if (!observing)
        return __real_ebi_rt_v1_check_range(ctx, h, offset, n);
    owner(ctx, h);
    check(t.range == -1 && offset == t.offset && n == t.count, "wrong range operands");
    t.range = __real_ebi_rt_v1_check_range(ctx, h, offset, n);
    return t.range;
}

extern "C" Status __wrap_ebi_rt_v1_write(Context* ctx, Handle h, Size offset, const Byte* data,
                                         Size n) {
    if (!observing)
        return __real_ebi_rt_v1_write(ctx, h, offset, data, n);
    owner(ctx, h);
    check(!t.range && t.index < t.count && t.write == -1, "unexpected write");
    check(offset == __uint128_t(t.offset) + t.index && offset < t.bytes.size() && n == 1 && data &&
              *data == t.value,
          "wrong write operands");
    inspect(ctx, h, t.bytes);
    t.write = __real_ebi_rt_v1_write(ctx, h, offset, data, n);
    if (!t.write)
        t.bytes[offset] = t.value;
    inspect(ctx, h, t.bytes);
    return t.write;
}

extern "C" Status __wrap_ebi_rt_v1_drop(Context* ctx, Handle h) {
    check(observing && t.input == Local);
    owner(ctx, h);
    inspect(ctx, h, t.bytes);
    ++t.drops;
    return __real_ebi_rt_v1_drop(ctx, h);
}

extern "C" Status __wrap_ebi_rt_v1_freeze(Binary* out, Context* ctx, Handle h) {
    check(observing && t.input == Local);
    owner(ctx, h);
    inspect(ctx, h, t.bytes);
    ++t.freezes;
    return __real_ebi_rt_v1_freeze(out, ctx, h);
}

namespace {
#ifdef EBI_CHECKED_PROBE
void reclaim(Context* ctx) {
    owner(ctx, t.owner);
    inspect(ctx, t.owner, t.bytes);
    Handle blocked{};
    check(ebi_rt_v1_alloc_uninit(&blocked, ctx, 1) == EBI_RT_ENOMEM && !blocked);
    // Restore a one-byte range if necessary, then lend the same generation
    // again. Only its caller may release it.
    auto next = t.bytes;
    uint32_t payload = marker;
    if (!next.empty()) {
        check(!__real_ebi_rt_v1_write(ctx, t.owner, 0, &tag, 1));
        check(!ebi_9_slice_put_put_5(&payload, ctx, t.owner, 0, 1, 0, 0x3e) && payload == ok);
        next[0] = 0x3e;
    } else {
        check(ebi_9_slice_put_put_5(&payload, ctx, t.owner, 0, 0, 0, 0x3e) == bounds &&
              payload == marker);
    }
    owner(ctx, t.owner);
    inspect(ctx, t.owner, next);
    check(!ebi_rt_v1_free(ctx, t.owner));

    Handle replacement{};
    check(!ebi_rt_v1_alloc_uninit(&replacement, ctx, next.size()) && replacement != t.owner);
    payload = marker;
    check(ebi_9_slice_put_put_5(&payload, ctx, t.owner, 0, next.size(), 0, 1) == 9 &&
          payload == marker);
    inspect(ctx, replacement, Bytes(next.size(), -1));
    check(!ebi_rt_v1_free(ctx, replacement));
}

void invalidHandles() {
    Context *a{}, *b{};
    check(!ebi_rt_v1_context_create(&a, EBI_RT_ABI_V1, 2, 2));
    check(!ebi_rt_v1_context_create(&b, EBI_RT_ABI_V1, 2, 2));
    const auto x = seed(a, {1, 2}), y = seed(b, {3, 4});
    uint32_t result = marker;
    check(ebi_9_slice_put_put_5(&result, a, 0, 0, 1, 0, 255) == badarg && result == marker);
    check(ebi_9_slice_put_put_5(&result, a, y, 0, 1, 0, 255) == 8 && result == marker);
    inspect(a, x, {1, 2});
    inspect(b, y, {3, 4});
    check(!ebi_rt_v1_free(a, x) && !ebi_rt_v1_free(b, y));
    ebi_rt_v1_context_destroy(a);
    ebi_rt_v1_context_destroy(b);
}
#endif

void exercise(Input input, Size offset, Size count, Size index, Byte value, Status fault = 0) {
    static const Bytes buffers[]{
        Bytes(5, 0), {0x81, 3, 0, 8, 0xfe}, {13, 17, -1, 23, 29, -1}, Bytes(5, -1), {}};
    static const Bytes separate{0x8e, -1, 0xce};
    t = {input, offset, count, index, value, fault, buffers[input]};
    const auto capacity = t.bytes.size();
    const bool local = input == Local;
    const Size quota = capacity + separate.size() - (fault == shortQuota);
    Context* ctx{};
    check(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 32));
    auto other = seed(ctx, separate);
    if (!local)
        t.owner = seed(ctx, t.bytes);
    const auto before = stats(ctx);
    const Status injected = fault < shortQuota ? fault : 0;
#ifdef EBI_RT_TESTING
    const auto neighbor = storage(ctx, other);
    if (!local) {
        t.storage = storage(ctx, t.owner);
        check(t.storage != neighbor);
    }
    if (injected)
        check(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_WRITE, injected));
    if (fault == allocFault)
        check(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_ALLOC, EBI_RT_ENOMEM));
    if (fault == freezeFault)
        check(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_FREEZE, EBI_RT_ENOMEM));
    check(!ebi_rt_test_before_bytes(ctx, EBI_RT_TEST_WRITE, [](void*) { ++t.transfers; }, nullptr));
#endif

    // Derive the expected checks from the original input, before the call
    // can initialize a hole or translate the relative index.
    const bool acquired = fault != shortQuota && fault != allocFault;
    const auto end = __uint128_t(offset) + count;
    const bool fits = end <= capacity;
    const bool readable = fits && std::all_of(t.bytes.begin() + offset, t.bytes.begin() + Size(end),
                                              [](int byte) { return byte >= 0; });
    const bool store = acquired && readable && index < count;
    const Status range = !acquired || end > UINT64_MAX ? -1
                         : !fits                       ? EBI_RT_BOUNDS
                         : readable                    ? EBI_RT_OK
                                                       : EBI_RT_BADARG;
    const Status errors[]{0, 11, 12, bounds, badarg, 8, 9, trap};
    Status expected{};
    if (!acquired)
        expected = match;
    else if (!fits)
        expected = bounds;
    else if (!readable)
        expected = badarg;
    else if (index >= count)
        expected = bounds;
    else
        expected = errors[injected];
    // run/4 ignores a returned bounds tag and still freezes its buffer.
    if (local && expected == bounds)
        expected = 0;
    if (fault == freezeFault)
        expected = trap;

    Binary result{&tag, UINT64_MAX};
    uint32_t payload = marker;
    Status status{};
    observing = true;
#ifdef EBI_CHECKED_PROBE
    if (!local)
        status = ebi_9_slice_put_put_5(&payload, ctx, t.owner, offset, count, index, value);
    else
#endif
        status = ebi_9_slice_put_run_4(&result, ctx, offset, count, index, value);
    observing = false;
    check(t.range == range && t.write == (store ? injected : -1), "wrong range or write status");
    check(status == expected, "wrong entry status");
    check(payload == (!local && !status ? ok : marker), "wrong checked result slot");
    const bool committed = store && !injected;
    const bool dropped = local && store && injected && injected != EBI_RT_BOUNDS;
    const bool frozen = local && acquired && !dropped;
    const bool snapshot = local && !status;
    const auto after = stats(ctx);
    check(t.drops == dropped && t.freezes == frozen);
    check(after.quota == quota && after.charged_bytes == before.charged_bytes &&
          after.active_bytes == before.active_bytes &&
          after.active_blocks == before.active_blocks &&
          after.live_handles == before.live_handles && !after.explicit_frees);
    check(after.allocations == before.allocations + (local && acquired) &&
          after.releases == before.releases + (local && acquired) &&
          after.implicit_drops == dropped && after.freezes == frozen &&
          after.snapshots == snapshot && after.zeroed_bytes == (local && acquired ? capacity : 0) &&
          after.copied_bytes == before.copied_bytes + committed + (snapshot ? capacity : 0));
    if (snapshot) {
        check(result.size == capacity && result.data &&
              std::equal(t.bytes.begin(), t.bytes.end(), result.data));
        ebi_rt_v1_release_binary(&result);
    } else
        check(result.data == &tag && result.size == UINT64_MAX, "changed binary result slot");
    if (local && acquired)
        check(ebi_rt_v1_require_initialized(ctx, t.owner) == EBI_RT_CLOSED);
#ifdef EBI_RT_TESTING
    check(t.transfers == committed && storage(ctx, other) == neighbor);
    // An invalid selection or index must leave the write fault pending.
    if (injected && !store)
        check(__real_ebi_rt_v1_write(ctx, other, 0, &tag, 1) == injected && !t.transfers);
#endif
#ifdef EBI_CHECKED_PROBE
    if (!local)
        reclaim(ctx);
#endif
    inspect(ctx, other, separate);
    check(!ebi_rt_v1_free(ctx, other));
    const auto final = stats(ctx);
    check(!final.live_handles && !final.active_blocks && !final.active_bytes &&
          !final.charged_bytes && !final.exit_reclaims && final.allocations == final.releases &&
          final.explicit_frees == (local ? 1u : 3u) && final.implicit_drops == dropped);
    ebi_rt_v1_context_destroy(ctx);
    std::cout << input << ' ' << fault << ' ' << offset << ' ' << count << ' ' << index << ' '
              << unsigned(value) << ' ' << t.range << ' ' << t.write << ' ' << status << ' '
              << t.drops << ' ' << t.freezes << ' ' << after.snapshots << ' '
              << after.copied_bytes - before.copied_bytes << ' ' << after.charged_bytes << '\n';
}
} // namespace

int main() {
    constexpr Size positions[]{0, 1, 2, 3, 4, 5, 6, 7, Size(1) << 63, UINT64_MAX - 1, UINT64_MAX};
    for (auto input : {Local, Full, Partial, Blank, Empty}) {
#ifndef EBI_CHECKED_PROBE
        if (input != Local)
            continue;
#endif
        for (auto offset : positions)
            for (auto count : positions)
                for (auto index : positions)
                    exercise(input, offset, count, index, 255);
        for (Byte byte : {0, 127, 128})
            exercise(input, 3, 2, 1, byte);
#ifdef EBI_RT_TESTING
        for (Status fault = EBI_RT_ENOMEM; fault <= EBI_RT_TRAP; ++fault) {
            exercise(input, 0, 2, 1, 183, fault);
            exercise(input, 1, 2, 0, 183, fault);
            exercise(input, 1, 2, 2, 183, fault);
            exercise(input, 2, 5, 0, 183, fault);
            exercise(input, 5, 0, 0, 183, fault);
            exercise(input, UINT64_MAX, 1, 0, 183, fault);
        }
#endif
    }
    exercise(Local, 2, 3, 1, 149, shortQuota);
#ifdef EBI_RT_TESTING
    exercise(Local, 2, 3, 1, 149, allocFault);
    exercise(Local, 2, 3, 1, 149, freezeFault);
    exercise(Local, 5, 1, 0, 149, freezeFault);
#endif
#ifdef EBI_CHECKED_PROBE
    invalidHandles();
#endif
}
