#include "ebi_mailbox.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <latch>
#include <memory>
#include <string>
#include <thread>

namespace {
using Context = ebi_rt_context;
using namespace std::chrono_literals;
static_assert(sizeof(ebi_rt_mailbox_stats) == 10 * sizeof(uint64_t));

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::cerr << __func__ << ':' << __LINE__ << ": " #expr " failed\n";                    \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)
#define OK(call) CHECK((call) == EBI_RT_OK)

struct Owner {
    Context* ctx{};
    Owner() { OK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 4096, 4096)); }
    ~Owner() { ebi_rt_v1_context_destroy(ctx); }
    Owner(const Owner&) = delete;
    Owner& operator=(const Owner&) = delete;
    operator Context*() const { return ctx; }
};

ebi_rt_mailbox_stats stats(Context* ctx) {
    ebi_rt_mailbox_stats s{};
    OK(ebi_rt_v1_mailbox_stats(&s, ctx));
    CHECK(s.sends == s.queued + s.receives + s.exit_discards);
    CHECK(s.suspensions == s.resumes + s.pending + s.cancellations);
    CHECK(s.pending <= 1 && (s.pending || !s.saved_bytes));
    return s;
}

uint32_t pendingKind(Context* ctx) {
    uint32_t kind = UINT32_MAX;
    OK(ebi_rt_v1_pending_kind(&kind, ctx));
    return kind;
}

ebi_rt_stack_stats stack(Context* ctx) {
    ebi_rt_stack_stats s{};
    OK(ebi_rt_v1_stack_stats(&s, ctx));
    return s;
}

// Run on a foreign thread while the owner is waiting for this probe to finish.
void rejectExecution(Context* ctx) {
    const auto before = stats(ctx);
    const auto kind = pendingKind(ctx);
    CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_sync_enter(ctx, 2048, 64) == EBI_RT_NOT_OWNER);
    alignas(16) uint64_t out[] = {111, 222};
    CHECK(ebi_rt_v1_resume(out, ctx) == EBI_RESUME_NOT_OWNER);
    CHECK(out[0] == 111 && out[1] == 222);
    const auto after = stats(ctx);
    CHECK(!std::memcmp(&before, &after, sizeof(before)) && pendingKind(ctx) == kind);
}

void rejectTakeover(Context* ctx) {
    rejectExecution(ctx);
    CHECK(ebi_rt_v1_context_exit(ctx) == EBI_RT_NOT_OWNER);
}

void report(std::ostream& stream, const char* name, Context* ctx) {
    const auto s = stats(ctx);
    CHECK(!s.pending && !s.queued && pendingKind(ctx) == EBI_RT_PENDING_NONE);
    stream << "  {\"case\":\"" << name << "\",\"sent\":" << s.sends
           << ",\"consumed\":" << s.receives << ",\"timeouts\":" << s.timeouts
           << ",\"suspensions\":" << s.suspensions << ",\"resumes\":" << s.resumes
           << ",\"cancelled\":" << s.cancellations << ",\"discarded\":" << s.exit_discards << '}';
}

int32_t selected(void* out, Context*, const void* saved, uint32_t index) {
    CHECK(!saved);
    *static_cast<uint32_t*>(out) = index;
    return 0;
}

uint32_t poll(Context* ctx, const char* atom) {
    uint32_t index = UINT32_MAX;
    OK(ebi_rt_v1_process_enter(ctx));
    OK(ebi_rt_v1_receive(&index, ctx, &atom, 1, 0, nullptr, 0, selected));
    OK(ebi_rt_v1_process_leave(ctx));
    return index;
}

void ordering(std::ostream& stream) {
    Owner owner, peer;
    const char* atoms[] = {"a", "b", "b"};
    uint32_t i = UINT32_MAX;
    CHECK(ebi_rt_v1_receive(&i, owner, atoms, 3, 0, nullptr, 0, selected) == EBI_RT_NOT_OWNER);
    OK(ebi_rt_v1_process_enter(owner));
    char incoming[] = "b";
    OK(ebi_rt_v1_send_atom(owner, "keep"));
    OK(ebi_rt_v1_send_atom(owner, incoming));
    incoming[0] = 'x';
    OK(ebi_rt_v1_send_atom(owner, "a"));
    CHECK(poll(peer, "a") == 1);
    CHECK(ebi_rt_v1_send_atom(owner, nullptr) == EBI_RT_BADARG);
    const char* bad[] = {"b", nullptr};
    CHECK(ebi_rt_v1_receive(&i, owner, bad, 2, 0, nullptr, 0, selected) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_receive(&i, owner, atoms, 3, 0, nullptr, 1, selected) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_receive(&i, owner, atoms, 3, 0, nullptr, 0, nullptr) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_receive(&i, owner, atoms, 3, 0, atoms, UINT64_MAX, selected) ==
          EBI_RT_SYSTEM_LIMIT);
    CHECK(i == UINT32_MAX && stats(owner).queued == 3);
    std::thread other([&] {
        CHECK(ebi_rt_v1_receive(&i, owner, atoms, 3, 0, nullptr, 0, selected) == EBI_RT_NOT_OWNER);
    });
    other.join();
    OK(ebi_rt_v1_receive(&i, owner, atoms, 3, 0, nullptr, 0, selected));
    CHECK(i == 1); // Earlier message beats an earlier clause, duplicate clause loses.
    OK(ebi_rt_v1_receive(&i, owner, atoms, 3, 0, nullptr, 0, selected));
    CHECK(i == 0);
    OK(ebi_rt_v1_receive(&i, owner, atoms, 3, 0, nullptr, 0, selected));
    CHECK(i == 3 && stats(owner).queued == 1);
    OK(ebi_rt_v1_receive(&i, owner, nullptr, 0, 0, nullptr, 0, selected));
    CHECK(i == 0);
    OK(ebi_rt_v1_process_leave(owner));
    CHECK(poll(owner, "keep") == 0);
    CHECK(ebi_rt_v1_resume(&i, owner) == EBI_RESUME_BADARG);
    report(stream, "selective", owner);
}

struct Frame {
    void* slot;
    ebi_rt_handle handle;
    uint8_t byte;
};

int32_t second(void* out, Context* ctx, const void* raw, uint32_t index) {
    CHECK(index == 0 && reinterpret_cast<uintptr_t>(raw) % 16 == 0);
    Frame state{};
    std::memcpy(&state, raw, sizeof(state));
    CHECK(state.byte == 43 && *static_cast<uint8_t*>(state.slot) == 21);
    OK(ebi_rt_v1_drop(ctx, state.handle));
    OK(ebi_rt_v1_stack_pop(ctx, state.slot));
    *static_cast<uint32_t*>(out) = state.byte;
    return 0;
}

int32_t first(void* out, Context* ctx, const void* raw, uint32_t index) {
    CHECK(index == 1 && raw && reinterpret_cast<uintptr_t>(raw) % 16 == 0);
    Frame state{};
    std::memcpy(&state, raw, sizeof(state));
    CHECK(state.byte == 42 && !stats(ctx).pending);
    CHECK(ebi_rt_v1_resume(out, ctx) == EBI_RESUME_NOT_OWNER);
    ++state.byte;
    const char* atom = "again";
    uint32_t i = UINT32_MAX;
    CHECK(ebi_rt_v1_receive(&i, ctx, &atom, 1, UINT64_MAX, &state, sizeof(state), second) ==
          EBI_RT_WAITING);
    CHECK(i == UINT32_MAX);
    return EBI_RESUME_WAITING;
}

void fixedOwner(std::ostream& stream) {
    Owner ctx;
    const ebi_rt_stack_config config{4096, EBI_RT_MODE_NONPREEMPTIVE, 8192, 256, 0};
    OK(ebi_rt_v1_stack_configure(ctx, &config));
    std::thread beforeEntry(rejectExecution, ctx.ctx);
    beforeEntry.join();
    OK(ebi_rt_v1_process_enter(ctx));
    Frame state{nullptr, 0, 42};
    OK(ebi_rt_v1_alloc(&state.handle, ctx, 8));
    OK(ebi_rt_v1_stack_push(&state.slot, ctx, 1, 1, nullptr));
    *static_cast<uint8_t*>(state.slot) = 21;
    OK(ebi_rt_v1_process_leave(ctx));
    // Releasing the execution interval never hands off private resources.
    std::thread idle([&] {
        rejectTakeover(ctx);
        CHECK(ebi_rt_v1_stack_pop(ctx, state.slot) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_drop(ctx, state.handle) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_set_quota(ctx, 8192) == EBI_RT_NOT_OWNER);
        ebi_rt_handle handle = 123;
        CHECK(ebi_rt_v1_alloc(&handle, ctx, 8) == EBI_RT_NOT_OWNER && handle == 123);
        ebi_rt_stats resources{};
        OK(ebi_rt_v1_stats(&resources, ctx));
        CHECK(resources.quota == 4096 && resources.live_handles == 1 &&
              resources.active_bytes == 8);
        CHECK(stack(ctx).frames == 1 && !stack(ctx).sync_depth);
    });
    idle.join();
    OK(ebi_rt_v1_process_enter(ctx));
    char middle[] = "middle";
    const char* atoms[] = {"other", middle};
    uint32_t i = UINT32_MAX;
    CHECK(ebi_rt_v1_receive(&i, ctx, atoms, 2, UINT64_MAX - 1, &state, sizeof(state), first) ==
          EBI_RT_WAITING);
    state.byte = 0;
    middle[0] = 'x';
    CHECK(ebi_rt_v1_receive(&i, ctx, atoms, 2, 0, nullptr, 0, selected) == EBI_RT_BADARG);
    OK(ebi_rt_v1_process_leave(ctx));
    CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_WAITING);
    CHECK(ebi_rt_v1_stack_pop(ctx, state.slot) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_drop(ctx, state.handle) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_resume(nullptr, ctx) == EBI_RESUME_BADARG);
    OK(ebi_rt_v1_send_atom(ctx, "survives"));
    CHECK(ebi_rt_v1_resume(&i, ctx) == EBI_RESUME_WAITING && i == UINT32_MAX);
    CHECK(stats(ctx).saved_bytes == sizeof(Frame));
    std::thread sender([&] {
        rejectTakeover(ctx);
        OK(ebi_rt_v1_send_atom(ctx, "middle"));
        rejectTakeover(ctx);
    });
    sender.join();
    CHECK(stats(ctx).queued == 2 && !stats(ctx).resumes && stats(ctx).saved_bytes == sizeof(Frame));
    CHECK(ebi_rt_v1_resume(&i, ctx) == EBI_RESUME_WAITING && i == UINT32_MAX);
    CHECK(stats(ctx).resumes == 1 && stats(ctx).pending == 1);
    OK(ebi_rt_v1_send_atom(ctx, "again"));
    CHECK(ebi_rt_v1_resume(&i, ctx) == 0 && i == 43);
    CHECK(ebi_rt_v1_resume(&i, ctx) == EBI_RESUME_BADARG && i == 43);
    CHECK(poll(ctx, "survives") == 0);
    auto s = stack(ctx);
    CHECK(!s.frames && s.process_pushes == 1 && s.process_pops == 1);
    ebi_rt_stats resources{};
    OK(ebi_rt_v1_stats(&resources, ctx));
    CHECK(!resources.active_bytes && resources.implicit_drops == 1);
    report(stream, "fixed_owner", ctx);
}

void deadlines(std::ostream& stream) {
    Owner early, late;
    const char* atom = "on_time";
    uint32_t i = UINT32_MAX;
    for (Context* ctx : {early.ctx, late.ctx}) {
        OK(ebi_rt_v1_process_enter(ctx));
        CHECK(ebi_rt_v1_receive(&i, ctx, &atom, 1, 50, nullptr, 0, selected) == EBI_RT_WAITING);
        if (ctx == early.ctx)
            OK(ebi_rt_v1_send_atom(ctx, atom));
        OK(ebi_rt_v1_process_leave(ctx));
    }
    std::this_thread::sleep_for(70ms);
    // Both polls happen late. Only the message sent before expiry wins.
    std::thread sender([&] {
        OK(ebi_rt_v1_send_atom(late, atom));
        rejectTakeover(early);
        rejectTakeover(late);
    });
    sender.join();
    CHECK(ebi_rt_v1_resume(&i, early) == 0 && i == 0);
    CHECK(ebi_rt_v1_resume(&i, late) == 0 && i == 1);
    CHECK(stats(late).timeouts == 1 && poll(late, atom) == 0);
    report(stream, "timely_delivery", early);
    stream << ",\n";
    report(stream, "late_delivery", late);
}

struct Race {
    std::latch entered{1}, release{1};
    void* slot{};
};

int32_t paused(void*, Context* ctx, const void* raw, uint32_t index) {
    CHECK(index == 0);
    Race* race{};
    std::memcpy(&race, raw, sizeof(race));
    race->entered.count_down();
    race->release.wait();
    // Owner exit defers retirement of the active callback's process stack.
    OK(ebi_rt_v1_context_exit(ctx));
    CHECK(stack(ctx).frames == 1);
    CHECK(*static_cast<uint8_t*>(race->slot) == 15);
    return 9;
}

void cancellation(std::ostream& stream) {
    for (bool active : {false, true}) {
        Owner ctx;
        auto race = std::make_unique<Race>();
        auto* address = race.get();
        OK(ebi_rt_v1_process_enter(ctx));
        OK(ebi_rt_v1_stack_push(&race->slot, ctx, 1, 1, nullptr));
        *static_cast<uint8_t*>(race->slot) = 15;
        const char* atom = "run";
        uint32_t out = 55;
        CHECK(ebi_rt_v1_receive(&out, ctx, &atom, 1, UINT64_MAX, &address, sizeof(address),
                                paused) == EBI_RT_WAITING);
        OK(ebi_rt_v1_process_leave(ctx));
        OK(ebi_rt_v1_send_atom(ctx, "unused"));
        if (active) {
            OK(ebi_rt_v1_send_atom(ctx, atom));
            std::thread other([&] {
                race->entered.wait();
                rejectTakeover(ctx);
                CHECK(stack(ctx).frames == 1 && stats(ctx).queued == 1);
                race->release.count_down();
            });
            CHECK(ebi_rt_v1_resume(&out, ctx) == 9 && out == 55);
            other.join();
        } else {
            OK(ebi_rt_v1_context_exit(ctx));
        }
        OK(ebi_rt_v1_context_exit(ctx));
        CHECK(ebi_rt_v1_resume(&out, ctx) == EBI_RESUME_CLOSED && out == 55);
        CHECK(ebi_rt_v1_send_atom(ctx, atom) == EBI_RT_CLOSED);
        CHECK(stats(ctx).cancellations == uint64_t(!active) && stats(ctx).exit_discards == 1);
        CHECK(stack(ctx).frames == 0 && stack(ctx).exit_reclaims == 1);
        stream << ",\n";
        report(stream, active ? "active_exit" : "parked_exit", ctx);
    }
}

int32_t unwind(void*, Context* ctx, const void*, uint32_t) {
    void* slot = nullptr;
    OK(ebi_rt_v1_stack_push(&slot, ctx, 16, 8, nullptr));
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
    OK(ebi_rt_v1_sync_enter(ctx, 2048, 128));
    uint32_t i = 88;
    CHECK(ebi_rt_v1_receive(&i, ctx, nullptr, 0, 0, nullptr, 0, selected) == EBI_RT_BADARG);
    CHECK(i == 88);
#endif
    throw 1;
}

void foreignException(std::ostream& stream) {
    Owner ctx;
    const ebi_rt_stack_config config{4096, EBI_RT_MODE_NONPREEMPTIVE, 8192, 256, 0};
    OK(ebi_rt_v1_stack_configure(ctx, &config));
    OK(ebi_rt_v1_process_enter(ctx));
    const char* atom = "go";
    uint32_t index = 12;
    CHECK(ebi_rt_v1_receive(&index, ctx, &atom, 1, UINT64_MAX, nullptr, 0, unwind) ==
          EBI_RT_WAITING);
    OK(ebi_rt_v1_process_leave(ctx));
    OK(ebi_rt_v1_send_atom(ctx, atom));
    CHECK(ebi_rt_v1_resume(&index, ctx) == EBI_RESUME_TRAP && index == 12);
    CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_CLOSED);
    auto s = stack(ctx);
    CHECK(!s.frames && !s.sync_depth && s.exit_reclaims == 1 && s.sync_entries == s.sync_leaves);
    report(stream, "foreign_exception", ctx);
}

void concurrentSenders(std::ostream& stream) {
    Owner ctx;
    constexpr uint32_t producers = 4, messages = 64;
    std::array<std::string, producers * messages> names;
    std::array<const char*, producers * messages> clauses;
    for (unsigned i = 0; i < clauses.size(); ++i) {
        names[i] = "atom_" + std::to_string(i);
        clauses[i] = names[i].c_str();
    }
    std::array<std::thread, producers> threads;
    std::latch start(producers);
    OK(ebi_rt_v1_process_enter(ctx));
    for (uint32_t i = 0; i < producers; ++i) {
        threads[i] = std::thread([&, i] {
            start.arrive_and_wait();
            for (uint32_t n = 0; n < messages; ++n)
                OK(ebi_rt_v1_send_atom(ctx, clauses[i * messages + n]));
        });
    }
    for (auto& thread : threads)
        thread.join();

    // The scheduler can interleave senders freely. The sequence from each
    // individual sender must survive, with no duplicate or missing atoms.
    std::array<uint32_t, producers> seen{};
    for (uint32_t n = 0; n < clauses.size(); ++n) {
        uint32_t i = UINT32_MAX;
        OK(ebi_rt_v1_receive(&i, ctx, clauses.data(), clauses.size(), 0, nullptr, 0, selected));
        CHECK(i < clauses.size() && seen[i / messages]++ == i % messages);
    }
    OK(ebi_rt_v1_process_leave(ctx));
    for (auto n : seen)
        CHECK(n == messages);
    report(stream, "concurrent_senders", ctx);
}

constexpr uint32_t rounds = 10000;
int32_t tick(void* out, Context* ctx, const void* raw, uint32_t index) {
    uint32_t counter{};
    std::memcpy(&counter, raw, sizeof(counter));
    CHECK(index == 0 && counter < rounds);
    if (++counter == rounds) {
        *static_cast<uint32_t*>(out) = counter;
        return 0;
    }
    const char* atom = "tick";
    CHECK(ebi_rt_v1_receive(&index, ctx, &atom, 1, UINT64_MAX, &counter, sizeof(counter), tick) ==
          EBI_RT_WAITING);
    return EBI_RESUME_WAITING;
}

void manyWaits(std::ostream& stream) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    const char* atom = "tick";
    uint32_t counter = 0, index = UINT32_MAX;
    CHECK(ebi_rt_v1_receive(&index, ctx, &atom, 1, UINT64_MAX, &counter, sizeof(counter), tick) ==
          EBI_RT_WAITING);
    OK(ebi_rt_v1_process_leave(ctx));
    for (uint32_t i = 0; i < rounds; ++i) {
        CHECK(stats(ctx).saved_bytes == sizeof(counter));
        CHECK(index == UINT32_MAX);
        OK(ebi_rt_v1_send_atom(ctx, atom));
        CHECK(ebi_rt_v1_resume(&index, ctx) == (i + 1 == rounds ? 0 : EBI_RESUME_WAITING));
    }
    CHECK(index == rounds && stats(ctx).resumes == rounds);
    report(stream, "repeated_wait", ctx);
}

int32_t unexpectedStart(void*, Context*, const void*) {
    std::abort();
}
int32_t unexpectedComplete(void*, Context*, const void*, void*, int32_t) {
    std::abort();
}

int32_t scalarStart(void* child, Context*, const void* state) {
    CHECK(!state && child && reinterpret_cast<uintptr_t>(child) % 16 == 0);
    std::memset(child, 0x7b, 16);
    return 0;
}

int32_t scalarComplete(void* out, Context*, const void* state, void* child, int32_t result) {
    CHECK(!state && child != out && !result);
    for (unsigned i = 0; i < 16; ++i)
        CHECK(static_cast<uint8_t*>(child)[i] == 0x7b);
    *static_cast<uint32_t*>(out) = 77;
    return 0;
}

void invokeChecks(std::ostream& stream) {
    Owner ctx;
    uint32_t out = 44;
    auto call = [&] {
        return ebi_rt_v1_invoke(&out, ctx, nullptr, nullptr, 0, scalarStart, scalarComplete);
    };
    CHECK(call() == EBI_RESUME_NOT_OWNER);
    const ebi_rt_stack_config config{4096, EBI_RT_MODE_NONPREEMPTIVE, 8192, 256, 0};
    OK(ebi_rt_v1_stack_configure(ctx, &config));
    OK(ebi_rt_v1_process_enter(ctx));
    std::thread other([&] { CHECK(call() == EBI_RESUME_NOT_OWNER); });
    other.join();
    CHECK(ebi_rt_v1_invoke(nullptr, ctx, nullptr, nullptr, 0, scalarStart, scalarComplete) ==
          EBI_RESUME_BADARG);
    CHECK(ebi_rt_v1_invoke(&out, ctx, &out, nullptr, 0, scalarStart, scalarComplete) ==
          EBI_RESUME_BADARG);
    CHECK(ebi_rt_v1_invoke(&out, ctx, nullptr, nullptr, 1, scalarStart, scalarComplete) ==
          EBI_RESUME_BADARG);
    CHECK(ebi_rt_v1_invoke(&out, ctx, nullptr, nullptr, 0, nullptr, scalarComplete) ==
          EBI_RESUME_BADARG);
    CHECK(ebi_rt_v1_invoke(&out, ctx, nullptr, nullptr, 0, scalarStart, nullptr) ==
          EBI_RESUME_BADARG);
    if (ebi_rt_v1_sync_enter(ctx, 2048, 64) == EBI_RT_OK) {
        CHECK(call() == EBI_RESUME_BADARG);
        OK(ebi_rt_v1_sync_leave(ctx));
    }
    CHECK(out == 44 && call() == 0 && out == 77);

    // The original state is needed for cleanup if the call cannot even
    // reserve the parent. A failed reservation may itself enter a handler.
    struct Input {
        const void* original;
        void* slot;
    } source{&source, nullptr};
    OK(ebi_rt_v1_stack_push(&source.slot, ctx, 2, 1, nullptr));
    auto failure = [](void*, Context* context, const void* raw, void* child,
                      int32_t result) -> int32_t {
        const auto& input = *static_cast<const Input*>(raw);
        CHECK(raw == input.original && !child && result == EBI_RESUME_SYSTEM_LIMIT);
        OK(ebi_rt_v1_stack_pop(context, input.slot));
        uint32_t index = 99;
        const char* atom = "recover";
        CHECK(ebi_rt_v1_receive(&index, context, &atom, 1, UINT64_MAX, nullptr, 0, selected) ==
              EBI_RT_WAITING);
        return EBI_RESUME_WAITING;
    };
    CHECK(ebi_rt_v1_invoke(&out, ctx, source.slot, &source, UINT64_MAX, unexpectedStart, failure) ==
          EBI_RESUME_WAITING);
    CHECK(out == 77 && !stack(ctx).frames && !stats(ctx).saved_bytes);
    CHECK(call() == EBI_RESUME_BADARG);
    OK(ebi_rt_v1_process_leave(ctx));
    OK(ebi_rt_v1_send_atom(ctx, "recover"));
    CHECK(ebi_rt_v1_resume(&out, ctx) == 0 && out == 0);
    OK(ebi_rt_v1_context_exit(ctx));
    CHECK(call() == EBI_RESUME_CLOSED);
    report(stream, "invoke_checks", ctx);
}

struct Trace {
    std::string events;
    void* slot{};
    void* destinations[4]{};
};
struct Call {
    Trace* trace;
    unsigned level;
    uint64_t marker;
};
struct Stage {
    Trace* trace;
    unsigned step;
};
constexpr const char* phases[] = {"a", "b", "c", "d", "e"};
constexpr uint64_t token = UINT64_C(0x1234567887654321);

template <class T>
T restore(const void* state) {
    CHECK(state && reinterpret_cast<uintptr_t>(state) % 16 == 0);
    T value;
    std::memcpy(&value, state, sizeof(value));
    return value;
}

int32_t waitFor(void* out, Context* ctx, Stage stage);
int32_t continueStage(void* out, Context* ctx, const void* state, uint32_t index) {
    auto [trace, step] = restore<Stage>(state);
    CHECK(index == 0 && step < 5 && !stats(ctx).pending);
    trace->events += phases[step];
    if (step < 2) {
        CHECK(out == trace->destinations[2]);
        // Wait twice in the same child before reporting a recoverable error.
        return step ? 1 : waitFor(out, ctx, {trace, 1});
    }
    if (step == 2)
        CHECK(out == trace->slot);
    if (step == 3)
        CHECK(out == trace->destinations[3]);
    *static_cast<uint64_t*>(out) = 100 + step;
    return 0;
}

int32_t waitFor(void* out, Context* ctx, Stage stage) {
    uint32_t index = 99;
    auto status = ebi_rt_v1_receive(&index, ctx, &phases[stage.step], 1, UINT64_MAX, &stage,
                                    sizeof(stage), continueStage);
    if (status == EBI_RT_WAITING)
        return EBI_RESUME_WAITING;
    OK(status);
    alignas(16) Stage local = stage;
    return continueStage(out, ctx, &local, index);
}

int32_t callLevel(void* out, Context* ctx, Call input);
int32_t beginLevel(void* child, Context* ctx, const void* state) {
    auto [trace, level, marker] = restore<Call>(state);
    CHECK(level < 4 && marker == token && !trace->destinations[level]);
    CHECK(level == 1 ? child == trace->slot : reinterpret_cast<uintptr_t>(child) % 16 == 0);
    trace->destinations[level] = child;
    trace->events += static_cast<char>('0' + level);
    if (level < 2)
        return callLevel(child, ctx, {trace, level + 1, token});
    return waitFor(child, ctx, {trace, level == 2 ? 0u : 3u});
}

int32_t endLevel(void* out, Context* ctx, const void* state, void* child, int32_t status) {
    auto [trace, level, marker] = restore<Call>(state);
    CHECK(marker == token && child == trace->destinations[level]);
    CHECK(status == (level == 2 ? 1 : 0));
    trace->events += static_cast<char>('A' + level);
    if (level == 2) {
        CHECK(out == trace->slot);
        return waitFor(out, ctx, {trace, 2});
    }
    auto value = *static_cast<uint64_t*>(child);
    if (level == 1) {
        CHECK(value == 102 && out == trace->destinations[0]);
        OK(ebi_rt_v1_stack_pop(ctx, child));
        // A new waiting call from a complete must run before the saved outer frame.
        return callLevel(out, ctx, {trace, 3, token});
    }
    if (level == 3) {
        CHECK(value == 103 && out == trace->destinations[0]);
        *static_cast<uint64_t*>(out) = 321;
        return 0;
    }
    CHECK(level == 0 && value == 321);
    return waitFor(out, ctx, {trace, 4});
}

int32_t callLevel(void* out, Context* ctx, Call input) {
    auto slot = input.level == 1 ? input.trace->slot : nullptr;
    return ebi_rt_v1_invoke(out, ctx, slot, &input, sizeof(input), beginLevel, endLevel);
}

void nestedCalls(std::ostream& stream, bool queued, bool cancel) {
    Owner ctx;
    Trace trace;
    if (queued)
        for (auto* atom : phases)
            OK(ebi_rt_v1_send_atom(ctx, atom));
    OK(ebi_rt_v1_process_enter(ctx));
    OK(ebi_rt_v1_stack_push(&trace.slot, ctx, 8, 8, nullptr));
    std::array<uint64_t, 6> outputs{};
    auto status = callLevel(&outputs[0], ctx, {&trace, 0, token});
    OK(ebi_rt_v1_process_leave(ctx));
    if (!queued) {
        constexpr unsigned callers[] = {3, 3, 2, 2, 0};
        for (unsigned i = 0; i < 5; ++i) {
            CHECK(status == EBI_RESUME_WAITING && outputs[i] == 0);
            CHECK(pendingKind(ctx) == EBI_RT_PENDING_RECEIVE);
            CHECK(stats(ctx).saved_bytes == sizeof(Stage) + callers[i] * sizeof(Call));
            CHECK(stack(ctx).frames == (i < 3 ? 1u : 0u));
            if (cancel && i == 1) {
                OK(ebi_rt_v1_context_exit(ctx));
                CHECK(stats(ctx).cancellations == 1 && stack(ctx).exit_reclaims == 1);
                CHECK(trace.events == "012a" && !stack(ctx).frames);
                CHECK(ebi_rt_v1_resume(&outputs[2], ctx) == EBI_RESUME_CLOSED && !outputs[2]);
                report(stream, "invoke_cancel", ctx);
                return;
            }
            std::thread sender([&] {
                OK(ebi_rt_v1_send_atom(ctx, phases[i]));
                rejectTakeover(ctx);
            });
            sender.join();
            CHECK(stats(ctx).queued == 1 && stats(ctx).resumes == i);
            status = ebi_rt_v1_resume(&outputs[i + 1], ctx);
        }
        for (unsigned i = 0; i < 5; ++i)
            CHECK(outputs[i] == 0);
    }
    CHECK(!status && outputs[queued ? 0 : 5] == 104 && trace.events == "012abCcB3dDAe");
    CHECK(stats(ctx).resumes == (queued ? 0u : 5u) && stats(ctx).receives == 5);
    CHECK(!stack(ctx).frames && stack(ctx).process_pushes == 1 && stack(ctx).process_pops == 1);
    report(stream, queued ? "invoke_ready" : "invoke_wait", ctx);
}

void yielding(std::ostream& stream, uint64_t mode) {
    Owner ctx;
    const ebi_rt_stack_config config{4096, mode, 8192, 256, 0};
    OK(ebi_rt_v1_stack_configure(ctx, &config));
    CHECK(ebi_rt_v1_pending_kind(nullptr, ctx) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_yield(ctx, nullptr, 0, selected) == EBI_RT_NOT_OWNER);
    OK(ebi_rt_v1_process_enter(ctx));
    CHECK(ebi_rt_v1_yield(ctx, nullptr, 0, nullptr) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_yield(ctx, nullptr, 1, selected) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_yield(ctx, &token, UINT64_MAX, selected) == EBI_RT_SYSTEM_LIMIT);
    std::thread other(
        [&] { CHECK(ebi_rt_v1_yield(ctx, nullptr, 0, selected) == EBI_RT_NOT_OWNER); });
    other.join();
    if (ebi_rt_v1_sync_enter(ctx, 2048, 64) == EBI_RT_OK) {
        CHECK(ebi_rt_v1_yield(ctx, nullptr, 0, selected) == EBI_RT_BADARG);
        OK(ebi_rt_v1_sync_leave(ctx));
    }
    CHECK(pendingKind(ctx) == EBI_RT_PENDING_NONE);
    OK(ebi_rt_v1_send_atom(ctx, "keep"));
    auto next = [](void*, Context* context, const void* state, uint32_t index) -> int32_t {
        CHECK(!index && restore<uint64_t>(state) == token);
        CHECK(pendingKind(context) == EBI_RT_PENDING_NONE);
        const char* atom = "ready";
        CHECK(ebi_rt_v1_receive(&index, context, &atom, 1, UINT64_MAX, nullptr, 0, selected) ==
              EBI_RT_WAITING);
        return EBI_RESUME_WAITING;
    };
    auto state = token;
    CHECK(ebi_rt_v1_yield(ctx, &state, sizeof(state), next) == EBI_RT_WAITING);
    state = 0;
    CHECK(ebi_rt_v1_yield(ctx, nullptr, 0, selected) == EBI_RT_BADARG);
    OK(ebi_rt_v1_process_leave(ctx));
    CHECK(pendingKind(ctx) == EBI_RT_PENDING_YIELD && stats(ctx).saved_bytes == sizeof(token));
    CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_WAITING);
    uint32_t out = 42;
    std::thread observer(rejectTakeover, ctx.ctx);
    observer.join();
    CHECK(pendingKind(ctx) == EBI_RT_PENDING_YIELD && !stats(ctx).resumes);
    CHECK(ebi_rt_v1_resume(&out, ctx) == EBI_RESUME_WAITING);
    CHECK(out == 42 && pendingKind(ctx) == EBI_RT_PENDING_RECEIVE);
    CHECK(stats(ctx).queued == 1 && !stats(ctx).receives && !stats(ctx).timeouts);
    OK(ebi_rt_v1_send_atom(ctx, "ready"));
    CHECK(ebi_rt_v1_resume(&out, ctx) == 0 && out == 0);
    CHECK(poll(ctx, "keep") == 0 && stats(ctx).resumes == 2);
    report(stream, mode == EBI_RT_MODE_PREEMPTIVE ? "yield_preemptive" : "yield_cooperative", ctx);
}

// Build a long chain one suspension at a time. Its final resume must
// complete every caller iteratively on the owner's stack.
int32_t descend(void* out, Context* ctx, const void* state, uint32_t index);
int32_t suspendChild(void*, Context* ctx, const void* state) {
    CHECK(ebi_rt_v1_yield(ctx, state, sizeof(uint32_t), descend) == EBI_RT_WAITING);
    return EBI_RESUME_WAITING;
}
int32_t addOne(void* out, Context*, const void* state, void* child, int32_t code) {
    auto n = restore<uint32_t>(state);
    CHECK(!code && *static_cast<uint32_t*>(child) == n - 1);
    *static_cast<uint32_t*>(out) = n;
    return 0;
}
int32_t descend(void* out, Context* ctx, const void* state, uint32_t index) {
    auto n = restore<uint32_t>(state);
    CHECK(!index && n);
    if (--n)
        return ebi_rt_v1_invoke(out, ctx, nullptr, &n, sizeof(n), suspendChild, addOne);
    *static_cast<uint32_t*>(out) = 0;
    return 0;
}

void deepCalls(std::ostream& stream) {
    Owner ctx;
    uint32_t out = 555;
    OK(ebi_rt_v1_process_enter(ctx));
    CHECK(ebi_rt_v1_invoke(&out, ctx, nullptr, &rounds, sizeof(rounds), suspendChild, addOne) ==
          EBI_RESUME_WAITING);
    OK(ebi_rt_v1_process_leave(ctx));
    for (unsigned i = 1; i <= rounds; ++i) {
        CHECK(pendingKind(ctx) == EBI_RT_PENDING_YIELD && out == 555);
        CHECK(stats(ctx).saved_bytes == (i + 1) * sizeof(rounds));
        CHECK(ebi_rt_v1_resume(&out, ctx) == (i == rounds ? 0 : EBI_RESUME_WAITING));
    }
    auto s = stats(ctx);
    CHECK(out == rounds && s.resumes == rounds && !s.timeouts && !s.sends);
    report(stream, "invoke_deep_yield", ctx);
}

void activeCallExit(std::ostream& stream) {
    Owner ctx;
    Race race;
    auto start = [](void* child, Context* context, const void* state) -> int32_t {
        auto* gate = restore<Race*>(state);
        CHECK(child == gate->slot);
        *static_cast<uint8_t*>(child) = 19;
        CHECK(ebi_rt_v1_yield(context, nullptr, 0, selected) == EBI_RT_WAITING);
        gate->entered.count_down();
        gate->release.wait();
        OK(ebi_rt_v1_context_exit(context));
        CHECK(stack(context).frames == 1 && stats(context).cancellations == 1);
        CHECK(*static_cast<uint8_t*>(child) == 19);
        return EBI_RESUME_WAITING;
    };
    std::thread other([&] {
        race.entered.wait();
        CHECK(pendingKind(ctx) == EBI_RT_PENDING_YIELD);
        rejectTakeover(ctx);
        CHECK(stack(ctx).frames == 1 && !stats(ctx).cancellations);
        race.release.count_down();
    });
    OK(ebi_rt_v1_process_enter(ctx));
    OK(ebi_rt_v1_stack_push(&race.slot, ctx, 4, 4, nullptr));
    auto* address = &race;
    uint32_t out = 22;
    CHECK(ebi_rt_v1_invoke(&out, ctx, race.slot, &address, sizeof(address), start,
                           unexpectedComplete) == EBI_RESUME_CLOSED);
    CHECK(out == 22);
    OK(ebi_rt_v1_process_leave(ctx));
    other.join();
    CHECK(!stack(ctx).frames && stack(ctx).exit_reclaims == 1);
    report(stream, "invoke_active_exit", ctx);
}

void completedCallExit(std::ostream& stream) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    uint32_t out = 17;
    auto publish = [](void* destination, Context* context, const void* state, void* child,
                      int32_t code) {
        auto result = scalarComplete(destination, context, state, child, code);
        // The result is already visible by the time exit acquires the lock.
        OK(ebi_rt_v1_context_exit(context));
        return result;
    };
    CHECK(ebi_rt_v1_invoke(&out, ctx, nullptr, nullptr, 0, scalarStart, publish) == 0);
    CHECK(out == 77);
    OK(ebi_rt_v1_process_leave(ctx));
    CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_CLOSED);
    report(stream, "invoke_complete_exit", ctx);
}

void callbackErrors(std::ostream& stream) {
    auto badStart = [](void* out, Context* ctx, const void* raw) {
        return unwind(out, ctx, raw, 0);
    };
    auto badComplete = [](void* out, Context* ctx, const void* raw, void*, int32_t) {
        return unwind(out, ctx, raw, 0);
    };
    auto wait = [](void*, Context* ctx, const void*) -> int32_t {
        CHECK(ebi_rt_v1_yield(ctx, nullptr, 0, selected) == EBI_RT_WAITING);
        return EBI_RESUME_WAITING;
    };
    auto missing = [](void*, Context*, const void*) -> int32_t {
        return EBI_RESUME_WAITING;
    };
    auto dropped = [](void*, Context* ctx, const void*) -> int32_t {
        CHECK(ebi_rt_v1_yield(ctx, nullptr, 0, selected) == EBI_RT_WAITING);
        return 0;
    };
    auto run = [&](const char* name, ebi_rt_start_fn start, ebi_rt_complete_fn complete) {
        Owner ctx;
        const ebi_rt_stack_config config{4096, EBI_RT_MODE_NONPREEMPTIVE, 8192, 256, 0};
        OK(ebi_rt_v1_stack_configure(ctx, &config));
        OK(ebi_rt_v1_process_enter(ctx));
        uint32_t out = 42;
        auto status = ebi_rt_v1_invoke(&out, ctx, nullptr, nullptr, 0, start, complete);
        OK(ebi_rt_v1_process_leave(ctx));
        if (start == wait) {
            CHECK(status == EBI_RESUME_WAITING);
            status = ebi_rt_v1_resume(&out, ctx);
        }
        CHECK(out == 42 && status == EBI_RESUME_TRAP);
        CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_CLOSED);
        auto s = stack(ctx);
        CHECK(!s.frames && !s.sync_depth && s.sync_entries == s.sync_leaves);
        CHECK(s.exit_reclaims == uint64_t(start == badStart || complete == badComplete));
        stream << ",\n";
        report(stream, name, ctx);
    };
    run("invoke_throw_start", badStart, unexpectedComplete);
    run("invoke_throw_complete", scalarStart, badComplete);
    run("invoke_throw_resume", wait, badComplete);
    run("invoke_missing_wait", missing, unexpectedComplete);
    run("invoke_dropped_wait", dropped, unexpectedComplete);
}
} // namespace

int main(int argc, char** argv) {
    std::ofstream file;
    if (argc == 2)
        file.open(argv[1]);
    std::ostream& stream = argc == 2 ? static_cast<std::ostream&>(file) : std::cout;
    stream << "[\n";
    ordering(stream);
    stream << ",\n";
    fixedOwner(stream);
    stream << ",\n";
    deadlines(stream);
    cancellation(stream);
    stream << ",\n";
    foreignException(stream);
    stream << ",\n";
    concurrentSenders(stream);
    stream << ",\n";
    manyWaits(stream);
    stream << ",\n";
    invokeChecks(stream);
    stream << ",\n";
    nestedCalls(stream, true, false);
    stream << ",\n";
    nestedCalls(stream, false, false);
    stream << ",\n";
    nestedCalls(stream, false, true);
    stream << ",\n";
    yielding(stream, EBI_RT_MODE_PREEMPTIVE);
    stream << ",\n";
    yielding(stream, EBI_RT_MODE_NONPREEMPTIVE);
    stream << ",\n";
    deepCalls(stream);
    stream << ",\n";
    activeCallExit(stream);
    stream << ",\n";
    completedCallExit(stream);
    callbackErrors(stream);
    stream << "\n]\n";
    CHECK(stream.flush());
}
