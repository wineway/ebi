// Run the public LLVM entries against the fault-enabled V1 runtime.
#include "ebi_runtime.h"
#include "tests/ebi_runtime_test.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <vector>

using Ctx = ebi_rt_context;
using Binary = ebi_rt_binary;
using Bytes = std::vector<uint8_t>;
using U32 = uint32_t;
using Status = int32_t;

extern "C" {
Status ebi_6_memory_new_cell_1(U32*, Ctx*, U32);
Status ebi_6_memory_old_cell_1(U32*, Ctx*, U32);
Status ebi_6_memory_raw_2(Binary*, Ctx*, U32, U32);
Status ebi_6_memory_zero_2(Binary*, Ctx*, U32, U32);
Status ebi_6_memory_legacy_2(Binary*, Ctx*, U32, U32);
Status ebi_6_memory_arena_raw_2(Binary*, Ctx*, U32, U32);
Status ebi_6_memory_arena_zero_2(Binary*, Ctx*, U32, U32);
Status ebi_6_memory_arena_legacy_2(Binary*, Ctx*, U32, U32);
Status ebi_6_memory_nested_1(Binary*, Ctx*, U32);
Status ebi_6_memory_partial_3(Binary*, Ctx*, U32, U32, U32);
Status ebi_6_memory_joined_4(Binary*, Ctx*, uint8_t, U32, U32, U32);
Status ebi_6_memory_joined_reply_2(Binary*, Ctx*, uint8_t, U32);
Status ebi_6_memory_split_1(Binary*, Ctx*, const uint8_t*, uint64_t);
Status ebi_6_memory_clone_3(Binary*, Ctx*, U32, const uint8_t*, uint64_t, U32);
Status ebi_6_memory_transfer_1(void*, Ctx*, U32);
Status ebi_6_memory_loop_1(void*, Ctx*, U32);
Status ebi_9_placement_assemble_0(Binary*, Ctx*);
Status ebi_9_placement_first_0(uint8_t*, Ctx*);
Status ebi_9_placement_typed_1(U32*, Ctx*, U32);
Status __real_ebi_rt_v1_drop(Ctx*, ebi_rt_handle);
}

namespace {
Status enomem, systemLimit, bounds;
constexpr Status badarith = 1, badarg = 2, badmatch = 3, trap = 7, closed = 9;
uint64_t dropCalls;

void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "memory placement failed in %s at line %u\n", at.function_name(),
                     at.line());
        std::exit(1);
    }
}

struct Trial {
    Ctx* ctx{};
    Binary out{nullptr, UINT64_MAX};

    explicit Trial(uint64_t quota, uint64_t limit = UINT64_MAX) {
        check(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, limit));
        dropCalls = 0;
    }
    void fault(unsigned point, Status error) const {
        check(!ebi_rt_test_fail_next(ctx, point, error));
    }
    void result(Status actual, Status expected, const Bytes& bytes = {},
                std::source_location at = std::source_location::current()) {
        if (actual != expected)
            std::fprintf(stderr, "status %d, expected %d\n", actual, expected);
        check(actual == expected, at);
        if (actual)
            check(!out.data && out.size == UINT64_MAX, at);
        else {
            check(out.size == bytes.size() &&
                      (!out.size || (out.data && std::equal(bytes.begin(), bytes.end(), out.data))),
                  at);
            ebi_rt_v1_release_binary(&out);
        }
    }
    ebi_rt_stats drained(uint64_t allocations, uint64_t drops = 0,
                         std::source_location at = std::source_location::current()) const {
        ebi_rt_stats s{};
        check(!ebi_rt_v1_stats(&s, ctx));
        check(!s.charged_bytes && !s.live_handles && !s.active_bytes && !s.active_blocks, at);
        check(s.allocations == allocations && s.releases == allocations, at);
        check(s.implicit_drops == drops && drops <= dropCalls &&
                  dropCalls <= drops + s.exit_reclaims,
              at);
        return s;
    }
    ~Trial() { ebi_rt_v1_context_destroy(ctx); }
};

void examples(Status outOfMemory) {
    // The public example combines a raw arena source and a raw heap destination.
    for (uint64_t quota : {4, 5}) {
        Trial t(quota);
        t.result(ebi_9_placement_assemble_0(&t.out, t.ctx), quota == 5 ? 0 : outOfMemory,
                 {'E', 'B', 'I'});
        auto s = t.drained(quota == 5 ? 2 : 1);
        check(s.arena_closes == 1 && s.freezes == (quota == 5) && s.zeroed_bytes == 2);
    }
    {
        Trial t(8);
        uint8_t out = 42;
        check(!ebi_9_placement_first_0(&out, t.ctx) && !out);
        auto s = t.drained(1);
        check(s.arena_closes == 1 && s.zeroed_bytes == 8);
    }
    {
        Trial t(4);
        U32 out = 0;
        check(!ebi_9_placement_typed_1(&out, t.ctx, 8) && out == 8);
        t.drained(1);
    }
}

void cells() {
    for (auto call : {ebi_6_memory_new_cell_1, ebi_6_memory_old_cell_1}) {
        for (U32 value : {0u, 8u, UINT32_MAX}) {
            Trial t(4, 4);
            U32 out = ~value;
            check(!call(&out, t.ctx, value) && out == value);
            ebi_rt_cell_stats cells{};
            check(!ebi_rt_v1_cell_stats(&cells, t.ctx));
            check(cells.allocations == 1 && cells.takes == 1 && !cells.drops);
            auto s = t.drained(1);
            check(s.copied_bytes == 8 && !s.zeroed_bytes);
        }
        auto fail = [&](U32 quota, U32 limit, Status expected, unsigned point = 0) {
            Trial t(quota, limit);
            if (point)
                t.fault(point, point == EBI_RT_TEST_CELL_TAKE ? EBI_RT_TRAP : EBI_RT_ENOMEM);
            U32 out = UINT32_MAX;
            check(call(&out, t.ctx, 8) == expected && out == UINT32_MAX);
            t.drained(point != 0);
        };
        fail(3, 4, enomem);
        fail(4, 3, systemLimit);
        fail(4, 4, enomem, EBI_RT_TEST_CELL_INIT);
        fail(4, 4, trap, EBI_RT_TEST_CELL_TAKE);
    }
}

void sizes() {
    for (auto call :
         {ebi_6_memory_raw_2, ebi_6_memory_zero_2, ebi_6_memory_legacy_2, ebi_6_memory_arena_raw_2,
          ebi_6_memory_arena_zero_2, ebi_6_memory_arena_legacy_2}) {
        bool arena = call == ebi_6_memory_arena_raw_2 || call == ebi_6_memory_arena_zero_2 ||
                     call == ebi_6_memory_arena_legacy_2;
        bool raw = call == ebi_6_memory_raw_2 || call == ebi_6_memory_arena_raw_2;
        for (U32 n : {0, 1, 8, 65535, 65536, 65537}) {
            for (U32 length : {0u, n, n + 1}) {
                Trial t(n, n);
                Status status = length > n ? bounds : raw && length ? badarg : 0;
                t.result(call(&t.out, t.ctx, n, length), status, Bytes(status ? 0 : length));
                auto s = t.drained(1, !arena);
                check(s.arena_closes == arena && s.snapshots == !status);
                check(s.zeroed_bytes == (arena || !raw ? n : 0));
                check(s.copied_bytes == (status ? 0 : length));
            }
            if (n) {
                for (bool limit : {false, true}) {
                    Trial t(limit ? n : n - 1, limit ? n - 1 : n);
                    t.result(call(&t.out, t.ctx, n, 0), limit ? systemLimit : enomem);
                    t.drained(0);
                }
            }
        }
    }
}

void nested() {
    for (U32 size : {4, 5}) {
        Trial t(10, 8);
        if (size == 4)
            t.fault(EBI_RT_TEST_INIT_BITS, EBI_RT_ENOMEM);
        t.result(ebi_6_memory_nested_1(&t.out, t.ctx, size), 0, {7, 0, 9, 10});
        auto s = t.drained(2);
        check(s.arena_closes == 2 && s.zeroed_bytes == 10 && s.copied_bytes == 11);
    }
    Trial t(9);
    t.result(ebi_6_memory_nested_1(&t.out, t.ctx, 5), enomem);
    check(t.drained(1).arena_closes == 1);
}

void ranges() {
    const Bytes values{42, 0, 11, 12, 13, 0, 0, 0};
    for (U32 mode : {0, 1, 7})
        for (U32 offset = 0; offset <= 9; ++offset)
            for (U32 len = 0; len <= 9; ++len) {
                Trial t(8);
                auto status = ebi_6_memory_partial_3(&t.out, t.ctx, mode, offset, len);
                bool valid = offset + len <= 8;
                bool ready = !len || (offset == 0 && len == 1) ||
                             (mode == 1 && offset >= 2 && offset + len <= 5);
                if (valid && ready)
                    t.result(status, 0,
                             Bytes(values.begin() + offset, values.begin() + offset + len));
                else
                    t.result(status, valid ? badarg : bounds);
                auto s = t.drained(1, 1);
                check(s.snapshots == (valid && ready) && !s.zeroed_bytes);
                check(s.copied_bytes == (mode == 1 ? 4 : 1) + (status ? 0 : len));
            }
    Bytes middle{2, 3, 4};
    for (unsigned n = 0; n <= 3; ++n) {
        Trial t(8);
        t.result(ebi_6_memory_split_1(&t.out, t.ctx, middle.data(), n), n == 3 ? 0 : badarg,
                 {1, 2, 3, 4, 5, 6, 7, 8});
        auto s = t.drained(1);
        check(s.freezes == 1 && s.snapshots == (n == 3));
    }
}

void joinedWrites() {
    for (bool wide : {false, true}) {
        const Bytes data = wide ? Bytes{10, 11} : Bytes{42};
        for (U32 offset = 0; offset <= 5; ++offset) {
            const bool written = offset + data.size() <= 4;
            for (U32 start = 0; start <= 5; ++start)
                for (U32 len = 0; len <= 5; ++len) {
                    Trial t(4);
                    const bool ready =
                        !len || (start >= offset && start + len <= offset + data.size());
                    auto expected = !written          ? badmatch
                                    : start + len > 4 ? bounds
                                    : ready           ? 0
                                                      : badarg;
                    Bytes slice;
                    if (!expected && len)
                        slice.assign(data.begin() + (start - offset),
                                     data.begin() + (start - offset + len));
                    t.result(ebi_6_memory_joined_4(&t.out, t.ctx, wide, offset, start, len),
                             expected, slice);
                    auto s = t.drained(1, 1);
                    check(!s.zeroed_bytes && s.snapshots == !expected);
                    check(s.copied_bytes == (written ? data.size() : 0) + (expected ? 0 : len));
                }
            Trial t(4);
            t.result(ebi_6_memory_joined_reply_2(&t.out, t.ctx, wide, offset), written ? 0 : bounds,
                     {data.front()});
            auto s = t.drained(1);
            check(s.arena_closes == 1 && s.snapshots == written);
            check(s.copied_bytes == (written ? data.size() + 1 : 0));
        }
        Trial t(4);
        t.fault(EBI_RT_TEST_WRITE, EBI_RT_TRAP);
        t.result(ebi_6_memory_joined_4(&t.out, t.ctx, wide, 0, 0, 1), trap);
        auto s = t.drained(1, 1);
        check(!s.copied_bytes && !s.snapshots);
    }
}

void copies() {
    // Distinct handles are required even for a zero-length copy.
    for (U32 n : {0, 1, 8, 65535, 65536, 65537, 131075}) {
        Trial t(2 * n, n);
        Bytes data(n);
        for (U32 i = 0; i < n; ++i)
            data[i] = uint8_t(i * 23 + 5);
        t.result(ebi_6_memory_clone_3(&t.out, t.ctx, n, data.data(), n, n), 0, data);
        auto s = t.drained(2, 1);
        check(!s.zeroed_bytes && s.copied_bytes == 3 * n && s.chunks == 3 * ((n + 65535) / 65536));
        check(s.freezes == 1 && s.snapshots == 1);
    }
    const Bytes data(8, 17);
    auto fail = [&](U32 written, U32 length, Status expected, unsigned point = 0) {
        Trial t(16);
        if (point)
            t.fault(point, point == EBI_RT_TEST_FREEZE ? EBI_RT_ENOMEM : EBI_RT_TRAP);
        t.result(ebi_6_memory_clone_3(&t.out, t.ctx, 8, data.data(), written, length), expected);
        bool copied = length <= written && (!point || point == EBI_RT_TEST_FREEZE);
        auto s = t.drained(2, copied ? 1 : 2);
        check(!s.snapshots && s.freezes == copied);
        check(s.copied_bytes == (point == EBI_RT_TEST_WRITE ? 0 : written) + (copied ? length : 0));
    };
    fail(7, 9, bounds); // Bounds precede a source gap.
    fail(7, 8, badarg); // Copy fails before consuming the destination.
    fail(7, 7, badarg); // Copy succeeds, then freeze consumes the incomplete destination.
    for (auto point : {EBI_RT_TEST_WRITE, EBI_RT_TEST_COPY, EBI_RT_TEST_FREEZE})
        fail(8, 8, trap, point);
    Trial t(15);
    t.result(ebi_6_memory_clone_3(&t.out, t.ctx, 8, data.data(), 8, 8), enomem);
    t.drained(1, 1);
}

void cleanup() {
    for (auto point : {EBI_RT_TEST_ALLOC, EBI_RT_TEST_INIT_BITS, EBI_RT_TEST_PUBLISH}) {
        Trial t(8);
        t.fault(point, EBI_RT_ENOMEM);
        t.result(ebi_6_memory_raw_2(&t.out, t.ctx, 8, 0), enomem);
        check(!t.drained(point != EBI_RT_TEST_ALLOC).zeroed_bytes);
    }
    for (auto point : {EBI_RT_TEST_ARENA_ALLOC, EBI_RT_TEST_INIT_BITS}) {
        Trial t(8);
        t.fault(point, EBI_RT_ENOMEM);
        t.result(ebi_6_memory_arena_raw_2(&t.out, t.ctx, 8, 0), enomem);
        check(t.drained(1).arena_closes == 1);
    }
    {
        Trial t(8);
        t.fault(EBI_RT_TEST_READ, EBI_RT_TRAP);
        t.result(ebi_6_memory_partial_3(&t.out, t.ctx, 1, 2, 3), trap);
        check(!t.drained(1, 1).snapshots);
    }
    for (U32 n : {0, 1}) {
        Trial t(1);
        check(ebi_6_memory_transfer_1(&t.out, t.ctx, n) == (n ? 0 : badarith));
        check(t.drained(1, !n).explicit_frees == n);
    }
    {
        Trial t(1);
        check(!ebi_6_memory_loop_1(&t.out, t.ctx, 10000));
        check(!t.drained(10000, 10000).zeroed_bytes);
    }
    // Both handles are live and a write is pinned when the process exits.
    Trial t(16);
    Bytes data(8, 42);
    auto quit = [](void* ctx) {
        check(!ebi_rt_v1_context_exit(static_cast<Ctx*>(ctx)));
    };
    check(!ebi_rt_test_before_bytes(t.ctx, EBI_RT_TEST_WRITE, quit, t.ctx));
    t.result(ebi_6_memory_clone_3(&t.out, t.ctx, 8, data.data(), 8, 8), closed);
    check(!ebi_rt_v1_context_exit(t.ctx));
    check(t.drained(2).exit_reclaims == 2);
}
} // namespace

// The runtime ignores a repeated drop. Count emitted calls independently.
extern "C" Status __wrap_ebi_rt_v1_drop(Ctx* ctx, ebi_rt_handle h) {
    ++dropCalls;
    return __real_ebi_rt_v1_drop(ctx, h);
}

int main(int argc, char** argv) {
    check(argc == 5);
    enomem = std::atoi(argv[1]);
    systemLimit = std::atoi(argv[2]);
    bounds = std::atoi(argv[3]);
    examples(std::atoi(argv[4]));
    cells();
    sizes();
    nested();
    ranges();
    joinedWrites();
    copies();
    cleanup();
    std::puts("ok");
}
