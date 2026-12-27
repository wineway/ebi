#include "ebi_mailbox.h"
#include "ebi_runtime_test.h"
#include "views_faults.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <memory>
#include <span>
#include <thread>
#include <vector>

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expression);                          \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

namespace {
using Root = ebi_rt_view_root;
using Context = ebi_rt_context;
using View = ebi_rt_view;
using Owner = std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)>;

Owner context(uint64_t limit = UINT64_MAX) {
    Context* ctx{};
    CHECK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 128, limit) == EBI_RT_OK);
    return {ctx, &ebi_rt_v1_context_destroy};
}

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

Root create(Context* ctx, std::span<const uint8_t> bytes) {
    Root root{};
    CHECK(ebi_rt_v1_view_create(&root, ctx, bytes.data(), bytes.size()) == EBI_RT_OK);
    CHECK(root);
    return root;
}

uintptr_t read(Context* ctx, Root root, std::span<const uint8_t> expected) {
    struct Check {
        std::span<const uint8_t> expected;
        uintptr_t address{};
    } check{expected};
    auto visit = [](View* out, const uint8_t* data, uint64_t size, void* user) -> int32_t {
        auto& test = *static_cast<Check*>(user);
        CHECK(!out && data && size == test.expected.size());
        CHECK(std::equal(test.expected.begin(), test.expected.end(), data));
        test.address = reinterpret_cast<uintptr_t>(data);
        return EBI_RT_OK;
    };
    CHECK(ebi_rt_v1_view_apply(nullptr, ctx, root, visit, &check) == EBI_RT_OK);
    CHECK(check.address);
    return check.address;
}

constexpr std::array<uint8_t, 4> payload{4, 3, 2, 1};

Root project(Context* ctx, Root source, uint64_t offset, uint64_t size) {
    std::pair<uint64_t, uint64_t> request{offset, size};
    auto slice = [](View* out, const uint8_t* data, uint64_t n, void* user) -> int32_t {
        auto [start, count] = *static_cast<decltype(request)*>(user);
        CHECK(start <= n);
        *out = {data + start, count};
        return EBI_RT_OK;
    };
    Root child{};
    CHECK(ebi_rt_v1_view_apply(&child, ctx, source, slice, &request) == EBI_RT_OK);
    CHECK(child && child != source);
    return child;
}

void aliases() {
    auto owner = context();
    auto ctx = owner.get();
    auto bytes = payload;
    auto source = create(ctx, bytes);
    bytes.fill(0);
    auto a = project(ctx, source, 1, 3);
    auto b = project(ctx, a, 1, 2);
    auto end = project(ctx, b, 2, 0);
    CHECK(stats(ctx).roots == 4 && stats(ctx).objects == 1);
    CHECK(info(ctx, a).source == info(ctx, b).source);
    CHECK(info(ctx, end).source == info(ctx, source).source);
    CHECK(info(ctx, a).offset == 1 && info(ctx, b).offset == 2 && info(ctx, end).offset == 4);
    auto address = read(ctx, source, payload);
    CHECK(read(ctx, b, std::span(payload).last(2)) == address + 2);
    CHECK(read(ctx, end, {}) == address + 4);
    CHECK(ebi_rt_v1_view_drop(ctx, source) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_drop(ctx, a) == EBI_RT_OK);
    for (uint64_t i = 1; i <= 3; ++i) {
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
        auto next = read(ctx, b, std::span(payload).last(2));
        CHECK(next != address + 2 && read(ctx, end, {}) == next + 2);
        CHECK(info(ctx, end).generation == i && info(ctx, b).generation == i);
        CHECK(info(ctx, b).offset == 2 && info(ctx, end).offset == 4);
        address = next - 2;
    }
    CHECK(stats(ctx).moved_objects == 3 && stats(ctx).moved_bytes == 12);
    CHECK(ebi_rt_v1_view_drop(ctx, b) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    CHECK(stats(ctx).active_bytes == 4);
    read(ctx, end, {});
    CHECK(ebi_rt_v1_view_drop(ctx, end) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    CHECK(stats(ctx).objects == 0 && stats(ctx).reclaimed_objects == 1);
    auto empty = create(ctx, {});
    auto second = project(ctx, empty, 0, 0);
    auto first = read(ctx, second, {});
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    CHECK(read(ctx, empty, {}) != first);
}

void writePinnedView() {
    auto owner = context(), other = context();
    auto* ctx = owner.get();
    auto source = create(ctx, payload);
    auto part = project(ctx, source, 1, 2);
    CHECK(ebi_rt_v1_view_drop(ctx, source) == EBI_RT_OK);
    auto foreign = create(other.get(), payload);
    ebi_rt_handle buffer{};
    CHECK(ebi_rt_v1_alloc_uninit(&buffer, ctx, 4) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_write_to_buffer(ctx, buffer, 1, foreign) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_view_write_to_buffer(ctx, buffer, 1, source) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_view_write_to_buffer(ctx, buffer, 3, part) == EBI_RT_BOUNDS);
    CHECK(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_WRITE, EBI_RT_TRAP) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_write_to_buffer(ctx, buffer, 1, part) == EBI_RT_TRAP);
    CHECK(!stats(ctx).pins && ebi_rt_v1_check_range(ctx, buffer, 1, 2) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    auto collect = [](void* user) {
        auto* process = static_cast<Context*>(user);
        CHECK(stats(process).pins == 1);
        CHECK(ebi_rt_v1_view_collect(process) == EBI_RT_OK);
    };
    CHECK(ebi_rt_test_before_bytes(ctx, EBI_RT_TEST_WRITE, collect, ctx) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_write_to_buffer(ctx, buffer, 1, part) == EBI_RT_OK);
    auto result = stats(ctx);
    CHECK(!result.pins && result.pinned_skips == 1 && result.moved_objects == 1);
    CHECK(ebi_rt_v1_require_initialized(ctx, buffer) == EBI_RT_BADARG);
    ebi_rt_binary bytes{};
    CHECK(ebi_rt_v1_read(&bytes, ctx, buffer, 1, 2) == EBI_RT_OK);
    CHECK(bytes.size == 2 && !std::memcmp(bytes.data, payload.data() + 1, 2));
    ebi_rt_v1_release_binary(&bytes);
    CHECK(ebi_rt_v1_free(ctx, buffer) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_drop(ctx, part) == EBI_RT_OK);
}

void boundsAndOwnership() {
    auto owner = context(4);
    auto ctx = owner.get();
    auto other = context();
    Root out = 123;
    CHECK(ebi_rt_v1_view_create(&out, ctx, nullptr, 1) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_view_create(&out, ctx, payload.data(), 5) == EBI_RT_SYSTEM_LIMIT);
    CHECK(ebi_rt_v1_view_create(&out, other.get(), payload.data(), UINT64_MAX) ==
          EBI_RT_SYSTEM_LIMIT);
    CHECK(ebi_rt_v1_view_create(nullptr, ctx, nullptr, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_view_set_quota(ctx, 4) == EBI_RT_OK);
    auto source = create(ctx, payload);
    auto inner = project(ctx, source, 1, 2);
    CHECK(ebi_rt_v1_view_set_quota(ctx, 3) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_view_create(&out, ctx, payload.data(), 1) == EBI_RT_ENOMEM);
    CHECK(out == 123 && stats(ctx).roots == 2 && stats(ctx).objects == 1);
    CHECK(ebi_rt_v1_view_drop(other.get(), inner) == EBI_RT_NOT_OWNER);
    auto foreign = create(other.get(), payload);
    CHECK(ebi_rt_v1_view_drop(ctx, foreign) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_view_drop(ctx, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_view_drop(ctx, info(ctx, inner).source) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_view_apply(&out, ctx, inner, nullptr, nullptr) == EBI_RT_BADARG);
    ebi_rt_handle resource{};
    CHECK(ebi_rt_v1_alloc(&resource, ctx, 1) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_drop(ctx, resource) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_free(ctx, inner) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_free(ctx, resource) == EBI_RT_OK);
    auto invalid = [](View* result, const uint8_t* data, uint64_t size, void* user) -> int32_t {
        switch (*static_cast<int*>(user)) {
        case 0:
            *result = {data - 1, 1};
            break;
        case 1:
            *result = {data + size, 1};
            break;
        case 2:
            *result = {data, UINT64_MAX};
            break;
        case 3:
            *result = {nullptr, 0};
            break;
        case 4:
            *result = {payload.data(), 0};
            break;
        case 5:
            throw 1;
        default:
            return 42;
        }
        return EBI_RT_OK;
    };
    for (int i = 0; i < 7; ++i) {
        int32_t expected = i == 6 ? 42 : i == 5 ? EBI_RT_TRAP : EBI_RT_BOUNDS;
        CHECK(ebi_rt_v1_view_apply(&out, ctx, inner, invalid, &i) == expected);
        CHECK(out == 123 && stats(ctx).pins == 0 && stats(ctx).roots == 2);
    }
    CHECK(ebi_rt_v1_view_drop(ctx, inner) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_drop(ctx, inner) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_view_drop(ctx, source) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_create(&out, ctx, payload.data(), 4) == EBI_RT_ENOMEM);
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_create(&out, ctx, payload.data(), 4) == EBI_RT_OK);
    CHECK(out != source && out != inner && stats(ctx).reclaimed_bytes == 4);
    CHECK(ebi_rt_v1_view_drop(ctx, source) == EBI_RT_CLOSED);
}

void stagedCollection() {
    auto owner = context();
    auto ctx = owner.get();
    std::vector<uint8_t> bytes(65537, 7);
    bytes.back() = 11;
    auto large = create(ctx, bytes);
    auto small = create(ctx, payload);
    auto garbage = create(ctx, payload);
    CHECK(ebi_rt_v1_view_drop(ctx, garbage) == EBI_RT_OK);
    auto a = read(ctx, large, bytes);
    auto b = read(ctx, small, payload);
    for (uint64_t i : {0, 1}) {
        CHECK(ebi_rt_test_view_fail_move(ctx, i) == EBI_RT_OK);
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_ENOMEM);
        CHECK(stats(ctx).collections == 0 && stats(ctx).moved_objects == 0);
        CHECK(stats(ctx).objects == 3 && stats(ctx).reclaimed_objects == 0);
        CHECK(read(ctx, large, bytes) == a && read(ctx, small, payload) == b);
        CHECK(info(ctx, large).generation == 0 && info(ctx, small).generation == 0);
    }
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    CHECK(read(ctx, large, bytes) != a && read(ctx, small, payload) != b);
    CHECK(stats(ctx).moved_objects == 2 && stats(ctx).reclaimed_objects == 1);
}

void suspendedRoot(bool receive) {
    auto owner = context();
    auto ctx = owner.get();
    CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_OK);
    auto source = create(ctx, payload);
    auto root = project(ctx, source, 1, 2);
    CHECK(ebi_rt_v1_view_drop(ctx, source) == EBI_RT_OK);
    auto rejectPrivate = [&] {
        auto forbidden = [](View*, const uint8_t*, uint64_t, void*) -> int32_t {
            std::abort();
        };
        Root result = 37;
        CHECK(ebi_rt_v1_view_set_quota(ctx, 64) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_view_create(&result, ctx, payload.data(), payload.size()) ==
              EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_view_apply(&result, ctx, root, forbidden, nullptr) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_view_apply(nullptr, ctx, root, forbidden, nullptr) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_view_drop(ctx, root) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_NOT_OWNER);
        ebi_rt_view_info hidden{11, 12, 13, 14};
        CHECK(ebi_rt_v1_view_info(&hidden, ctx, root) == EBI_RT_NOT_OWNER);
        CHECK(hidden.source == 11 && hidden.offset == 12 && hidden.size == 13 &&
              hidden.generation == 14);
        CHECK(ebi_rt_v1_context_exit(ctx) == EBI_RT_NOT_OWNER);
        const auto s = stats(ctx);
        CHECK(result == 37 && s.roots == 1 && !s.pins && !s.collections && !s.moved_objects);
    };
    // A process remains private between intervals even without a saved frame.
    CHECK(ebi_rt_v1_process_leave(ctx) == EBI_RT_OK);
    std::thread idle(rejectPrivate);
    idle.join();
    CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_OK);
    auto resume = [](void* out, Context* current, const void* state, uint32_t index) -> int32_t {
        CHECK(index == 0);
        Root saved;
        std::memcpy(&saved, state, sizeof(saved));
        read(current, saved, std::span(payload).subspan(1, 2));
        *static_cast<uint64_t*>(out) = info(current, saved).generation;
        CHECK(ebi_rt_v1_view_drop(current, saved) == EBI_RT_OK);
        return EBI_RT_OK;
    };
    if (receive) {
        const char* atoms[] = {"resume"};
        uint32_t index = 77;
        CHECK(ebi_rt_v1_receive(&index, ctx, atoms, 1, UINT64_MAX, &root, sizeof(root), resume) ==
              EBI_RT_WAITING);
        CHECK(index == 77);
    } else {
        CHECK(ebi_rt_v1_yield(ctx, &root, sizeof(root), resume) == EBI_RT_WAITING);
    }
    CHECK(ebi_rt_v1_view_drop(ctx, root) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_process_leave(ctx) == EBI_RT_OK);
    uint64_t generation = 78;
    if (receive) {
        CHECK(ebi_rt_v1_resume(&generation, ctx) == EBI_RESUME_WAITING && generation == 78);
        CHECK(ebi_rt_v1_view_drop(ctx, root) == EBI_RT_NOT_OWNER);
    }
    std::thread sender([&] {
        rejectPrivate();
        if (receive)
            CHECK(ebi_rt_v1_send_atom(ctx, "resume") == EBI_RT_OK);
        CHECK(ebi_rt_v1_resume(&generation, ctx) == EBI_RESUME_NOT_OWNER && generation == 78);
        ebi_rt_mailbox_stats mail{};
        CHECK(ebi_rt_v1_mailbox_stats(&mail, ctx) == EBI_RT_OK);
        CHECK(mail.pending && mail.saved_bytes == sizeof(root) && !mail.resumes && !mail.receives &&
              mail.queued == uint64_t(receive));
    });
    sender.join();
    CHECK(info(ctx, root).generation == 0);
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    auto moved = info(ctx, root);
    CHECK(moved.generation == 1 && moved.offset == 1 && moved.size == 2);
    CHECK(ebi_rt_v1_resume(&generation, ctx) == EBI_RT_OK && generation == 1);
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    CHECK(stats(ctx).roots == 0 && stats(ctx).objects == 0 && stats(ctx).reclaimed_objects == 1);
}

void concurrentStats() {
    auto owner = context();
    auto ctx = owner.get();
    CHECK(stats(ctx).quota == UINT64_MAX);
    auto root = create(ctx, payload);
    uint32_t serial{};
    CHECK(ebi_rt_v1_process_claim(&serial, ctx) == EBI_RT_OK);
    std::latch start{2};
    std::thread observer([&] {
        start.arrive_and_wait();
        for (unsigned i = 0; i < 20000; ++i) {
            auto current = stats(ctx);
            CHECK(current.roots == 1 && current.objects == 1 && !current.pins);
        }
    });
    start.arrive_and_wait();
    for (unsigned i = 0; i < 20000; ++i) {
        CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_OK);
        if (!(i % 100))
            CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
        CHECK(ebi_rt_v1_process_leave(ctx) == EBI_RT_OK);
    }
    observer.join();
    CHECK(info(ctx, root).generation == 200);
    CHECK(ebi_rt_v1_view_drop(ctx, root) == EBI_RT_OK);
}

void race(bool exit) {
    auto owner = context();
    auto ctx = owner.get();
    ebi_rt_stack_config config{1024, EBI_RT_MODE_NONPREEMPTIVE, 4096, 128, 0};
    CHECK(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    auto source = create(ctx, payload);
    auto other = create(ctx, payload);
    auto pinned = read(ctx, source, payload);
    struct Gate {
        std::latch inside{1}, resume{1};
        uintptr_t address{};
    } gate;
    auto pin = [](View* result, const uint8_t* data, uint64_t size, void* user) -> int32_t {
        auto& sync = *static_cast<Gate*>(user);
        sync.address = reinterpret_cast<uintptr_t>(data);
        sync.inside.count_down();
        sync.resume.wait();
        CHECK(size == payload.size() && std::equal(payload.begin(), payload.end(), data));
        *result = {data, size};
        return EBI_RT_OK;
    };
    Root out = 45;
    std::thread worker(
        [&] { CHECK(ebi_rt_v1_view_apply(&out, ctx, source, pin, &gate) == EBI_RT_CLOSED); });
    gate.inside.wait();
    CHECK(gate.address == pinned && stats(ctx).pins == 1);
    uint32_t serial{};
    void* slot{};
    CHECK(ebi_rt_v1_process_claim(&serial, ctx) == EBI_RT_NOT_OWNER && !serial);
    CHECK(ebi_rt_v1_stack_push(&slot, ctx, 1, 1, nullptr) == EBI_RT_NOT_OWNER && !slot);
    CHECK(ebi_rt_v1_sync_enter(ctx, 256, 32) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_view_drop(ctx, source) == EBI_RT_OK);
    CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    CHECK(stats(ctx).objects == 2 && stats(ctx).pinned_skips == 1);
    CHECK(info(ctx, other).generation == 1);
    if (exit) {
        CHECK(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK);
        CHECK(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK);
        CHECK(stats(ctx).objects == 1 && stats(ctx).roots == 0 && stats(ctx).pins == 1);
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_CLOSED);
    }
    gate.resume.count_down();
    worker.join();
    CHECK(out == 45 && stats(ctx).pins == 0);
    if (!exit) {
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
        CHECK(ebi_rt_v1_sync_enter(ctx, 256, 32) == EBI_RT_OK);
        std::thread wrongWorker([&] {
            CHECK(ebi_rt_v1_view_drop(ctx, other) == EBI_RT_NOT_OWNER);
            CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_NOT_OWNER);
        });
        wrongWorker.join();
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
        CHECK(info(ctx, other).generation == 2);
        CHECK(ebi_rt_v1_sync_leave(ctx) == EBI_RT_OK);
#endif
        CHECK(ebi_rt_v1_view_drop(ctx, other) == EBI_RT_OK);
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
    }
    CHECK(stats(ctx).objects == 0 && stats(ctx).reclaimed_objects == 2);
    CHECK(stats(ctx).active_bytes == 0);
}
} // namespace

int main() {
    aliases();
    writePinnedView();
    boundsAndOwnership();
    stagedCollection();
    suspendedRoot(false);
    suspendedRoot(true);
    concurrentStats();
    race(false);
    race(true);
    std::puts("PASS V1 byte roots, relocation across yield/receive, rollback, pinning and exit");
}
