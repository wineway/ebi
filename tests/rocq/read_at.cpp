// Compare the checked read-only helper with calls from an ordinary Ebi
// owner. Keep snapshots alive across writes, releases and process exit.
#include "ebi_runtime.h"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <source_location>

using Context = ebi_rt_context;
using Handle = ebi_rt_handle;
using Binary = ebi_rt_binary;
using Size = uint64_t;

extern "C" {
int32_t ebi_7_read_at_run_3(Binary*, Context*, const uint8_t*, Size, Size, Size);
#ifdef EBI_CHECKED_PROBE
int32_t ebi_7_read_at_fetch_3(Binary*, Context*, Handle, Size, Size);
#endif
}

namespace {
constexpr std::array<uint8_t, 8> bytes{0, 3, 255, 99, 83, 1, 0, 101};
constexpr int32_t badarg = 2, trap = 7, closed = 9, enomem = 11, bounds = 16;
enum Input { Local, Full, Partial, Empty };
struct Case {
    Input input;
    Size offset;
    Size length;
    int32_t fault;
};

void check(bool ok, const Case& t, std::source_location loc = std::source_location::current()) {
    if (!ok) {
        std::cerr << "read failed at line " << loc.line() << " input " << t.input << " offset "
                  << t.offset << " length " << t.length << " fault " << t.fault << '\n';
        std::exit(1);
    }
}

void exercise(const Case& t) {
    const bool local = t.input == Local;
    Size capacity = t.input == Empty ? 0 : bytes.size();
    auto readable = [&](Size i) {
        return t.input != Partial || (i != 2 && i != 5);
    };
    int32_t expected = 0;
    if (t.offset > capacity || t.length > capacity - t.offset)
        expected = bounds;
    else {
        for (Size i = 0; i < t.length; ++i)
            if (!readable(t.offset + i))
                expected = badarg;
        if (!expected && t.fault)
            expected = t.fault == EBI_RT_ENOMEM ? enomem : trap;
    }

    Context* ctx{};
    check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 9, 16) == EBI_RT_OK, t);
    Handle neighbor{}, owner{};
    const uint8_t marker = 0x9b;
    check(ebi_rt_v1_alloc(&neighbor, ctx, 1) == EBI_RT_OK, t);
    check(ebi_rt_v1_write(ctx, neighbor, 0, &marker, 1) == EBI_RT_OK, t);
    if (!local) {
        check(ebi_rt_v1_alloc_uninit(&owner, ctx, capacity) == EBI_RT_OK, t);
        for (Size i = 0; i < capacity; ++i)
            if (readable(i))
                check(ebi_rt_v1_write(ctx, owner, i, &bytes[i], 1) == EBI_RT_OK, t);
    }
    ebi_rt_stats before{}, after{};
    check(ebi_rt_v1_stats(&before, ctx) == EBI_RT_OK, t);
#ifdef EBI_RT_TESTING
    uint64_t original{};
    if (!local)
        check(ebi_rt_test_storage(&original, ctx, owner) == EBI_RT_OK, t);
    if (t.fault)
        check(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_READ, t.fault) == EBI_RT_OK, t);
#endif
    Binary result{&marker, UINT64_MAX};
    int32_t status{};
#ifdef EBI_CHECKED_PROBE
    if (!local)
        status = ebi_7_read_at_fetch_3(&result, ctx, owner, t.offset, t.length);
    else
#endif
        status = ebi_7_read_at_run_3(&result, ctx, bytes.data(), capacity, t.offset, t.length);

    check(status == expected, t);
    if (status)
        check(result.data == &marker && result.size == UINT64_MAX, t);
    check(ebi_rt_v1_stats(&after, ctx) == EBI_RT_OK, t);
    check(after.charged_bytes == before.charged_bytes &&
              after.live_handles == before.live_handles &&
              after.active_bytes == before.active_bytes &&
              after.active_blocks == before.active_blocks,
          t);
    check(after.implicit_drops == before.implicit_drops + local && !after.explicit_frees &&
              after.allocations == before.allocations + local &&
              after.releases == before.releases + local,
          t);
    check(after.snapshots == before.snapshots + (status == 0) &&
              after.copied_bytes ==
                  before.copied_bytes + (local ? capacity : 0) + (status ? 0 : t.length),
          t);
    uint8_t actual{};
    check(ebi_rt_v1_load_u8(&actual, ctx, neighbor, 0) == EBI_RT_OK && actual == marker, t);
#ifdef EBI_CHECKED_PROBE
    Binary other{};
    if (!local) {
#ifdef EBI_RT_TESTING
        uint64_t current{};
        check(ebi_rt_test_storage(&current, ctx, owner) == EBI_RT_OK && current == original, t);
#endif
        for (Size i = 0; i < capacity; ++i) {
            actual = marker;
            auto read = ebi_rt_v1_load_u8(&actual, ctx, owner, i);
            check(read == (readable(i) ? EBI_RT_OK : EBI_RT_BADARG), t);
            check(actual == (readable(i) ? bytes[i] : marker), t);
        }
        if (!status) {
            check(ebi_7_read_at_fetch_3(&other, ctx, owner, t.offset, t.length) == 0, t);
            check(!t.length || other.data != result.data, t);
        }
        if (capacity) {
            std::array<uint8_t, 8> changed{};
            changed.fill(0x44);
            check(ebi_rt_v1_write(ctx, owner, 0, changed.data(), capacity) == EBI_RT_OK, t);
        }
        check(ebi_rt_v1_free(ctx, owner) == EBI_RT_OK, t);
        // The retired generation cannot be reused even after another allocation.
        Handle replacement{};
        check(ebi_rt_v1_alloc(&replacement, ctx, capacity) == EBI_RT_OK && replacement != owner, t);
        Binary invalid{&marker, UINT64_MAX};
        check(ebi_7_read_at_fetch_3(&invalid, ctx, owner, 0, 0) == closed &&
                  invalid.data == &marker && invalid.size == UINT64_MAX,
              t);
        check(ebi_rt_v1_free(ctx, replacement) == EBI_RT_OK, t);
    }
#endif
    check(ebi_rt_v1_free(ctx, neighbor) == EBI_RT_OK, t);
    check(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK, t);
    ebi_rt_v1_context_destroy(ctx);
    auto release = [&](Binary& snapshot) {
        check(snapshot.size == t.length, t);
        check(!t.length || (snapshot.data && std::equal(snapshot.data, snapshot.data + t.length,
                                                        bytes.begin() + t.offset)),
              t);
        ebi_rt_v1_release_binary(&snapshot);
    };
    if (!status) {
        release(result);
#ifdef EBI_CHECKED_PROBE
        if (!local)
            release(other);
#endif
    }
    std::cout << t.input << ' ' << t.offset << ' ' << t.length << ' ' << t.fault << ' ' << status
              << ' ' << after.implicit_drops << ' ' << after.snapshots << ' ' << after.copied_bytes
              << '\n';
}
} // namespace

int main() {
    constexpr Size indices[]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, UINT64_MAX - 1, UINT64_MAX};
    for (auto input : {Local, Full, Partial, Empty}) {
#ifndef EBI_CHECKED_PROBE
        if (input != Local)
            continue;
#endif
        for (auto off : indices)
            for (auto n : indices)
                exercise({input, off, n, 0});
#ifdef EBI_RT_TESTING
        if (input != Empty) {
            exercise({input, 1, 1, EBI_RT_ENOMEM});
            exercise({input, 3, 2, EBI_RT_TRAP});
        }
#endif
    }
}
