#include "ebi_mailbox.h"
#include "ebi_runtime_test.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#include <pthread.h>

extern "C" void ebi_test_native_slots(size_t bytes, void (*run)(uint8_t*));
#define EBI_TEST_PHYSICAL_STACK 1
#endif

namespace {
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::cerr << __func__ << ':' << __LINE__ << ": " #expr " failed\n";                    \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)
#define OK(call) CHECK((call) == EBI_RT_OK)

using Context = ebi_rt_context;
struct Owner {
    Context* ctx{};
    Owner() { OK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 1, 1)); }
    ~Owner() { ebi_rt_v1_context_destroy(ctx); }
    Owner(const Owner&) = delete;
    Owner& operator=(const Owner&) = delete;
    operator Context*() const { return ctx; }
    void configure(uint64_t quota, uint64_t native = 4096, uint64_t work = 64, uint64_t reserve = 0,
                   uint64_t mode = EBI_RT_MODE_NONPREEMPTIVE) {
        ebi_rt_stack_config cfg{quota, mode, native, work, reserve};
        OK(ebi_rt_v1_stack_configure(ctx, &cfg));
    }
    ebi_rt_stack_stats stats() const {
        ebi_rt_stack_stats s{};
        OK(ebi_rt_v1_stack_stats(&s, ctx));
        CHECK(s.process_bytes + s.native_bytes == s.used_bytes);
        CHECK(s.process_pushes + s.native_pushes == s.frames + s.process_pops + s.native_pops);
        CHECK(s.sync_entries == s.sync_depth + s.sync_leaves);
        return s;
    }
    uint8_t* push(uint64_t size, uint64_t align, void* address = nullptr) {
        void* slot = nullptr;
        OK(ebi_rt_v1_stack_push(&slot, ctx, size, align, address));
        CHECK(slot && !(reinterpret_cast<uintptr_t>(slot) & (align - 1)));
        CHECK(!address || slot == address);
        return static_cast<uint8_t*>(slot);
    }
    void pop(void* slot) { OK(ebi_rt_v1_stack_pop(ctx, slot)); }
};

std::ofstream events;
void record(const char* name, const Owner& p) {
    auto s = p.stats();
    CHECK(!s.frames && !s.used_bytes && !s.sync_depth && !s.native_reserved && !s.work_reserved);
    CHECK(s.process_allocations == s.process_releases);
    events << R"({"case":")" << name << R"(","mode":)" << s.mode << R"(,"quota":)" << s.quota
           << R"(,"peak_bytes":)" << s.peak_bytes << R"(,"process_peak":)" << s.process_peak
           << R"(,"native_peak":)" << s.native_peak << R"(,"process_pushes":)" << s.process_pushes
           << R"(,"native_pushes":)" << s.native_pushes << R"(,"process_allocations":)"
           << s.process_allocations << R"(,"process_releases":)" << s.process_releases
           << R"(,"sync_entries":)" << s.sync_entries << R"(,"sync_leaves":)" << s.sync_leaves
           << R"(,"sync_fallbacks":)" << s.sync_fallbacks << R"(,"last_fallback":)"
           << s.last_fallback << R"(,"limit_failures":)" << s.limit_failures
           << R"(,"exit_reclaims":)" << s.exit_reclaims << R"(,"frames":)" << s.frames
           << R"(,"used_bytes":)" << s.used_bytes << "}\n";
}

void process() {
    Owner p;
    auto s = p.stats();
    CHECK(s.mode == EBI_RT_MODE_UNKNOWN && s.quota == EBI_RT_STACK_DEFAULT_QUOTA);
    CHECK(ebi_rt_v1_stack_stats(nullptr, p) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_configure(p, nullptr) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_pop(nullptr, nullptr) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_push(nullptr, p, 4, 2, nullptr) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_sync_enter(p, 1, 1) != EBI_RT_OK);
    CHECK(p.stats().last_fallback == EBI_RT_FALLBACK_UNKNOWN);
    void* out = &s;
    for (uint64_t a : {uint64_t{0}, uint64_t{3}, UINT64_MAX})
        CHECK(ebi_rt_v1_stack_push(&out, p, 1, a, nullptr) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_push(&out, p, 1, 1, &s) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_push(&out, p, UINT64_MAX, 8, nullptr) == EBI_RT_SYSTEM_LIMIT);
    CHECK(out == &s && !p.stats().process_allocations);

    p.configure(0);
    auto* a = p.push(0, 1);
    auto* b = p.push(0, 64);
    CHECK(a != b && !p.stats().used_bytes && p.stats().frames == 2);
    CHECK(ebi_rt_v1_stack_pop(p, a) == EBI_RT_BADARG);
    OK(ebi_rt_v1_stack_copy(p, a, 0, b, 0, 0));
    p.pop(b);
    p.pop(a);
    CHECK(ebi_rt_v1_stack_pop(p, a) == EBI_RT_BADARG);

    p.configure(1024 * 1024);
    struct Item {
        uint8_t* bytes;
        uint64_t size, before;
    };
    std::vector<Item> items;
    uint64_t top = 0;
    for (unsigned i = 0; i < 80; ++i) {
        const auto alignment = 1u << (i % 14);
        const auto size = i % 7 == 0 ? 8193u : i + 1;
        auto* bytes = p.push(size, alignment);
        items.push_back({bytes, size, top});
        std::memset(bytes, i, size);
        top = ((top + alignment - 1) & ~uint64_t(alignment - 1)) + size;
        CHECK(p.stats().used_bytes == top);
    }
    CHECK(p.stats().process_allocations > 1 && p.stats().process_allocations < items.size());
    ebi_rt_stack_config tooSmall{top - 1, EBI_RT_MODE_UNKNOWN, 0, 0, 0};
    CHECK(ebi_rt_v1_stack_configure(p, &tooSmall) == EBI_RT_BADARG);
    for (auto i = items.size(); i--;) {
        auto [slot, size, before] = items[i];
        CHECK(std::all_of(slot, slot + size, [i](uint8_t bval) { return bval == i; }));
        p.pop(slot);
        CHECK(p.stats().used_bytes == before);
    }
    CHECK(p.stats().peak_bytes == top);
    record("stable_segments", p);
}

void buffers() {
    Owner p, other;
    auto* src = p.push(4, 4);
    auto* dst = p.push(4, 4);
    const uint8_t data[] = {2, 3, 5, 7};
    std::memset(dst, 0, 4);
    OK(ebi_rt_v1_stack_write(p, src, 0, data, 4));
    OK(ebi_rt_v1_stack_write(p, src, 4, nullptr, 0));
    CHECK(ebi_rt_v1_stack_write(p, dst, 1, data, 4) == EBI_RT_BOUNDS);
    CHECK(ebi_rt_v1_stack_write(p, dst + 1, 0, data, 1) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_write(other, dst, 0, data, 4) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_copy(p, src, 0, src, 0, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_copy(p, src, UINT64_MAX, dst, 0, 1) == EBI_RT_BOUNDS);
    CHECK(ebi_rt_v1_stack_copy(p, src, 0, dst, 2, 3) == EBI_RT_BOUNDS);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_WRITE, EBI_RT_TRAP));
    CHECK(ebi_rt_v1_stack_write(p, dst, 0, data, 4) == EBI_RT_TRAP);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_COPY, EBI_RT_TRAP));
    CHECK(ebi_rt_v1_stack_copy(p, src, 0, dst, 0, 4) == EBI_RT_TRAP);
    CHECK(std::all_of(dst, dst + 4, [](uint8_t b) { return !b; }));
    OK(ebi_rt_v1_stack_copy(p, src, 1, dst, 2, 2));
    ebi_rt_binary result{data, 9};
    CHECK(ebi_rt_v1_stack_read(&result, p, src, 1, UINT64_MAX) == EBI_RT_BOUNDS);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_READ, EBI_RT_ENOMEM));
    CHECK(ebi_rt_v1_stack_read(&result, p, src, 0, 4) == EBI_RT_ENOMEM);
    CHECK(result.data == data && result.size == 9);
    OK(ebi_rt_v1_stack_read(&result, p, dst, 2, 2));
    p.pop(dst);
    p.pop(src);
    CHECK(result.size == 2 && !std::memcmp(result.data, data + 1, 2));
    ebi_rt_v1_release_binary(&result);
    record("buffer_snapshot", p);
}

void chunked() {
    Owner p;
    constexpr size_t length = 2 * 65536 + 3;
    auto* bytes = p.push(length, 8);
    for (size_t i = 0; i < length; ++i)
        bytes[i] = static_cast<uint8_t>(i);
    OK(ebi_rt_v1_stack_write(p, bytes, 1, bytes, length - 1));
    for (size_t i = 1; i < length; ++i)
        CHECK(bytes[i] == static_cast<uint8_t>(i - 1));
    OK(ebi_rt_v1_stack_write(p, bytes, 0, bytes + 1, length - 1));
    OK(ebi_rt_test_before_bytes(
        p, EBI_RT_TEST_READ,
        [](void* raw) {
            auto& owner = *static_cast<Owner*>(raw);
            std::thread cancel([&] { CHECK(ebi_rt_v1_context_exit(owner) == EBI_RT_NOT_OWNER); });
            cancel.join();
            OK(ebi_rt_v1_context_exit(owner));
            CHECK(owner.stats().frames == 1 && !owner.stats().process_releases);
        },
        &p));
    ebi_rt_binary snapshot{};
    OK(ebi_rt_v1_stack_read(&snapshot, p, bytes, 0, length - 1));
    CHECK(snapshot.size == length - 1);
    for (size_t i = 0; i < length - 1; ++i)
        CHECK(snapshot.data[i] == static_cast<uint8_t>(i));
    ebi_rt_v1_release_binary(&snapshot);
    ebi_rt_stats stats{};
    OK(ebi_rt_v1_stats(&stats, p));
    CHECK(stats.chunks == 9 && stats.copied_bytes == (length - 1) * 3);
    CHECK(p.stats().exit_reclaims == 1);
    record("chunked_stack_exit", p);
}

void ownership() {
    Owner p;
    uint32_t serial{UINT32_MAX};
    CHECK(ebi_rt_v1_process_leave(p) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_process_claim(nullptr, p) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_resume(&serial, p) == EBI_RESUME_BADARG && serial == UINT32_MAX);
    ebi_rt_binary snapshot{};
    CHECK(ebi_rt_v1_stack_read(&snapshot, p, &serial, 0, 1) == EBI_RT_BADARG);
    CHECK(!snapshot.data && !snapshot.size);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_STACK_PUSH, EBI_RT_TRAP));
    std::thread foreign([&] {
        CHECK(ebi_rt_v1_process_claim(&serial, p) == EBI_RT_NOT_OWNER && serial == UINT32_MAX);
        CHECK(ebi_rt_v1_process_enter(p) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_sync_enter(p, 1, 1) == EBI_RT_NOT_OWNER);
        void* slot{};
        CHECK(ebi_rt_v1_stack_push(&slot, p, 1, 1, nullptr) == EBI_RT_NOT_OWNER && !slot);
        CHECK(ebi_rt_v1_context_exit(p) == EBI_RT_NOT_OWNER);
        ebi_rt_v1_context_destroy(p);
    });
    foreign.join();
    void* failed{};
    CHECK(ebi_rt_v1_stack_push(&failed, p, 1, 1, nullptr) == EBI_RT_TRAP && !failed);
    OK(ebi_rt_v1_process_claim(&serial, p));
    CHECK(serial && serial != UINT32_MAX);
    uint32_t other{};
    CHECK(ebi_rt_v1_process_claim(&other, p) == EBI_RT_NOT_OWNER && !other);
    OK(ebi_rt_v1_process_enter(p));
    CHECK(ebi_rt_v1_process_enter(p) == EBI_RT_NOT_OWNER);
    auto* slot = p.push(1, 1);
    *slot = 17;
    OK(ebi_rt_v1_process_leave(p));
    OK(ebi_rt_v1_process_enter(p));
    CHECK(p.stats().last_process_address == reinterpret_cast<uintptr_t>(slot));
    auto* nested = p.push(8192, 64);
    CHECK(*slot == 17);
    ++*slot;
    p.pop(nested);
    std::thread intruder([&] {
        CHECK(ebi_rt_v1_process_enter(p) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_process_leave(p) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_stack_pop(p, slot) == EBI_RT_NOT_OWNER);
    });
    intruder.join();
    OK(ebi_rt_v1_process_leave(p));
    // Repeatedly create and retire workers to exercise pthread ID reuse.
    for (unsigned i = 0; i < 16; ++i) {
        std::thread idle([&] {
            CHECK(ebi_rt_v1_process_enter(p) == EBI_RT_NOT_OWNER);
            CHECK(ebi_rt_v1_process_leave(p) == EBI_RT_NOT_OWNER);
            CHECK(ebi_rt_v1_stack_pop(p, slot) == EBI_RT_NOT_OWNER);
            CHECK(ebi_rt_v1_context_exit(p) == EBI_RT_NOT_OWNER);
            Owner local;
            OK(ebi_rt_v1_process_claim(&other, local));
            CHECK(other > serial);
        });
        idle.join();
        serial = other;
    }
    OK(ebi_rt_v1_process_enter(p));
    CHECK(*slot == 18);
    p.pop(slot);
    OK(ebi_rt_v1_process_leave(p));
    record("fixed_owner_process_slot", p);
}

void refusal() {
    Owner p;
    auto reject = [&](uint64_t reason) {
        CHECK(ebi_rt_v1_sync_enter(p, 1024, 6) != EBI_RT_OK);
        const auto s = p.stats();
        CHECK(!s.sync_depth && s.last_fallback == reason);
        CHECK(s.last_native_request == 1024 && s.last_work_request == 6);
    };
    p.configure(0, 1024, 6, 0, EBI_RT_MODE_PREEMPTIVE);
    reject(EBI_RT_FALLBACK_PREEMPTIVE);
    p.configure(0, 1024, 5);
    reject(EBI_RT_FALLBACK_BUDGET);
    p.configure(0, 1023, 6);
    reject(EBI_RT_FALLBACK_LIMIT);
    p.configure(0, 1024, 6);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_SYNC_ENTER, EBI_RT_TRAP));
    reject(EBI_RT_FALLBACK_FAULT);
    p.configure(0, 1024, 6, UINT64_MAX);
#ifdef EBI_TEST_PHYSICAL_STACK
    reject(EBI_RT_FALLBACK_HEADROOM);
#else
    reject(EBI_RT_FALLBACK_UNAVAILABLE);
#endif
    CHECK(ebi_rt_v1_sync_leave(p) == EBI_RT_BADARG);
    record("native_unavailable", p);
}

void busy() {
    Owner p;
    p.configure(16);
    ebi_rt_handle handle{};
    OK(ebi_rt_test_before_bytes(
        p, EBI_RT_TEST_ALLOC,
        [](void* raw) {
            auto* ctx = static_cast<Context*>(raw);
            std::thread worker([&] {
                CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_NOT_OWNER);
                CHECK(ebi_rt_v1_sync_enter(ctx, 32, 1) == EBI_RT_NOT_OWNER);
            });
            worker.join();
        },
        p.ctx));
    OK(ebi_rt_v1_alloc(&handle, p, 1));
    OK(ebi_rt_v1_process_enter(p));
    OK(ebi_rt_v1_free(p, handle));
    OK(ebi_rt_v1_process_leave(p));
    record("active_byte_transfer", p);
}

#ifdef EBI_TEST_PHYSICAL_STACK
void deep(uint8_t* bytes) {
    Owner p;
    p.configure(32, 4096, 16);
    for (size_t i = 0; i < 16; ++i) {
        OK(ebi_rt_v1_sync_enter(p, 256, 1));
        p.push(2, 2, bytes + 2 * i);
    }
    CHECK(p.stats().frames == 16 && p.stats().sync_depth == 16);
    CHECK(ebi_rt_v1_sync_enter(p, 1, 1) != EBI_RT_OK);
    for (size_t i = 16; i--;) {
        p.pop(bytes + 2 * i);
        OK(ebi_rt_v1_sync_leave(p));
    }
    CHECK(!p.stats().process_allocations);
    record("nested_intervals", p);
}

void nested(uint8_t* memory) {
    Owner p;
    p.configure(128, 4096, 16);
    OK(ebi_rt_v1_process_enter(p));
    auto* process = p.push(1, 1);
    *process = 42;
    OK(ebi_rt_v1_sync_enter(p, 2048, 12));
    CHECK(ebi_rt_v1_process_leave(p) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_pop(p, process) == EBI_RT_BADARG);
    auto* native = p.push(4, 4, memory);
    CHECK(p.stats().last_native_address == reinterpret_cast<uintptr_t>(memory));
    CHECK(p.stats().used_bytes == 8 && p.stats().native_bytes == 7);
    void* old = process;
    CHECK(ebi_rt_v1_stack_push(&old, p, 8, 8, memory + 1) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_push(&old, p, 8, 1, memory + 1) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_push(&old, p, 1, 1, process) == EBI_RT_BADARG);
    CHECK(old == process);
    OK(ebi_rt_v1_stack_copy(p, process, 0, native, 3, 1));
    CHECK(memory[3] == 42);
    CHECK(ebi_rt_v1_sync_leave(p) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_sync_enter(p, 2049, 4) != EBI_RT_OK);
    CHECK(p.stats().last_fallback == EBI_RT_FALLBACK_LIMIT);
    CHECK(ebi_rt_v1_sync_enter(p, 2048, 5) != EBI_RT_OK);
    CHECK(p.stats().last_fallback == EBI_RT_FALLBACK_BUDGET);
    OK(ebi_rt_v1_sync_enter(p, 2048, 4));
    CHECK(ebi_rt_v1_stack_pop(p, native) == EBI_RT_BADARG);
    CHECK(p.stats().native_reserved == 4096 && p.stats().work_reserved == 16);
    auto* inner = p.push(16, 16, memory + 16);
    p.pop(inner);
    OK(ebi_rt_v1_sync_leave(p));
    CHECK(memory[3] == 42 && p.stats().native_reserved == 2048);
    ebi_rt_stack_config change{128, EBI_RT_MODE_PREEMPTIVE, 1024, 64, 0};
    CHECK(ebi_rt_v1_stack_configure(p, &change) == EBI_RT_BADARG);
    std::thread intruder([&] {
        ebi_rt_handle handle = 0;
        CHECK(ebi_rt_v1_alloc(&handle, p, 1) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_stack_push(&old, p, 1, 1, nullptr) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_stack_write(p, native, 0, process, 1) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_stack_pop(p, native) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_sync_enter(p, 64, 1) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_sync_leave(p) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_stack_configure(p, &change) == EBI_RT_NOT_OWNER);
    });
    intruder.join();
    CHECK(memory[3] == 42 && old == process);
    p.pop(native);
    OK(ebi_rt_v1_sync_leave(p));
    OK(ebi_rt_v1_stack_configure(p, &change));
    CHECK(ebi_rt_v1_sync_enter(p, 64, 1) != EBI_RT_OK);
    CHECK(p.stats().last_fallback == EBI_RT_FALLBACK_PREEMPTIVE);
    CHECK(*process == 42);
    p.pop(process);
    OK(ebi_rt_v1_process_leave(p));
    record("native_nested", p);
}

void physical() {
    // This thread has less usable stack than the logical native limit.
    pthread_attr_t attr;
    pthread_t thread;
    OK(pthread_attr_init(&attr));
    OK(pthread_attr_setstacksize(&attr, 512 * 1024));
    OK(pthread_create(
        &thread, &attr,
        [](void*) -> void* {
            Owner p;
            p.configure(0, 1024 * 1024, 1);
            CHECK(ebi_rt_v1_sync_enter(p, 1024 * 1024, 1) != EBI_RT_OK);
            const auto s = p.stats();
            CHECK(s.last_fallback == EBI_RT_FALLBACK_HEADROOM && s.last_headroom < 512 * 1024);
            OK(ebi_rt_v1_sync_enter(p, 1024, 1));
            OK(ebi_rt_v1_sync_leave(p));
            record("physical_headroom", p);
            return nullptr;
        },
        nullptr));
    OK(pthread_attr_destroy(&attr));
    OK(pthread_join(thread, nullptr));
}
#endif

void rollback(uint8_t* native) {
    Owner p;
    p.configure(17);
    if (native)
        OK(ebi_rt_v1_sync_enter(p, 4096, 64));
    auto* outer = p.push(3, 1, native);
    *outer = 19;
    auto* address = native ? native + 16 : nullptr;
    uint8_t marker{};
    auto& guard = address ? *address : marker;
    guard = 91;
    void* old = outer;
    CHECK(ebi_rt_v1_stack_push(&old, p, 2, 16, address) == EBI_RT_SYSTEM_LIMIT);
    OK(ebi_rt_test_fail_next(p, EBI_RT_TEST_STACK_PUSH, EBI_RT_ENOMEM));
    CHECK(ebi_rt_v1_stack_push(&old, p, 1, 16, address) == EBI_RT_SYSTEM_LIMIT);
    CHECK(p.stats().used_bytes == 3 && p.stats().limit_failures == 2);
    CHECK(*outer == 19 && guard == 91 && old == outer);
    for (int stage : {1, 2}) {
        auto* result = p.push(1, 16, address);
        try {
            if (stage == 1)
                throw 1;
            *result = 73;
            throw 2;
        } catch (int reason) {
            p.pop(result);
            CHECK(stage == reason && p.stats().used_bytes == 3 && *outer == 19);
        }
    }
    p.pop(outer);
    if (native)
        OK(ebi_rt_v1_sync_leave(p));
    CHECK(p.stats().peak_bytes == 17 && p.stats().process_allocations == !native);
    record(native ? "native_rollback" : "process_rollback", p);
}

void reuse(uint8_t* native, unsigned count) {
    Owner p;
    p.configure(24, 4096, count);
    if (native)
        OK(ebi_rt_v1_sync_enter(p, 4096, count));
    auto* result = p.push(8, 8, native);
    for (unsigned i = 0; i < count; ++i) {
        auto* temp = p.push(8, 16, native ? native + 16 : nullptr);
        *temp = static_cast<uint8_t>(i);
        *result = *temp;
        p.pop(temp);
    }
    CHECK(*result == static_cast<uint8_t>(count - 1));
    p.pop(result);
    if (native)
        OK(ebi_rt_v1_sync_leave(p));
    const auto s = p.stats();
    CHECK(s.peak_bytes == 24 && s.process_allocations == !native);
    CHECK((native ? s.native_pushes : s.process_pushes) == count + 1);
    record(native ? "native_slot_reuse" : "process_slot_reuse", p);
}

void shortCalls() {
    Owner p;
    p.configure(2);
    OK(ebi_rt_v1_process_enter(p));
    for (unsigned i = 0; i < 100000; ++i) {
        auto* slot = p.push(2, 1);
        *slot = static_cast<uint8_t>(i);
        p.pop(slot);
    }
    auto stats = p.stats();
    CHECK(!stats.used_bytes && !stats.frames && stats.peak_bytes == 2 &&
          stats.process_pushes == 100000 && stats.process_pops == 100000 &&
          stats.process_allocations == 1 && !stats.process_releases);
    auto* prior = reinterpret_cast<void*>(stats.last_process_address);
    CHECK(ebi_rt_v1_stack_write(p, prior, 0, nullptr, 0) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_stack_pop(p, prior) == EBI_RT_BADARG);
    p.configure(1);
    void* result{};
    CHECK(ebi_rt_v1_stack_push(&result, p, 2, 1, nullptr) == EBI_RT_SYSTEM_LIMIT);
    CHECK(!result && !p.stats().used_bytes && p.stats().limit_failures == 1);
    OK(ebi_rt_v1_process_leave(p));
    CHECK(p.stats().process_releases == 1);
    record("reuse_empty_block_during_turn", p);
}

void cancellation(uint8_t* native, bool protectedEntry) {
    Owner p;
    if (protectedEntry)
        OK(ebi_rt_v1_process_enter(p));
    auto* process = p.push(4, 4);
    *process = 12;
    if (native) {
        *native = 25;
        p.configure(8);
        OK(ebi_rt_v1_sync_enter(p, 4096, 64));
        p.push(1, 1, native);
    }
    std::thread cancel([&] { CHECK(ebi_rt_v1_context_exit(p) == EBI_RT_NOT_OWNER); });
    cancel.join();
    OK(ebi_rt_v1_context_exit(p));
    void* out = nullptr;
    CHECK(ebi_rt_v1_stack_push(&out, p, 1, 1, nullptr) == EBI_RT_CLOSED);
    CHECK(ebi_rt_v1_process_enter(p) == EBI_RT_CLOSED);
    if (native) {
        CHECK(*process == 12 && *native == 25 && p.stats().frames == 2);
        p.pop(native);
        OK(ebi_rt_v1_sync_leave(p));
    }
    if (protectedEntry) {
        CHECK(p.stats().frames == 1 && *process == 12);
        OK(ebi_rt_v1_process_leave(p));
        CHECK(p.stats().process_releases == 1);
    }
    OK(ebi_rt_v1_context_exit(p));
    CHECK(p.stats().exit_reclaims == 1 && !p.stats().frames);
    CHECK(ebi_rt_v1_stack_pop(p, process) == EBI_RT_CLOSED);
    record(protectedEntry ? (native ? "process_and_native_exit" : "active_process_exit")
                          : (native ? "deferred_exit" : "parked_process_exit"),
           p);
}

void intervals(uint8_t* slots) {
    rollback(slots);
    cancellation(slots, false);
    cancellation(slots, true);
    for (unsigned count : {1, 10000, 100000})
        reuse(slots, count);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 2);
    events.open(argv[1]);
    CHECK(events);
    process();
    buffers();
    chunked();
    ownership();
    refusal();
    busy();
    shortCalls();
    intervals(nullptr);
#ifdef EBI_TEST_PHYSICAL_STACK
    ebi_test_native_slots(64, [](uint8_t* slots) {
        CHECK(reinterpret_cast<uintptr_t>(slots) % 64 == 0);
        deep(slots);
        physical();
        nested(slots);
        intervals(slots);
    });
#endif
    events.close();
    CHECK(events);
    std::cout << "PASS V1 process stack, synchronous intervals and cleanup\n";
}
