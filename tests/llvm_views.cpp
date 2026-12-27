#include "ebi_runtime.h"
#ifndef EBI_TEST_NO_GC
#include "ebi_views.h"
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <thread>
#include <vector>

// The probe backend alone exposes this checked entry, with hidden visibility.
#ifdef EBI_TEST_NO_GC
struct Slice {
    const uint8_t* data;
    uint64_t size;
};
#else
using Slice = ebi_rt_view;
#endif
extern "C" int32_t ebi_11_bench_parse_parse_2(Slice* out, const uint8_t* data, uint64_t size,
                                              uint64_t cap);
static_assert(sizeof(Slice) == 16 && offsetof(Slice, size) == 8);

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expression);                          \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

namespace {
using Context = ebi_rt_context;
using Bytes = std::span<const uint8_t>;
unsigned calls{}, successes{};

#ifdef EBI_TEST_NO_GC
void exercise(Context*, Bytes input, uint64_t cap, int32_t expected) {
    Slice result{nullptr, UINT64_MAX};
    ++calls;
    CHECK(ebi_11_bench_parse_parse_2(&result, input.data(), input.size(), cap) == expected);
    if (expected) {
        CHECK(!result.data && result.size == UINT64_MAX);
        return;
    }
    ++successes;
    CHECK(input.size() >= 2 && result.data == input.data() + 2);
    auto count = 256u * input[0] + input[1];
    CHECK(result.size == count && count <= input.size() - 2 && count <= cap);
}
#else
using Root = ebi_rt_view_root;

ebi_rt_view_stats stats(Context* ctx) {
    ebi_rt_view_stats current{};
    CHECK(ebi_rt_v1_view_stats(&current, ctx) == EBI_RT_OK);
    return current;
}

ebi_rt_view_info info(Context* ctx, Root root) {
    ebi_rt_view_info current{};
    CHECK(ebi_rt_v1_view_info(&current, ctx, root) == EBI_RT_OK);
    return current;
}

struct Parse {
    Context* ctx;
    uint64_t cap;
    unsigned calls{};
    uintptr_t address{};
};

int32_t parse(ebi_rt_view* result, const uint8_t* data, uint64_t size, void* user) {
    auto& state = *static_cast<Parse*>(user);
    ++state.calls;
    ++calls;
    CHECK(stats(state.ctx).pins == 1);
    CHECK(ebi_rt_v1_view_collect(state.ctx) == EBI_RT_OK);
    auto code = ebi_11_bench_parse_parse_2(result, data, size, state.cap);
    // The result still points into the pinned argument. Trigger another
    // collection before the projection has been registered as a root.
    CHECK(ebi_rt_v1_view_collect(state.ctx) == EBI_RT_OK);
    if (code == EBI_RT_OK) {
        ++successes;
        CHECK(size >= 2 && result->data == data + 2);
        state.address = reinterpret_cast<uintptr_t>(result->data);
    }
    return code;
}

uintptr_t check(Context* ctx, Root root, Bytes expected) {
    struct Read {
        Bytes bytes;
        uintptr_t address{};
    } state{expected};
    auto read = [](ebi_rt_view* out, const uint8_t* data, uint64_t size, void* user) -> int32_t {
        auto& readState = *static_cast<Read*>(user);
        CHECK(!out && size == readState.bytes.size());
        CHECK(std::equal(readState.bytes.begin(), readState.bytes.end(), data));
        readState.address = reinterpret_cast<uintptr_t>(data);
        return EBI_RT_OK;
    };
    CHECK(ebi_rt_v1_view_apply(nullptr, ctx, root, read, &state) == EBI_RT_OK);
    return state.address;
}

void exercise(Context* ctx, Bytes input, uint64_t cap, int32_t expected) {
    Root source{};
    auto before = stats(ctx);
    CHECK(ebi_rt_v1_view_create(&source, ctx, input.data(), input.size()) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    auto base = info(ctx, source);
    CHECK(base.offset == 0 && base.size == input.size() && base.generation == 1);
    constexpr Root marker = UINT64_MAX;
    Root result = marker;
    Parse state{ctx, cap};
    // The pure parser has no context argument. Its host enters the process
    // explicitly, then tests ownership after the execution interval ends.
    CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_apply(&result, ctx, source, parse, &state) == expected);
    CHECK(ebi_rt_v1_process_leave(ctx) == EBI_RT_OK);
    CHECK(state.calls == 1 && stats(ctx).pins == 0);
    CHECK(stats(ctx).pinned_skips == before.pinned_skips + 2);
    CHECK(info(ctx, source).generation == base.generation);
    CHECK(ebi_rt_v1_view_drop(ctx, source) == EBI_RT_OK);
    if (expected) {
        CHECK(result == marker && stats(ctx).roots == 0);
    } else {
        auto count = 256u * input[0] + input[1];
        CHECK(count <= input.size() - 2 && count <= cap);
        auto bytes = input.subspan(2, count);
        CHECK(stats(ctx).roots == 1 && stats(ctx).objects == 1);
        auto projected = info(ctx, result);
        CHECK(projected.offset == 2 && projected.size == count);
        CHECK(projected.source == base.source && projected.generation == base.generation);
        CHECK(check(ctx, result, bytes) == state.address);

        // Knowing a root does not permit another thread to pin, move or drop it.
        auto saved = stats(ctx);
        std::thread([&] {
            Root denied = marker;
            CHECK(ebi_rt_v1_view_apply(&denied, ctx, result, parse, &state) == EBI_RT_NOT_OWNER);
            CHECK(denied == marker && state.calls == 1);
            CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_NOT_OWNER);
            CHECK(ebi_rt_v1_view_drop(ctx, result) == EBI_RT_NOT_OWNER);
            auto observed = stats(ctx);
            CHECK(observed.roots == 1 && !observed.pins &&
                  observed.collections == saved.collections);
        }).join();
        CHECK(info(ctx, result).generation == projected.generation);
        CHECK(check(ctx, result, bytes) == state.address);
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
        auto moved = info(ctx, result);
        CHECK(moved.source == projected.source && moved.offset == projected.offset);
        CHECK(moved.size == projected.size && moved.generation == projected.generation + 1);
        CHECK(check(ctx, result, bytes) != state.address);
        CHECK(state.calls == 1);
        CHECK(ebi_rt_v1_view_drop(ctx, result) == EBI_RT_OK);
    }
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    auto after = stats(ctx);
    CHECK(!after.objects && !after.roots && !after.pins && !after.active_bytes);
    CHECK(after.reclaimed_objects == before.reclaimed_objects + 1);
    CHECK(after.moved_objects == before.moved_objects + (expected ? 1 : 2));
}
#endif
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 4);
    Context* ctx{};
    CHECK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 65538) == EBI_RT_OK);
    for (unsigned count : {0, 1, 2, 7, 255, 256, 257, 4095, 4096, 65535}) {
        std::vector<uint8_t> input(count + 2);
        input[0] = count >> 8;
        input[1] = count & 255;
        for (unsigned i = 0; i < count; ++i)
            input[2 + i] = (i * 37 + 23) & 255;
        exercise(ctx, input, count, EBI_RT_OK);
        input.push_back(255);
        exercise(ctx, input, count, EBI_RT_OK);
    }
    auto header = std::atoi(argv[1]);
    auto limit = std::atoi(argv[2]);
    auto truncated = std::atoi(argv[3]);
    exercise(ctx, {}, 1, header);
    exercise(ctx, std::vector<uint8_t>{0}, 1, header);
    exercise(ctx, std::vector<uint8_t>{0, 1, 42}, 0, limit);
    exercise(ctx, std::vector<uint8_t>{0, 2, 42}, 1, limit);
    exercise(ctx, std::vector<uint8_t>{0, 2, 42}, 2, truncated);
    exercise(ctx, std::vector<uint8_t>{255, 255, 42}, UINT64_MAX, truncated);
    std::printf("{\"successful_parses\":%u,\"calls\":%u", successes, calls);
#ifndef EBI_TEST_NO_GC
    const auto totals = stats(ctx);
    std::printf(",\"moves\":%llu,"
                "\"pinned_skips\":%llu,\"collections\":%llu",
                static_cast<unsigned long long>(totals.moved_objects),
                static_cast<unsigned long long>(totals.pinned_skips),
                static_cast<unsigned long long>(totals.collections));
#endif
    ebi_rt_v1_context_destroy(ctx);
    std::puts("}");
}
