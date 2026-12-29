#include "ebi_runtime_test.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <latch>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {
using Handle = ebi_rt_handle;
using Context = ebi_rt_context;
using Bytes = std::vector<uint8_t>;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::cerr << __func__ << ':' << __LINE__ << ": " #condition " failed\n";               \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)
#define OK(call) CHECK((call) == EBI_RT_OK)

struct Owner {
    Context* ctx = nullptr;
    explicit Owner(uint64_t quota, uint64_t limit = UINT64_MAX) {
        OK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, limit));
    }
    Owner(const Owner&) = delete;
    Owner& operator=(const Owner&) = delete;
    ~Owner() { ebi_rt_v1_context_destroy(ctx); }
    operator Context*() const { return ctx; }
};

ebi_rt_stats stats(Context* ctx) {
    ebi_rt_stats s{};
    OK(ebi_rt_v1_stats(&s, ctx));
    return s;
}

void idle(Context* ctx) {
    auto s = stats(ctx);
    CHECK(!s.live_handles && !s.charged_bytes && !s.active_blocks && !s.active_bytes);
    CHECK(s.allocations == s.releases);
}

std::ofstream events;
void record(const char* name, int32_t status, Context* ctx, uint32_t point = 0) {
    auto s = stats(ctx);
    events << "{\"case\":\"" << name
           << "\",\"status\":" << (status < 0 ? "null" : std::to_string(status))
           << ",\"fault_point\":" << point << ",\"live_handles\":" << s.live_handles
           << ",\"charged_bytes\":" << s.charged_bytes << ",\"active_bytes\":" << s.active_bytes
           << ",\"active_blocks\":" << s.active_blocks << ",\"allocations\":" << s.allocations
           << ",\"releases\":" << s.releases << ",\"copied_bytes\":" << s.copied_bytes
           << ",\"zeroed_bytes\":" << s.zeroed_bytes << ",\"chunks\":" << s.chunks
           << ",\"snapshots\":" << s.snapshots << ",\"implicit_drops\":" << s.implicit_drops
           << ",\"freezes\":" << s.freezes << ",\"exit_reclaims\":" << s.exit_reclaims << "}\n";
}

void expect(ebi_rt_binary snapshot, const Bytes& bytes) {
    CHECK(snapshot.size == bytes.size());
    if (snapshot.size)
        CHECK(std::equal(bytes.begin(), bytes.end(), snapshot.data));
    ebi_rt_v1_release_binary(&snapshot);
    CHECK(snapshot.data == nullptr && snapshot.size == 0);
}

void contents(Context* ctx, Handle h, const Bytes& bytes) {
    ebi_rt_binary result{};
    OK(ebi_rt_v1_read(&result, ctx, h, 0, bytes.size()));
    expect(result, bytes);
}

void quota() {
    CHECK(ebi_rt_abi_version() == EBI_RT_ABI_V1);
    Context* invalid = nullptr;
    CHECK(ebi_rt_v1_context_create(&invalid, 2, 1, 1) == EBI_RT_ABI_MISMATCH);
    CHECK(!invalid);
    CHECK(ebi_rt_v1_context_create(nullptr, 1, 1, 1) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_context_exit(nullptr) == EBI_RT_BADARG);
    ebi_rt_v1_context_destroy(nullptr);
    Owner a(1, 4), b(1, 4);
    Handle x = 11, y = 22;
    CHECK(ebi_rt_v1_alloc(nullptr, a, 1) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stats(nullptr, a) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_alloc(&x, a, 5) == EBI_RT_SYSTEM_LIMIT);
    CHECK(ebi_rt_v1_alloc(&x, a, 2) == EBI_RT_ENOMEM);
    CHECK(x == 11);
    OK(ebi_rt_v1_alloc(&x, a, 1));
    OK(ebi_rt_v1_alloc(&y, b, 1));
    CHECK(x != y && stats(a).charged_bytes == 1 && stats(b).charged_bytes == 1);
    CHECK(ebi_rt_v1_set_quota(a, 0) == EBI_RT_BADARG);
    OK(ebi_rt_v1_drop(a, x));
    OK(ebi_rt_v1_drop(a, x));
    OK(ebi_rt_v1_alloc(&x, a, 1));
    CHECK(stats(a).implicit_drops == 1);
    record("probe_drop", EBI_RT_OK, a);
    Handle keep = x;
    auto status = ebi_rt_v1_alloc(&keep, a, 1);
    CHECK(status == EBI_RT_ENOMEM && keep == x && stats(a).live_handles == 1);
    record("probe_keep", status, a);
    OK(ebi_rt_v1_free(a, keep));
    OK(ebi_rt_v1_free(b, y));
    OK(ebi_rt_v1_set_quota(a, 0));
    OK(ebi_rt_v1_alloc(&x, a, 0));
    OK(ebi_rt_v1_free(a, x));
    idle(a);
    idle(b);
    Owner unlimited(UINT64_MAX);
    CHECK(ebi_rt_v1_alloc(&x, unlimited, UINT64_MAX) == EBI_RT_SYSTEM_LIMIT);
}

void boundaries() {
    for (size_t n : {0, 1, 4, 63, 64, 65, 256, 257, 4096, 131075}) {
        ebi_rt_binary frozen{}, saved{};
        Bytes data(n);
        for (size_t i = 0; i < n; ++i)
            data[i] = uint8_t((i * 79 + 31) & 255);
        {
            Owner p(2 * n);
            Handle a, b;
            OK(ebi_rt_v1_alloc(&a, p, n));
            OK(ebi_rt_v1_alloc(&b, p, n));
            CHECK(stats(p).zeroed_bytes == 2 * n);
            if (n > 131072)
                CHECK(stats(p).chunks == 6);
            contents(p, a, Bytes(n));
            OK(ebi_rt_v1_write(p, a, n, nullptr, 0));
            OK(ebi_rt_v1_write(p, a, 0, data.data(), n));
            OK(ebi_rt_v1_read(&saved, p, a, 0, n));
            OK(ebi_rt_v1_copy(p, a, 0, b, 0, n));
            OK(ebi_rt_v1_copy(p, a, n, b, n, 0));
            CHECK(ebi_rt_v1_copy(p, a, 0, a, n, 0) == EBI_RT_BADARG);
            if (n >= 4)
                CHECK(ebi_rt_v1_copy(p, a, 0, a, 2, 2) == EBI_RT_BADARG);
            const uint8_t extra[] = {1, 2};
            CHECK(ebi_rt_v1_write(p, a, n ? n - 1 : 0, extra, 2) == EBI_RT_BOUNDS);
            CHECK(ebi_rt_v1_write(p, a, UINT64_MAX, extra, 1) == EBI_RT_BOUNDS);
            CHECK(ebi_rt_v1_write(p, a, n + 1, nullptr, 1) == EBI_RT_BADARG);
            CHECK(ebi_rt_v1_copy(p, a, n, b, 0, 1) == EBI_RT_BOUNDS);
            CHECK(ebi_rt_v1_copy(p, a, 0, b, n, 1) == EBI_RT_BOUNDS);
            CHECK(ebi_rt_v1_copy(p, a, 1, b, 1, UINT64_MAX) == EBI_RT_BOUNDS);
            contents(p, a, data);
            contents(p, b, data);
            ebi_rt_binary empty{extra, 91};
            CHECK(ebi_rt_v1_read(&empty, p, a, n + 1, 0) == EBI_RT_BOUNDS);
            CHECK(ebi_rt_v1_read(&empty, p, a, 0, UINT64_MAX) == EBI_RT_BOUNDS);
            CHECK(empty.data == extra && empty.size == 91);
            OK(ebi_rt_v1_read(&empty, p, a, n, 0));
            expect(empty, {});
            if (n)
                OK(ebi_rt_v1_write(p, a, 0, extra, 1));
            OK(ebi_rt_v1_free(p, a));
            OK(ebi_rt_v1_freeze(&frozen, p, b));
            CHECK(ebi_rt_v1_free(p, b) == EBI_RT_CLOSED);
            CHECK(stats(p).explicit_frees == 1 && stats(p).freezes == 1);
            idle(p);
        }
        // Both immutable results outlive their original owner and storage.
        expect(saved, data);
        expect(frozen, data);
    }
}

void priorities() {
    Owner a(8), b(8);
    Handle x, y;
    OK(ebi_rt_v1_alloc(&x, a, 4));
    OK(ebi_rt_v1_alloc(&y, b, 4));
    CHECK(ebi_rt_v1_read(nullptr, a, 0, 0, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_write(a, x + 4, 0, nullptr, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_write(a, y, UINT64_MAX, nullptr, 1) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_copy(a, y, 0, UINT64_MAX, 0, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_freeze(nullptr, a, x) == EBI_RT_BADARG);
    OK(ebi_rt_v1_free(a, x));
    CHECK(ebi_rt_v1_free(a, x) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_write(a, x, UINT64_MAX, nullptr, 1) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_free(b, x) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_copy(a, x, 0, y, 0, 0) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_copy(a, y, 0, x, 0, 0) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_copy(a, x, 0, 0, 0, 0) == EBI_RT_BADARG);
    Handle replacement;
    OK(ebi_rt_v1_alloc(&replacement, a, 4));
    CHECK(replacement != x);
    CHECK(ebi_rt_v1_copy(a, x, 1, replacement, UINT64_MAX, 10) == EBI_RT_CLOSED);
    contents(a, replacement, Bytes(4));
    OK(ebi_rt_v1_free(a, replacement));
    OK(ebi_rt_v1_free(b, y));
    idle(a);
    idle(b);
}

void arenas() {
    Owner p(12);
    Handle outer, inner, left, right, zero;
    OK(ebi_rt_v1_arena_open(&outer, p, 8));
    OK(ebi_rt_v1_arena_open(&inner, p, 4));
    CHECK(ebi_rt_v1_alloc(&left, p, 1) == EBI_RT_ENOMEM);
    OK(ebi_rt_v1_arena_alloc(&left, p, outer, 4));
    CHECK(ebi_rt_v1_arena_alloc(&right, p, outer, 5) == EBI_RT_ENOMEM);
    for (auto point : {EBI_RT_TEST_ARENA_ALLOC, EBI_RT_TEST_PUBLISH}) {
        OK(ebi_rt_test_fail_next(p, point, EBI_RT_ENOMEM));
        right = 19;
        CHECK(ebi_rt_v1_arena_alloc(&right, p, outer, 4) == EBI_RT_ENOMEM && right == 19);
        CHECK(stats(p).live_handles == 3);
    }
    OK(ebi_rt_v1_arena_alloc(&right, p, outer, 4));
    OK(ebi_rt_v1_arena_alloc(&zero, p, outer, 0));
    CHECK(stats(p).charged_bytes == 12 && stats(p).active_blocks == 2);
    const Bytes data{4, 3, 2, 1};
    OK(ebi_rt_v1_write(p, left, 0, data.data(), data.size()));
    contents(p, right, Bytes(4));
    OK(ebi_rt_v1_copy(p, left, 1, right, 2, 2));
    contents(p, right, {0, 0, 3, 2});
    CHECK(ebi_rt_v1_free(p, left) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_free(p, outer) == EBI_RT_BADARG);
    ebi_rt_binary result{};
    CHECK(ebi_rt_v1_freeze(&result, p, right) == EBI_RT_BADARG);
    Handle inside;
    OK(ebi_rt_v1_arena_alloc(&inside, p, inner, 4));
    OK(ebi_rt_v1_copy(p, left, 0, inside, 0, 4));
    OK(ebi_rt_v1_read(&result, p, inside, 0, 4));
    OK(ebi_rt_v1_arena_close(p, inner));
    CHECK(ebi_rt_v1_write(p, inside, 0, nullptr, 0) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_arena_close(p, inner) == EBI_RT_CLOSED);
    CHECK(stats(p).charged_bytes == 8);
    contents(p, left, data);
    record("nested_arena", EBI_RT_OK, p);
    OK(ebi_rt_v1_arena_close(p, outer));
    for (auto h : {left, right, zero})
        CHECK(ebi_rt_v1_write(p, h, 0, nullptr, 0) == EBI_RT_CLOSED);
    CHECK(stats(p).arena_closes == 2);
    idle(p);
    expect(result, data);
}

void gap(Context* ctx, Handle h, uint64_t offset, uint64_t n) {
    const uint8_t sentinel = 1;
    ebi_rt_binary out{&sentinel, 9};
    auto before = stats(ctx);
    CHECK(ebi_rt_v1_check_range(ctx, h, offset, n) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_read(&out, ctx, h, offset, n) == EBI_RT_BADARG);
    auto after = stats(ctx);
    CHECK(out.data == &sentinel && out.size == 9 && after.snapshots == before.snapshots &&
          after.copied_bytes == before.copied_bytes && after.chunks == before.chunks);
}

void rawRanges() {
    for (size_t n : {0, 1, 8, 63, 64, 65, 129, 65535, 65536, 65537, 131075}) {
        Owner p(3 * n);
        Handle raw, arena, zero, child;
        OK(ebi_rt_v1_alloc_uninit(&raw, p, n));
        CHECK(!stats(p).zeroed_bytes && !stats(p).chunks && stats(p).charged_bytes == n);
        OK(ebi_rt_v1_arena_open(&arena, p, 2 * n));
        auto opened = stats(p);
        OK(ebi_rt_v1_arena_alloc(&zero, p, arena, n));
        OK(ebi_rt_v1_arena_alloc_uninit(&child, p, arena, n));
        CHECK(raw != child && child != zero);
        CHECK(stats(p).charged_bytes == 3 * n && stats(p).allocations == 2);
        CHECK(opened.zeroed_bytes == 2 * n && stats(p).zeroed_bytes == opened.zeroed_bytes &&
              stats(p).chunks == opened.chunks);
        OK(ebi_rt_v1_require_initialized(p, zero));
        CHECK(ebi_rt_v1_require_initialized(p, arena) == EBI_RT_BADARG);
        OK(ebi_rt_v1_copy(p, child, n, raw, n, 0));
        ebi_rt_binary out{};
        for (auto h : {raw, child}) {
            OK(ebi_rt_v1_write(p, h, n, nullptr, 0));
            OK(ebi_rt_v1_check_range(p, h, n, 0));
            CHECK(ebi_rt_v1_check_range(p, h, n + 1, 0) == EBI_RT_BOUNDS);
            CHECK(ebi_rt_v1_check_range(p, h, 0, UINT64_MAX) == EBI_RT_BOUNDS);
            uint8_t byte = 229;
            CHECK(ebi_rt_v1_load_u8(&byte, p, h, n) == EBI_RT_BOUNDS && byte == 229);
            OK(ebi_rt_v1_read(&out, p, h, n, 0));
            expect(out, {});
            CHECK(ebi_rt_v1_read(&out, p, h, n + 1, 0) == EBI_RT_BOUNDS);
            CHECK(ebi_rt_v1_read(&out, p, h, 0, UINT64_MAX) == EBI_RT_BOUNDS);
            if (n) {
                gap(p, h, 0, n);
                CHECK(ebi_rt_v1_require_initialized(p, h) == EBI_RT_BADARG);
            }
        }

        Bytes data(n);
        for (size_t i = 0; i < n; ++i)
            data[i] = uint8_t(17 * i + 123);
        if (n) {
            // Leave one byte uninitialized, including gaps on either side
            // of 64-bit bitmap words and the 64 KiB transfer boundary.
            const auto mid = n / 2;
            OK(ebi_rt_v1_write(p, raw, mid + 1, data.data() + mid + 1, n - mid - 1));
            OK(ebi_rt_v1_write(p, raw, 0, data.data(), mid));
            OK(ebi_rt_v1_write(p, raw, 0, data.data(), mid));
            gap(p, raw, mid, 1);
            gap(p, raw, 0, n);
            if (n >= 8) {
                // Both ends are readable, the middle must also be checked.
                gap(p, raw, 1, n - 2);
                CHECK(ebi_rt_v1_copy(p, raw, mid - 1, zero, 0, 3) == EBI_RT_BADARG);
            }
            CHECK(ebi_rt_v1_copy(p, raw, 0, zero, 1, n) == EBI_RT_BOUNDS);
            CHECK(ebi_rt_v1_copy(p, raw, 0, zero, 0, n) == EBI_RT_BADARG);
            CHECK(ebi_rt_v1_copy(p, raw, 0, child, 0, n) == EBI_RT_BADARG);
            gap(p, child, 0, 1);
            OK(ebi_rt_v1_copy(p, raw, 0, child, 0, mid));
            OK(ebi_rt_v1_copy(p, raw, mid + 1, child, mid + 1, n - mid - 1));
            gap(p, child, mid, 1);
            OK(ebi_rt_v1_check_range(p, child, 0, mid));
            OK(ebi_rt_v1_check_range(p, child, mid + 1, n - mid - 1));
            CHECK(ebi_rt_v1_require_initialized(p, child) == EBI_RT_BADARG);
            OK(ebi_rt_v1_write(p, raw, mid, data.data() + mid, 1));
            OK(ebi_rt_v1_copy(p, raw, mid, child, mid, 1));
        }
        OK(ebi_rt_v1_require_initialized(p, raw));
        OK(ebi_rt_v1_require_initialized(p, child));
        contents(p, child, data);
        contents(p, zero, Bytes(n));
        CHECK(ebi_rt_v1_free(p, child) == EBI_RT_BADARG);
        CHECK(ebi_rt_v1_freeze(&out, p, child) == EBI_RT_BADARG);
        OK(ebi_rt_v1_arena_close(p, arena));
        CHECK(ebi_rt_v1_require_initialized(p, child) == EBI_RT_CLOSED);
        OK(ebi_rt_v1_freeze(&out, p, raw));
        expect(out, data);
        idle(p);
        record("raw_ranges", EBI_RT_OK, p);
    }
}

void borrowedBytes() {
    Owner p(16), other(16);
    Handle raw, arena, left, child;
    OK(ebi_rt_v1_alloc_uninit(&raw, p, 4));
    OK(ebi_rt_v1_arena_open(&arena, p, 12));
    OK(ebi_rt_v1_arena_alloc(&left, p, arena, 8));
    OK(ebi_rt_v1_arena_alloc_uninit(&child, p, arena, 4));
    const uint8_t bytes[] = {43, 255};
    OK(ebi_rt_v1_write(p, raw, 1, bytes, 2));
    OK(ebi_rt_v1_copy(p, raw, 1, child, 1, 2));
    auto before = stats(p);
    uint8_t out = 77;
    CHECK(ebi_rt_v1_check_range(p, arena, 0, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_load_u8(&out, p, arena, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_check_range(nullptr, raw, 0, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_load_u8(&out, nullptr, raw, 1) == EBI_RT_BADARG);
    for (auto h : {raw, child}) {
        CHECK(ebi_rt_v1_check_range(other, h, UINT64_MAX, 4) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_load_u8(&out, other, h, UINT64_MAX) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_load_u8(nullptr, p, h, UINT64_MAX) == EBI_RT_BADARG);
        CHECK(ebi_rt_v1_check_range(p, h, UINT64_MAX, 2) == EBI_RT_BOUNDS);
        CHECK(ebi_rt_v1_check_range(p, h, 2, UINT64_MAX) == EBI_RT_BOUNDS);
        CHECK(ebi_rt_v1_load_u8(&out, p, h, UINT64_MAX) == EBI_RT_BOUNDS);
        OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_READ, EBI_RT_TRAP));
        OK(ebi_rt_v1_check_range(p, h, 0, 0));
        CHECK(ebi_rt_v1_check_range(p, h, 0, 3) == EBI_RT_BADARG);
        CHECK(ebi_rt_v1_check_range(p, h, 1, 3) == EBI_RT_BADARG);
        CHECK(ebi_rt_v1_load_u8(&out, p, h, 0) == EBI_RT_BADARG);
        CHECK(ebi_rt_v1_load_u8(&out, p, h, 3) == EBI_RT_BADARG);
        // An exact slice succeeds without reading either byte or taking a
        // snapshot. The first actual byte access still sees the injected fault.
        OK(ebi_rt_v1_check_range(p, h, 1, 2));
        CHECK(ebi_rt_v1_load_u8(&out, p, h, 1) == EBI_RT_TRAP && out == 77);
        OK(ebi_rt_v1_load_u8(&out, p, h, 1));
        CHECK(out == bytes[0]);
        OK(ebi_rt_v1_load_u8(&out, p, h, 2));
        CHECK(out == bytes[1]);
        out = 77;
    }
    OK(ebi_rt_v1_check_range(p, left, 0, 8));
    OK(ebi_rt_v1_load_u8(&out, p, left, 7));
    CHECK(out == 0);
    auto after = stats(p);
    CHECK(before.allocations == after.allocations && before.snapshots == after.snapshots &&
          before.copied_bytes == after.copied_bytes && before.chunks == after.chunks);
    OK(ebi_rt_v1_arena_close(p, arena));
    OK(ebi_rt_v1_free(p, raw));
    Handle replacement;
    OK(ebi_rt_v1_alloc(&replacement, p, 4));
    for (auto h : {raw, child}) {
        CHECK(ebi_rt_v1_check_range(p, h, 1, 2) == EBI_RT_CLOSED);
        CHECK(ebi_rt_v1_load_u8(&out, p, h, 1) == EBI_RT_CLOSED && out == 0);
    }
    OK(ebi_rt_v1_context_exit(p));
    CHECK(ebi_rt_v1_check_range(p, replacement, 0, 0) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_load_u8(&out, p, replacement, 0) == EBI_RT_CLOSED);
    idle(p);
    record("borrowed_bytes", EBI_RT_OK, p);
}

void rawFailures() {
    Owner p(8, 8), other(8);
    Handle raw = 29, arena, child = 71;
    CHECK(ebi_rt_v1_alloc_uninit(nullptr, p, 1) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_alloc_uninit(&raw, p, 9) == EBI_RT_SYSTEM_LIMIT);
    CHECK(ebi_rt_v1_require_initialized(p, 0) == EBI_RT_BADARG);
    for (auto point : {EBI_RT_TEST_ALLOC, EBI_RT_TEST_INIT_BITS, EBI_RT_TEST_PUBLISH}) {
        OK(ebi_rt_test_fail_next(p, point, EBI_RT_ENOMEM));
        CHECK(ebi_rt_v1_alloc_uninit(&raw, p, 4) == EBI_RT_ENOMEM && raw == 29);
        CHECK(!stats(p).zeroed_bytes);
        idle(p);
    }
    OK(ebi_rt_v1_alloc_uninit(&raw, p, 4));
    CHECK(ebi_rt_v1_require_initialized(other, raw) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_alloc_uninit(&child, p, 5) == EBI_RT_ENOMEM);
    OK(ebi_rt_v1_arena_open(&arena, p, 4));
    CHECK(ebi_rt_v1_arena_alloc_uninit(&child, p, arena, 5) == EBI_RT_ENOMEM);
    for (auto point : {EBI_RT_TEST_ARENA_ALLOC, EBI_RT_TEST_INIT_BITS, EBI_RT_TEST_PUBLISH}) {
        OK(ebi_rt_test_fail_next(p, point, EBI_RT_ENOMEM));
        CHECK(ebi_rt_v1_arena_alloc_uninit(&child, p, arena, 4) == EBI_RT_ENOMEM && child == 71);
        CHECK(stats(p).live_handles == 2 && stats(p).charged_bytes == 8);
    }
    OK(ebi_rt_v1_arena_alloc_uninit(&child, p, arena, 4));
    CHECK(stats(p).zeroed_bytes == 4);
    const uint8_t data[] = {1, 2, 3, 4};
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_WRITE, EBI_RT_TRAP));
    CHECK(ebi_rt_v1_write(p, raw, 1, data, 4) == EBI_RT_BOUNDS);
    CHECK(ebi_rt_v1_write(p, raw, 0, data, 4) == EBI_RT_TRAP);
    gap(p, raw, 1, 1);
    OK(ebi_rt_v1_write(p, raw, 1, data, 2));
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_COPY, EBI_RT_ENOMEM));
    CHECK(ebi_rt_v1_copy(p, raw, 0, child, 0, 2) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_copy(p, raw, 1, child, 0, 2) == EBI_RT_ENOMEM);
    gap(p, child, 0, 1);
    OK(ebi_rt_v1_copy(p, raw, 1, child, 0, 2));
    CHECK(ebi_rt_v1_copy(p, raw, 2, child, 1, 2) == EBI_RT_BADARG);
    gap(p, child, 2, 1);
    ebi_rt_binary out{data, 19};
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_FREEZE, EBI_RT_ENOMEM));
    CHECK(ebi_rt_v1_freeze(nullptr, p, raw) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_freeze(&out, p, raw) == EBI_RT_BADARG);
    CHECK(out.data == data && out.size == 19 && !stats(p).snapshots);
    CHECK(ebi_rt_v1_require_initialized(p, raw) == EBI_RT_CLOSED);
    OK(ebi_rt_v1_drop(p, raw));
    CHECK(stats(p).freezes == 1 && !stats(p).implicit_drops);
    OK(ebi_rt_v1_read(&out, p, child, 0, 2));
    expect(out, {1, 2});
    Handle next;
    OK(ebi_rt_v1_alloc_uninit(&next, p, 4));
    CHECK(next != raw);
    gap(p, next, 1, 2);
    // The previous gap was rejected before attempting snapshot allocation.
    // A complete buffer now reaches the fault and is still consumed once.
    OK(ebi_rt_v1_write(p, next, 0, data, 4));
    out = {data, 19};
    CHECK(ebi_rt_v1_freeze(&out, p, next) == EBI_RT_TRAP);
    CHECK(out.data == data && out.size == 19 && stats(p).freezes == 2);
    CHECK(ebi_rt_v1_free(p, next) == EBI_RT_CLOSED);
    OK(ebi_rt_v1_alloc_uninit(&next, p, 4));
    OK(ebi_rt_v1_context_exit(p));
    CHECK(stats(p).exit_reclaims == 2);
    idle(p);
    record("raw_failures", EBI_RT_OK, p);
}

void typedCells() {
    constexpr ebi_rt_cell_type byte{EBI_RT_CELL_ABI, 1, 1, "u8", "1"};
    constexpr ebi_rt_cell_type word{EBI_RT_CELL_ABI, 4, 4, "u32", "4"};
    constexpr ebi_rt_cell_type pair{EBI_RT_CELL_ABI, 4, 8,
                                    "record.64656d6f.73616d706c65.746167.636f756e74", "(14)"};
    struct Pair {
        uint8_t tag;
        uint32_t count;
    };
    static_assert(sizeof(Pair) == 8 && offsetof(Pair, count) == 4);
    Pair first{1, 41}, second{255, UINT32_MAX};
    Pair saved{7, 7}, current{8, 8};
    Handle a = 123, b = 456;
    Owner tiny(0, 3), other(32), p(8);
    CHECK(ebi_rt_v1_cell_alloc(&a, tiny, &word, &first.count) == EBI_RT_SYSTEM_LIMIT);
    CHECK(ebi_rt_v1_cell_alloc(&a, tiny, &byte, &first.tag) == EBI_RT_ENOMEM);
    CHECK(ebi_rt_v1_cell_alloc(&a, p, &pair, nullptr) == EBI_RT_BADARG);
    for (auto point : {EBI_RT_TEST_ALLOC, EBI_RT_TEST_CELL_INIT, EBI_RT_TEST_PUBLISH}) {
        OK(ebi_rt_test_fail_next(p, point, EBI_RT_ENOMEM));
        CHECK(ebi_rt_v1_cell_alloc(&a, p, &pair, &first) == EBI_RT_ENOMEM);
        idle(p);
    }
    CHECK(a == 123);
    auto wrong = pair;
    wrong.version = EBI_RT_CELL_ABI - 1;
    CHECK(ebi_rt_v1_cell_alloc(&a, p, &wrong, &first) == EBI_RT_ABI_MISMATCH);
    wrong = pair;
    for (auto name : {"u32", "record.demo.sample", "record.67.66.61", "record.67.6.61.62",
                      "record.67.66.61.zz", "record..61.61.62"}) {
        wrong.identity = name;
        CHECK(ebi_rt_v1_cell_alloc(&a, p, &wrong, &first) == EBI_RT_BADARG);
    }
    wrong = word;
    wrong.identity = "u8";
    CHECK(ebi_rt_v1_cell_alloc(&a, p, &wrong, &first) == EBI_RT_BADARG);
    wrong = pair;
    wrong.size = 5; // Field widths alone omit three padding bytes.
    CHECK(ebi_rt_v1_cell_alloc(&a, p, &wrong, &first) == EBI_RT_BADARG);
    OK(ebi_rt_v1_alloc(&b, p, 1));
    CHECK(ebi_rt_v1_cell_alloc(&a, p, &pair, &first) == EBI_RT_ENOMEM);
    CHECK(ebi_rt_v1_cell_load(&saved, p, b, &byte) == EBI_RT_BADARG);
    OK(ebi_rt_v1_free(p, b));
    OK(ebi_rt_v1_cell_alloc(&a, p, &pair, &first));
    CHECK(ebi_rt_v1_require_initialized(p, a) == EBI_RT_BADARG);
    uint8_t outByte = 11;
    CHECK(ebi_rt_v1_check_range(p, a, 0, 1) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_load_u8(&outByte, p, a, 0) == EBI_RT_BADARG && outByte == 11);
    CHECK(ebi_rt_v1_alloc(&b, p, 1) == EBI_RT_ENOMEM);
    CHECK(stats(p).charged_bytes == 8 && stats(p).active_bytes == 8);
    CHECK(ebi_rt_v1_cell_free(other, a, &pair) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_cell_load(&saved, p, a, &word) == EBI_RT_BADARG);
    wrong = pair;
    wrong.identity = "record.64656d6f.6f74686572.746167.636f756e74";
    CHECK(ebi_rt_v1_cell_take(&saved, p, a, &wrong) == EBI_RT_BADARG);
    wrong = pair;
    wrong.shape = "(41)";
    CHECK(ebi_rt_v1_cell_store(p, a, &wrong, &second) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_free(p, a) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_write(p, a, 0, nullptr, 0) == EBI_RT_BADARG);
    ebi_rt_binary result{};
    CHECK(ebi_rt_v1_freeze(&result, p, a) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_read(&result, p, a, 0, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_copy(p, a, 0, a, 0, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_cell_store(p, a, &pair, nullptr) == EBI_RT_BADARG);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_CELL_STORE, EBI_RT_TRAP));
    CHECK(ebi_rt_v1_cell_store(p, a, &pair, &second) == EBI_RT_TRAP);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_CELL_LOAD, EBI_RT_TRAP));
    CHECK(ebi_rt_v1_cell_load(&saved, p, a, &pair) == EBI_RT_TRAP);
    CHECK(saved.tag == 7 && saved.count == 7);
    auto before = stats(p);
    OK(ebi_rt_v1_cell_load(&saved, p, a, &pair));
    OK(ebi_rt_v1_cell_store(p, a, &pair, &second));
    CHECK(stats(p).allocations == before.allocations);
    OK(ebi_rt_v1_cell_take(&current, p, a, &pair));
    CHECK(saved.tag == 1 && saved.count == 41 && current.tag == 255 && current.count == UINT32_MAX);
    CHECK(stats(p).copied_bytes - before.copied_bytes == 15);
    idle(p);
    OK(ebi_rt_v1_cell_alloc(&b, p, &word, &first.count));
    CHECK(a != b && ebi_rt_v1_cell_load(&saved, p, a, &pair) == EBI_RT_CLOSED);
    OK(ebi_rt_v1_drop(p, a));
    CHECK(stats(p).charged_bytes == 4);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_CELL_TAKE, EBI_RT_ENOMEM));
    CHECK(ebi_rt_v1_cell_take(&saved, p, b, &word) == EBI_RT_ENOMEM);
    CHECK(saved.tag == 1);
    CHECK(ebi_rt_v1_cell_free(p, b, &word) == EBI_RT_CLOSED);
    idle(p);
    OK(ebi_rt_v1_cell_alloc(&a, p, &byte, &first.tag));
    OK(ebi_rt_v1_cell_alloc(&b, p, &word, &second.count));
    OK(ebi_rt_v1_cell_free(p, a, &byte));
    OK(ebi_rt_v1_drop(p, b));
    OK(ebi_rt_v1_drop(p, b));
    idle(p);
    OK(ebi_rt_v1_cell_alloc(&b, p, &pair, &first));
    OK(ebi_rt_v1_context_exit(p));
    idle(p);
    ebi_rt_cell_stats counts{};
    OK(ebi_rt_v1_cell_stats(&counts, p));
    CHECK(counts.allocations == 5 && counts.takes == 2 && counts.stores == 1 && counts.loads == 1);
    CHECK(counts.drops == 1 && counts.frees == 1 && counts.exit_reclaims == 1);
    record("typed_cells", EBI_RT_OK, p);
}

// Exercise the byte image directly, independently of the LLVM producer.
void compositeCells() {
    // {a, u8, f32, array(2,u16)} | b | {c, f64}
    constexpr ebi_rt_cell_type sum{EBI_RT_CELL_ABI, 8, 24,
                                   "sum:t61.24_tuple:2.13_array.2.3_u16:a62.5_tuple:t63.5_tuple",
                                   "{(1f[2:2])()(d)}"};
    using Image = std::array<uint8_t, 24>;
    Image first, saved, next;
    first.fill(0xcd);
    first[0] = 0;
    first[8] = 17;
    uint32_t pi = 0x40490fdb;
    std::memcpy(first.data() + 12, &pi, sizeof(pi));
    uint16_t elements[] = {0x89ab, 0xcdef};
    std::memcpy(first.data() + 16, elements, sizeof(elements));
    Image expected{};
    expected[8] = 17;
    std::copy_n(first.begin() + 12, 8, expected.begin() + 12);

    Handle cell = 42;
    Owner over(0, 23), shortByOne(23), p(24);
    CHECK(ebi_rt_v1_cell_alloc(&cell, over, &sum, first.data()) == EBI_RT_SYSTEM_LIMIT);
    CHECK(ebi_rt_v1_cell_alloc(&cell, shortByOne, &sum, first.data()) == EBI_RT_ENOMEM);
    CHECK(cell == 42);
    idle(over);
    idle(shortByOne);
    OK(ebi_rt_v1_cell_alloc(&cell, p, &sum, first.data()));
    CHECK(stats(p).charged_bytes == 24 && stats(p).copied_bytes == 10);
    first.fill(0);
    saved.fill(0xff);
    OK(ebi_rt_v1_cell_load(saved.data(), p, cell, &sum));
    CHECK(saved == expected && stats(p).copied_bytes == 20);

    // Invalid input after an earlier changed field cannot partially commit.
    next = saved;
    next[8] = 255;
    for (uint32_t invalid : {0x7fc00000u, 0x7f800000u, 0xff800000u}) {
        std::memcpy(next.data() + 12, &invalid, sizeof(invalid));
        CHECK(ebi_rt_v1_cell_store(p, cell, &sum, next.data()) == EBI_RT_BADARG);
    }
    next[0] = 3;
    CHECK(ebi_rt_v1_cell_store(p, cell, &sum, next.data()) == EBI_RT_BADARG);
    auto other = sum;
    other.identity = "sum:t61.24_tuple:2.13_array.2.3_i16:a62.5_tuple:t63.5_tuple";
    other.shape = "{(1f[2:h])()(d)}";
    CHECK(ebi_rt_v1_cell_take(first.data(), p, cell, &other) == EBI_RT_BADARG);
    CHECK(stats(p).copied_bytes == 20 && stats(p).charged_bytes == 24);
    OK(ebi_rt_v1_cell_load(first.data(), p, cell, &sum));
    CHECK(first == expected);

    // A bare tag ignores every inactive byte, including nonfinite floats.
    next.fill(0xff);
    next[0] = 1;
    OK(ebi_rt_v1_cell_store(p, cell, &sum, next.data()));
    OK(ebi_rt_v1_cell_load(first.data(), p, cell, &sum));
    CHECK(first == Image{1} && stats(p).copied_bytes == 32);
    next[0] = 2;
    CHECK(ebi_rt_v1_cell_store(p, cell, &sum, next.data()) == EBI_RT_BADARG);
    uint64_t negativeZero = uint64_t{1} << 63;
    std::memcpy(next.data() + 8, &negativeZero, sizeof(negativeZero));
    OK(ebi_rt_v1_cell_store(p, cell, &sum, next.data()));
    OK(ebi_rt_v1_cell_take(first.data(), p, cell, &sum));
    Image last{2};
    std::memcpy(last.data() + 8, &negativeZero, sizeof(negativeZero));
    CHECK(saved == expected && first == last && stats(p).copied_bytes == 50);
    idle(p);

    // Reject inconsistent subtrees, repeated tags, malformed framing,
    // stale shapes, and counts that cannot be represented on the target.
    for (auto id : {"sum", "sum:t61.5_tuple:a62.5_tuple:t63.5_tuple",
                    "sum:t61.24_tuple:1.13_array.2.3_u16:a62.5_tuple:t63.5_tuple",
                    "sum:t61.24_tuple:2.13_array.3.3_u16:a62.5_tuple:t63.5_tuple",
                    "sum:t61.24_tuple:2.13_array.2.3_i16:a62.5_tuple:t63.5_tuple",
                    "sum:t61.24_tuple:2.13_array.2.3_u16:a61.5_tuple:t63.5_tuple",
                    "sum:t61.24_tuple:2.13_array.2.3_u16:a62.5_tuple:a63.5_tuple",
                    "sum:t61.24_tuple:2.13_array.2.3_u16:a62.5_tuple:t63.6_tuple",
                    "sum:t61.24_tuple:2.13_array.2.3_u16:a62.5_tuple:t63.5_tuple@"}) {
        auto invalid = sum;
        invalid.identity = id;
        CHECK(ebi_rt_v1_cell_alloc(&cell, p, &invalid, first.data()) == EBI_RT_BADARG);
    }
    for (auto shape :
         {"{(1f[2:2])()(d)}x", "{(1f[2:2])()d}", "!3:{(1f[2:2])()(d)}", "{(1f[2:i])()(d)}",
          "[9223372036854775808:2]", "[2:()]", "{(1f[02:2])()(d)}", "!32:{(1f[2:2])()(d)}"}) {
        auto invalid = sum;
        invalid.shape = shape;
        CHECK(ebi_rt_v1_cell_alloc(&cell, p, &invalid, first.data()) == EBI_RT_BADARG);
    }
    idle(p);
}

void arrayCells() {
    constexpr ebi_rt_cell_type floats{EBI_RT_CELL_ABI, 4, 12, "array.3.3_f32", "[3:f]"};
    std::array<uint32_t, 3> values{0x00000001u, 0x80000000u, 0x7f7fffffu};
    auto copy = values;
    Owner p(12);
    Handle cell{}, second{};
    OK(ebi_rt_v1_cell_alloc(&cell, p, &floats, values.data()));
    values[0] = 0;
    values[2] = 0x7fc00000u;
    CHECK(ebi_rt_v1_cell_store(p, cell, &floats, values.data()) == EBI_RT_BADARG);
    OK(ebi_rt_v1_cell_take(values.data(), p, cell, &floats));
    CHECK(values == copy && stats(p).copied_bytes == 24);
    idle(p);

    constexpr ebi_rt_cell_type empty{EBI_RT_CELL_ABI, 16, 0, "array.0.4_u128", "[0:Q]"};
    Owner zero(0, 0);
    OK(ebi_rt_v1_cell_alloc(&cell, zero, &empty, nullptr));
    OK(ebi_rt_v1_cell_alloc(&second, zero, &empty, nullptr));
    CHECK(cell != second && stats(zero).live_handles == 2 && !stats(zero).charged_bytes);
    OK(ebi_rt_v1_cell_load(nullptr, zero, cell, &empty));
    OK(ebi_rt_v1_cell_store(zero, cell, &empty, nullptr));
    OK(ebi_rt_v1_cell_take(nullptr, zero, cell, &empty));
    OK(ebi_rt_v1_cell_free(zero, second, &empty));
    CHECK(!stats(zero).copied_bytes);
    idle(zero);
}

template <typename Ordinal>
void cellOrdinals(unsigned count) {
    std::string shape = "{", identity = "sum";
    for (unsigned i = 0; i < count; ++i) {
        shape += "()";
        // Six decimal digits also form distinct three-byte hex spellings.
        identity += ":a" + std::to_string(100000 + i) + ".5_tuple";
    }
    shape += "}";
    constexpr unsigned width = sizeof(Ordinal);
    ebi_rt_cell_type type{EBI_RT_CELL_ABI, width, width, identity.c_str(), shape.c_str()};
    Owner p(width);
    Handle cell{};
    Ordinal last = count - 1, seen{};
    OK(ebi_rt_v1_cell_alloc(&cell, p, &type, &last));
    if (count <= std::numeric_limits<Ordinal>::max()) {
        Ordinal invalid = count;
        CHECK(ebi_rt_v1_cell_store(p, cell, &type, &invalid) == EBI_RT_BADARG);
    }
    OK(ebi_rt_v1_cell_take(&seen, p, cell, &type));
    CHECK(seen == last && stats(p).copied_bytes == 2 * width);
    idle(p);
}

void failures() {
    Owner p(8);
    Handle a = 42, b;
    for (auto point : {EBI_RT_TEST_ALLOC, EBI_RT_TEST_PUBLISH}) {
        OK(ebi_rt_test_fail_next(p, point, EBI_RT_ENOMEM));
        auto status = ebi_rt_v1_alloc(&a, p, 4);
        CHECK(status == EBI_RT_ENOMEM && a == 42);
        idle(p);
        record(point == EBI_RT_TEST_ALLOC ? "alloc_failure" : "publish_failure", status, p, point);
    }
    CHECK(stats(p).allocations == 1 && stats(p).implicit_drops == 0);
    OK(ebi_rt_v1_alloc(&a, p, 4));
    OK(ebi_rt_v1_alloc(&b, p, 4));
    const uint8_t bytes[] = {1, 2, 3, 4};
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_WRITE, EBI_RT_TRAP));
    CHECK(ebi_rt_v1_write(p, a, 1, bytes, 4) == EBI_RT_BOUNDS);
    auto write = ebi_rt_v1_write(p, a, 0, bytes, 4);
    CHECK(write == EBI_RT_TRAP);
    record("write_failure", write, p, EBI_RT_TEST_WRITE);
    contents(p, a, Bytes(4));
    OK(ebi_rt_v1_write(p, a, 0, bytes, 4));
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_COPY, EBI_RT_ENOMEM));
    auto copy = ebi_rt_v1_copy(p, a, 0, b, 0, 4);
    CHECK(copy == EBI_RT_ENOMEM);
    record("copy_failure", copy, p, EBI_RT_TEST_COPY);
    contents(p, b, Bytes(4));
    ebi_rt_binary result{bytes, 31};
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_READ, EBI_RT_ENOMEM));
    auto read = ebi_rt_v1_read(&result, p, a, 0, 4);
    CHECK(read == EBI_RT_ENOMEM && result.data == bytes && result.size == 31);
    record("read_failure", read, p, EBI_RT_TEST_READ);
    OK(ebi_rt_v1_drop(p, b));
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_FREEZE, EBI_RT_ENOMEM));
    auto freeze = ebi_rt_v1_freeze(&result, p, a);
    CHECK(freeze == EBI_RT_TRAP && result.data == bytes && result.size == 31);
    CHECK(ebi_rt_v1_free(p, a) == EBI_RT_CLOSED);
    OK(ebi_rt_v1_drop(p, a));
    idle(p);
    CHECK(stats(p).freezes == 1 && stats(p).implicit_drops == 1);
    record("freeze_failure", freeze, p, EBI_RT_TEST_FREEZE);

    // The administrative quota may change while zeroing unpublished storage.
    auto lower = [](void* opaque) {
        OK(ebi_rt_v1_set_quota(static_cast<Context*>(opaque), 0));
    };
    OK(ebi_rt_test_before_bytes(p, EBI_RT_TEST_ALLOC, lower, p.ctx));
    a = 19;
    auto status = ebi_rt_v1_arena_open(&a, p, 8);
    CHECK(status == EBI_RT_ENOMEM && a == 19);
    idle(p);
    record("quota_changed_before_publish", status, p, EBI_RT_TEST_ALLOC);
}

struct Gate {
    std::latch entered{1}, resume{1};
    static void wait(void* ptr) {
        auto& gate = *static_cast<Gate*>(ptr);
        gate.entered.count_down();
        gate.resume.wait();
    }
};

void inFlight(bool raw) {
    for (auto point : {EBI_RT_TEST_ALLOC, EBI_RT_TEST_READ, EBI_RT_TEST_WRITE, EBI_RT_TEST_COPY,
                       EBI_RT_TEST_FREEZE}) {
        if (raw && point == EBI_RT_TEST_ALLOC)
            continue; // Raw allocation has no payload transfer to stop.
        Owner p(8);
        Gate gate;
        Handle a = 37, b = 0, arena = 0;
        // Leave one byte missing so a resumed write or copy must update
        // the pinned bitmap after the live table entry has been retired.
        Bytes bytes{9, 8, 7, 6};
        if (raw && point != EBI_RT_TEST_FREEZE)
            bytes.pop_back();
        const auto n = bytes.size();
        if (point == EBI_RT_TEST_COPY) {
            OK(ebi_rt_v1_arena_open(&arena, p, 8));
            auto allocate = raw ? ebi_rt_v1_arena_alloc_uninit : ebi_rt_v1_arena_alloc;
            OK(allocate(&a, p, arena, 4));
            OK(allocate(&b, p, arena, 4));
            if (raw)
                OK(ebi_rt_v1_write(p, a, 0, bytes.data(), n));
        } else if (point != EBI_RT_TEST_ALLOC) {
            auto allocate = raw ? ebi_rt_v1_alloc_uninit : ebi_rt_v1_alloc;
            OK(allocate(&a, p, 4));
            if (!raw || point != EBI_RT_TEST_WRITE)
                OK(ebi_rt_v1_write(p, a, 0, bytes.data(), n));
        }
        OK(ebi_rt_test_before_bytes(p, point, Gate::wait, &gate));
        ebi_rt_binary result{};
        int32_t status = -1;
        std::thread worker([&] {
            switch (point) {
            case EBI_RT_TEST_ALLOC:
                status = ebi_rt_v1_alloc(&a, p, 4);
                break;
            case EBI_RT_TEST_READ:
                status = ebi_rt_v1_read(&result, p, a, 0, n);
                break;
            case EBI_RT_TEST_WRITE:
                status = ebi_rt_v1_write(p, a, 0, bytes.data(), n);
                break;
            case EBI_RT_TEST_COPY:
                status = ebi_rt_v1_copy(p, a, 0, b, 0, n);
                break;
            case EBI_RT_TEST_FREEZE:
                status = ebi_rt_v1_freeze(&result, p, a);
                break;
            default:
                std::abort();
            }
        });
        gate.entered.wait();
        uint32_t serial{};
        void* slot{};
        CHECK(ebi_rt_v1_process_claim(&serial, p) == EBI_RT_NOT_OWNER && !serial);
        CHECK(ebi_rt_v1_stack_push(&slot, p, 1, 1, nullptr) == EBI_RT_NOT_OWNER && !slot);
        if (point == EBI_RT_TEST_READ)
            OK(ebi_rt_v1_free(p, a));
        else if (point == EBI_RT_TEST_COPY)
            OK(ebi_rt_v1_arena_close(p, arena));
        else
            OK(ebi_rt_v1_context_exit(p));
        auto active = stats(p);
        CHECK(!active.live_handles && !active.charged_bytes && active.active_blocks == 1);
        CHECK(active.active_bytes == (arena ? 8 : 4) && active.releases == 0);
        if (point != EBI_RT_TEST_ALLOC)
            CHECK(ebi_rt_v1_free(p, a) == EBI_RT_CLOSED);
        record(raw ? "raw_retired_while_pinned" : "retired_while_pinned", -1, p, point);
        gate.resume.count_down();
        worker.join();
        if (point == EBI_RT_TEST_ALLOC)
            CHECK(status == EBI_RT_CLOSED && a == 37);
        else
            CHECK(status == EBI_RT_OK);
        if (point == EBI_RT_TEST_READ || point == EBI_RT_TEST_FREEZE)
            expect(result, bytes);
        idle(p);
        CHECK(stats(p).releases == 1);
        record(raw ? "raw_last_access_complete" : "last_access_complete", status, p, point);
    }
}

void exitAndReuse() {
    // Direct context destruction also closes outstanding resources.
    ebi_rt_binary saved{};
    Handle departed;
    {
        Owner last(4);
        Handle arena, child;
        OK(ebi_rt_v1_alloc(&departed, last, 1));
        OK(ebi_rt_v1_arena_open(&arena, last, 3));
        OK(ebi_rt_v1_arena_alloc(&child, last, arena, 3));
        OK(ebi_rt_v1_read(&saved, last, child, 0, 3));
    }
    expect(saved, Bytes(3));
    Owner p(20);
    CHECK(ebi_rt_v1_free(p, departed) == EBI_RT_NOT_OWNER);
    Handle a, b, first, second, child;
    OK(ebi_rt_v1_alloc(&a, p, 4));
    OK(ebi_rt_v1_alloc(&b, p, 0));
    OK(ebi_rt_v1_arena_open(&first, p, 8));
    OK(ebi_rt_v1_arena_open(&second, p, 8));
    for (auto arena : {first, second})
        for (int i = 0; i < 8; ++i)
            OK(ebi_rt_v1_arena_alloc(&child, p, arena, 1));
    CHECK(stats(p).live_handles == 20);
    OK(ebi_rt_v1_context_exit(p));
    OK(ebi_rt_v1_context_exit(p));
    CHECK(stats(p).exit_reclaims == 4);
    CHECK(ebi_rt_v1_free(p, a) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_set_quota(p, 17) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_alloc(&a, p, 1) == EBI_RT_CLOSED);
    idle(p);
    record("exit", EBI_RT_OK, p);

    Owner q(1);
    Handle previous = 0;
    for (int i = 0; i < 100000; ++i) {
        Handle next;
        OK(ebi_rt_v1_alloc(&next, q, 1));
        CHECK(previous != next && stats(q).live_handles == 1);
        if (previous)
            CHECK(ebi_rt_v1_free(q, previous) == EBI_RT_CLOSED);
        OK(ebi_rt_v1_drop(q, next));
        previous = next;
    }
    idle(q);
    CHECK(stats(q).implicit_drops == 100000);
    record("reuse_100000", EBI_RT_OK, q);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 2);
    events.open(argv[1]);
    CHECK(events.good());
    quota();
    boundaries();
    priorities();
    arenas();
    rawRanges();
    borrowedBytes();
    rawFailures();
    typedCells();
    compositeCells();
    arrayCells();
    cellOrdinals<uint8_t>(256);
    cellOrdinals<uint16_t>(257);
    cellOrdinals<uint16_t>(65536);
    cellOrdinals<uint32_t>(65537);
    failures();
    inFlight(false);
    inFlight(true);
    exitAndReuse();
    events.close();
    CHECK(events.good());
    std::cout << "PASS native resource boundaries, quotas, initialization, snapshots, arenas, "
                 "fault edges, concurrent retirement and 100000 reuse cycles\n";
}
