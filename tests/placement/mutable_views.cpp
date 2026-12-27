// Observe actual write calls and the live owners immediately before cleanup.
#include "ebi_runtime.h"
#include "tests/ebi_runtime_test.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <string>
#include <vector>

using Context = ebi_rt_context;
using Handle = ebi_rt_handle;
using Status = int32_t;
using Int = __int128_t;
using Byte = uint8_t;
using Size = uint64_t;

extern "C" {
Status ebi_13_mutable_views_owned_4(uint32_t*, Context*, Int, Int, Int, Byte);
Status ebi_13_mutable_views_regional_4(uint32_t*, Context*, Int, Int, Int, Byte);
Status ebi_13_mutable_views_nested_4(uint32_t*, Context*, Int, Int, Int, Byte);
Status ebi_13_mutable_views_extent_2(Size*, Context*, Int, Int);
Status ebi_13_mutable_views_paired_1(Byte*, Context*, Byte);
Status ebi_13_mutable_views_recover_1(Byte*, Context*, Int);
decltype(ebi_rt_v1_write) __real_ebi_rt_v1_write;
decltype(ebi_rt_v1_check_range) __real_ebi_rt_v1_check_range;
decltype(ebi_rt_v1_drop) __real_ebi_rt_v1_drop;
decltype(ebi_rt_v1_arena_alloc) __real_ebi_rt_v1_arena_alloc;
decltype(ebi_rt_v1_arena_close) __real_ebi_rt_v1_arena_close;
}

namespace {
enum Source { Owned, Regional, Nested, Extent, Paired, Recover };
struct Write {
    Size offset;
    std::vector<Byte> bytes;
    Status fault{};
};
struct Trial {
    Source source;
    ebi_rt_stats before;
    Handle buffer{}, arena{}, prefix{};
    Size storage{}, checks{}, writes{}, copied{};
    std::array<int, 8> bytes{}; // -1 denotes a hole, distinct from a zero byte.
    std::vector<Write> expected;
    bool released{};
};
Trial trial;
Context* ctx{};
Status bounds{};
uint32_t ok{};
Size sequence{};

void check(bool valid, const char* reason = "view check failed",
           std::source_location at = std::source_location::current()) {
    if (!valid) {
        std::cerr << reason << " at line " << at.line() << " trial " << sequence << " source "
                  << trial.source << " writes " << trial.writes << '\n';
        std::exit(1);
    }
}

ebi_rt_stats stats() {
    ebi_rt_stats s{};
    check(!ebi_rt_v1_stats(&s, ctx));
    return s;
}

Size storage(Handle h) {
    Size id{};
    check(!ebi_rt_test_storage(&id, ctx, h) && id);
    return id;
}

void inspect(Context* current, Handle h) {
    check(current == ctx && h && !trial.released);
    if (!trial.buffer) {
        trial.buffer = h;
        trial.storage = storage(h);
    }
    check(trial.buffer == h && trial.storage == storage(h), "changed backing storage");
    const auto now = stats();
    const bool arena = trial.source == Regional;
    check(now.charged_bytes == now.quota && now.active_bytes == now.quota &&
          now.active_blocks == 1 && now.live_handles == (arena ? 3u : 1u));
    for (Size i = 0; i < trial.bytes.size(); ++i) {
        Byte byte = 197;
        auto status = ebi_rt_v1_load_u8(&byte, ctx, h, i);
        if (trial.bytes[i] < 0)
            check(status == EBI_RT_BADARG && byte == 197, "changed initialization");
        else
            check(!status && byte == trial.bytes[i], "wrong buffer contents");
    }
    if (arena) {
        check(trial.prefix != h && storage(trial.prefix) == trial.storage);
        for (Size i = 0; i < 3; ++i) {
            Byte byte = 197;
            check(!ebi_rt_v1_load_u8(&byte, ctx, trial.prefix, i) && !byte, "changed neighbor");
        }
    }
}
} // namespace

extern "C" Status __wrap_ebi_rt_v1_arena_alloc(Handle* out, Context* current, Handle arena,
                                               Size n) {
    check(current == ctx && trial.source == Regional && !trial.arena && n == 3);
    auto status = __real_ebi_rt_v1_arena_alloc(out, current, arena, n);
    check(!status);
    trial.arena = arena;
    trial.prefix = *out;
    return status;
}

extern "C" Status __wrap_ebi_rt_v1_check_range(Context* current, Handle h, Size offset, Size n) {
    inspect(current, h);
    if (trial.source == Nested || trial.source == Recover) {
        const Size start = trial.source == Nested ? 2 : 3;
        if (!trial.checks)
            check(offset == start && n == 3, "wrong parent range");
        else
            check(offset >= start && offset <= start + 3 && n <= start + 3 - offset,
                  "range exceeds parent");
    }
    ++trial.checks;
    return __real_ebi_rt_v1_check_range(current, h, offset, n);
}

extern "C" Status __wrap_ebi_rt_v1_write(Context* current, Handle h, Size offset, const Byte* bytes,
                                         Size n) {
    inspect(current, h);
    check(trial.writes < trial.expected.size(), "unexpected write");
    const auto& next = trial.expected[trial.writes++];
    check(bytes && offset == next.offset && n == next.bytes.size() &&
              std::equal(next.bytes.begin(), next.bytes.end(), bytes),
          "wrong write operands");
    if (next.fault)
        check(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_WRITE, next.fault));
    const auto status = __real_ebi_rt_v1_write(current, h, offset, bytes, n);
    check(status == next.fault);
    if (!status) {
        std::copy(next.bytes.begin(), next.bytes.end(), trial.bytes.begin() + offset);
        trial.copied += n;
    }
    inspect(current, h);
    return status;
}

extern "C" Status __wrap_ebi_rt_v1_drop(Context* current, Handle h) {
    check(trial.source != Regional);
    inspect(current, h);
    trial.released = true;
    return __real_ebi_rt_v1_drop(current, h);
}

extern "C" Status __wrap_ebi_rt_v1_arena_close(Context* current, Handle arena) {
    check(trial.source == Regional && arena == trial.arena);
    inspect(current, trial.buffer);
    trial.released = true;
    auto status = __real_ebi_rt_v1_arena_close(current, arena);
    check(__real_ebi_rt_v1_check_range(ctx, trial.prefix, 0, 0) == EBI_RT_CLOSED);
    return status;
}

namespace {
void begin(Source source) {
    ++sequence;
    trial = {};
    trial.source = source;
    check(!ebi_rt_v1_set_quota(ctx, source == Regional ? 11 : 8));
    trial.before = stats();
    if (source == Owned || source == Regional || source == Extent) {
        trial.bytes.fill(-1);
        trial.expected.push_back({1, {10, 20, 30}});
        if (source != Extent)
            trial.expected.push_back({5, {40, 50}});
    }
}

template <typename Result, typename... Params>
void run(Status expected, Size value, Status (*fn)(Result*, Context*, Params...), Params... args) {
    constexpr Result sentinel = 197;
    Result result = sentinel;
    const auto status = fn(&result, ctx, args...);
    check(status == expected, "wrong entry status");
    check(result == (status ? sentinel : value), "wrong result slot");
    check(trial.released && trial.writes == trial.expected.size(), "missing cleanup or write");
    check(__real_ebi_rt_v1_check_range(ctx, trial.buffer, 0, 0) == EBI_RT_CLOSED);

    const auto& before = trial.before;
    const auto after = stats();
    const bool arena = trial.source == Regional;
    const bool zeroed = trial.source != Owned && trial.source != Extent;
    check(!after.live_handles && !after.active_blocks && !after.active_bytes &&
          !after.charged_bytes && !after.exit_reclaims && !after.explicit_frees &&
          !after.snapshots && !after.freezes && after.quota == before.quota);
    check(after.allocations == before.allocations + 1 && after.releases == before.releases + 1 &&
          after.arena_closes == before.arena_closes + arena &&
          after.implicit_drops == before.implicit_drops + !arena &&
          after.zeroed_bytes == before.zeroed_bytes + (zeroed ? after.quota : 0) &&
          after.copied_bytes == before.copied_bytes + trial.copied);
    std::cout << trial.source << ' ' << status << ' ' << Size(result) << ' ' << trial.writes << ' '
              << trial.copied << '\n';
}

// Decide whether a view exists before considering the element index. No
// arithmetic on untrusted offsets is needed until they fit their parent.
Status viewStatus(Source source, Int offset, Int count) {
    const Int length = source == Nested ? 3 : 8;
    if (offset < 0 || offset > length || count < 0 || count > length - offset)
        return bounds;
    if (source == Nested || !count || (offset >= 1 && offset + count <= 4))
        return 0;
    if (source != Extent && offset >= 5 && offset + count <= 7)
        return 0;
    return 2; // Uninitialized bytes raise badarg.
}

void put(Source source, Int offset, Int count, Int index, Byte byte, Status fault = 0) {
    begin(source);
    auto status = viewStatus(source, offset, count);
    if (!status) {
        if (index < 0 || index >= count) {
            status = bounds;
        } else {
            const auto absolute = Size(offset + index) + (source == Nested ? 2 : 0);
            trial.expected.push_back({absolute, {byte}, fault});
            const Status codes[]{0, 11, 12, bounds, 2, 8, 9, 7};
            status = codes[fault];
        }
    }
    const auto fn = source == Owned      ? ebi_13_mutable_views_owned_4
                    : source == Regional ? ebi_13_mutable_views_regional_4
                                         : ebi_13_mutable_views_nested_4;
    run(status, ok, fn, offset, count, index, byte);
}

void paired(Byte value, Size stop = 3, Status fault = 0) {
    begin(Paired);
    trial.expected = {{3, {value}}, {4, {29}}, {2, {value}}};
    trial.expected.resize(stop);
    trial.expected.back().fault = fault;
    // An error result fails the explicit ok match. Exceptions bypass it.
    const Status status = !fault ? 0 : fault == EBI_RT_BOUNDS ? 3 : 7;
    run(status, value, ebi_13_mutable_views_paired_1, value);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3)
        return 2;
    bounds = std::stoi(argv[1]);
    ok = std::stoul(argv[2]);
    check(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 11, 11));
    constexpr Int wide = Int(1) << 64;
    constexpr Int positions[]{-1, 0, 1, 2,        3,    4,        5,        6,
                              7,  8, 9, wide - 1, wide, wide + 1, 1 - wide, Int(1) << 100};
    for (auto offset : positions) {
        begin(Recover);
        const bool child = offset >= 0 && offset < 3;
        trial.expected.push_back(child ? Write{3 + Size(offset), {12}} : Write{3, {34}});
        run(0, child ? (offset ? 0 : 12) : 34, ebi_13_mutable_views_recover_1, offset);
        for (auto count : positions) {
            begin(Extent);
            run(viewStatus(Extent, offset, count), Size(count), ebi_13_mutable_views_extent_2,
                offset, count);
            for (auto index : positions)
                for (auto source : {Owned, Regional, Nested})
                    put(source, offset, count, index, 255);
        }
    }

    for (auto source : {Owned, Regional, Nested}) {
        for (Status fault = EBI_RT_ENOMEM; fault <= EBI_RT_TRAP; ++fault)
            put(source, 1, 2, 1, 183, fault);
        // Reuse the same quota after failed writes, including zero and high bytes.
        for (Byte value : {0, 127, 128, 255})
            put(source, 1, 2, 1, value);
    }
    for (Size stop : {1, 2, 3}) {
        paired(91, stop, EBI_RT_BOUNDS);
        paired(91, stop, EBI_RT_TRAP);
    }
    for (Byte value : {0, 127, 128, 255})
        paired(value);
    check(!ebi_rt_v1_context_exit(ctx) && !stats().exit_reclaims);
    ebi_rt_v1_context_destroy(ctx);
}
