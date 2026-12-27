#include "ebi_mailbox.h"
#include "ebi_runtime_test.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <thread>

namespace {
using Context = ebi_rt_context;
using Cursor = ebi_rt_frame_cursor;
using Link = ebi_rt_frame_link;
using Stats = ebi_rt_frame_stats;
constexpr uint64_t large = 8192;
constexpr uint64_t untouched = 0x1122334455667788;

// These offsets are part of the direct LLVM cursor operations. Existing
// hosts retain the original stack and mailbox counters.
static_assert(EBI_RT_FRAME_ALIGNMENT == 16 && sizeof(Link) == 16 && offsetof(Link, previous) == 8);
static_assert(offsetof(Cursor, top) == 0 && offsetof(Cursor, end) == 8 &&
              offsetof(Cursor, base) == 16 && offsetof(Cursor, frame) == 24 &&
              offsetof(Cursor, stats) == 32 && sizeof(Cursor) == 96);
static_assert(offsetof(Stats, frames) == 0 && offsetof(Stats, used_bytes) == 8 &&
              offsetof(Stats, peak_bytes) == 16 && offsetof(Stats, pushes) == 24 &&
              offsetof(Stats, pops) == 32 && sizeof(Stats) == 64);
static_assert(sizeof(ebi_rt_stack_stats) == 32 * 8 && sizeof(ebi_rt_mailbox_stats) == 10 * 8);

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
    uint64_t savedPeak{};
    Owner() {
        OK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 8, 8));
        const ebi_rt_stack_config config{8, EBI_RT_MODE_NONPREEMPTIVE, 4096, 64, 0};
        OK(ebi_rt_v1_stack_configure(ctx, &config));
    }
    ~Owner() { ebi_rt_v1_context_destroy(ctx); }
    Owner(const Owner&) = delete;
    Owner& operator=(const Owner&) = delete;
    operator Context*() const { return ctx; }
};

Stats frames(Context* ctx) {
    Stats s{};
    OK(ebi_rt_v1_frame_stats(&s, ctx));
    CHECK(s.pushes == s.frames + s.pops && s.used_bytes <= s.peak_bytes);
    CHECK((s.used_bytes == 0) == (s.frames == 0));
    return s;
}

ebi_rt_stack_stats stack(Context* ctx) {
    ebi_rt_stack_stats s{};
    OK(ebi_rt_v1_stack_stats(&s, ctx));
    CHECK(s.quota == 8 && !s.native_bytes && !s.native_pushes && s.used_bytes == s.process_bytes);
    return s;
}

ebi_rt_mailbox_stats mailbox(Context* ctx) {
    ebi_rt_mailbox_stats s{};
    OK(ebi_rt_v1_mailbox_stats(&s, ctx));
    CHECK(s.suspensions == s.resumes + s.pending + s.cancellations);
    CHECK(s.sends == s.queued + s.receives + s.exit_discards);
    return s;
}

void pending(Owner& ctx, uint32_t expected, uint64_t copied = 0) {
    uint32_t kind = UINT32_MAX;
    OK(ebi_rt_v1_pending_kind(&kind, ctx));
    const auto s = mailbox(ctx);
    CHECK(kind == expected && s.pending == 1 && s.saved_bytes == copied);
    ctx.savedPeak = std::max(ctx.savedPeak, s.saved_bytes);
    CHECK(!ebi_rt_v1_frame_cursor(ctx));
}

void record(std::ostream& out, const char* name, const Owner& ctx) {
    const auto f = frames(ctx);
    const auto s = stack(ctx);
    const auto m = mailbox(ctx);
    CHECK(!f.frames && !s.frames && !m.pending && !m.saved_bytes);
    out << R"({"case":")" << name << R"(","peak_bytes":)" << f.peak_bytes << R"(,"pushes":)"
        << f.pushes << R"(,"pops":)" << f.pops << R"(,"grows":)" << f.grows << R"(,"allocations":)"
        << f.allocations << R"(,"exit_reclaims":)" << f.exit_reclaims << R"(,"user_peak":)"
        << s.peak_bytes << R"(,"suspensions":)" << m.suspensions << R"(,"resumes":)" << m.resumes
        << R"(,"cancellations":)" << m.cancellations << R"(,"saved_bytes_peak":)" << ctx.savedPeak
        << "}\n";
}

// Simulate the generated layout and cursor instructions through the public
// compiler ABI. Only an exhausted segment or a segment boundary calls out.
struct alignas(16) Frame {
    Link link;
    Frame* self;
    uint64_t bytes;
    uint64_t value;
    void* slot;
    ebi_rt_handle buffer;
    alignas(16) std::byte call[EBI_RT_FRAME_CALL_BYTES];
};
static_assert(offsetof(Frame, self) == sizeof(Link) &&
              sizeof(Frame) == 64 + EBI_RT_FRAME_CALL_BYTES);

Frame* push(Context* ctx, uint64_t bytes = sizeof(Frame)) {
    auto* c = ebi_rt_v1_frame_cursor(ctx);
    CHECK(c && bytes >= sizeof(Frame) && bytes % 16 == 0);
    if (!c->top || bytes > static_cast<uint64_t>(c->end - c->top))
        OK(ebi_rt_v1_frame_grow(ctx, bytes));
    CHECK(c == ebi_rt_v1_frame_cursor(ctx) && c->top && !(uintptr_t(c->top) % 16));
    CHECK(bytes <= static_cast<uint64_t>(c->end - c->top));
    auto* f = std::construct_at(reinterpret_cast<Frame*>(c->top));
    f->link = {c, c->frame};
    f->self = f;
    f->bytes = bytes;
    c->frame = c->top;
    c->top += bytes;
    if (bytes > sizeof(Frame))
        c->top[-1] = 0xa7;
    ++c->stats.frames;
    ++c->stats.pushes;
    c->stats.used_bytes += bytes;
    c->stats.peak_bytes = std::max(c->stats.peak_bytes, c->stats.used_bytes);
    return f;
}

Frame* current(Context* ctx, const void* address) {
    auto* c = ebi_rt_v1_frame_cursor(ctx);
    CHECK(c && c->frame && c->frame == address);
    auto* f = reinterpret_cast<Frame*>(c->frame);
    CHECK(f->self == address && f->link.cursor == c && c->top == c->frame + f->bytes);
    CHECK(f->bytes == sizeof(Frame) || c->top[-1] == 0xa7);
    return f;
}

void pop(Context* ctx, Frame* f) {
    auto* c = current(ctx, f)->link.cursor;
    c->top = c->frame;
    c->frame = f->link.previous;
    --c->stats.frames;
    ++c->stats.pops;
    c->stats.used_bytes -= f->bytes;
    std::destroy_at(f);
    if (c->top == c->base && c->frame)
        OK(ebi_rt_v1_frame_shrink(ctx));
}

int32_t unexpected(void*, Context*, const void*, uint32_t) {
    std::abort();
}
int32_t noStart(void*, Context*, const void*) {
    std::abort();
}
int32_t noComplete(void*, Context*, const void*, void*, int32_t) {
    std::abort();
}

void segments(std::ostream& out) {
    Owner ctx;
    CHECK(!ebi_rt_v1_frame_cursor(ctx) && !ebi_rt_v1_frame_cursor(nullptr));
    CHECK(ebi_rt_v1_frame_grow(ctx, large) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_frame_stats(nullptr, ctx) == EBI_RT_BADARG);
    OK(ebi_rt_v1_process_enter(ctx));
    auto* c = ebi_rt_v1_frame_cursor(ctx);
    CHECK(c && !c->base && !c->top && !c->end && !c->frame);
    auto fail = [&](uint64_t bytes, int32_t error) {
        const auto before = *c;
        CHECK(ebi_rt_v1_frame_grow(ctx, bytes) == error);
        CHECK(c == ebi_rt_v1_frame_cursor(ctx) && !std::memcmp(&before, c, sizeof(before)));
    };
    fail(0, EBI_RT_BADARG);
    fail(17, EBI_RT_BADARG);
    fail(UINT64_MAX - 15, EBI_RT_SYSTEM_LIMIT);
    OK(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_FRAME_GROW, EBI_RT_ENOMEM));
    fail(large, EBI_RT_ENOMEM);

    auto* first = push(ctx);
    first->value = untouched;
    fail(sizeof(Frame), EBI_RT_BADARG);
    // A synchronous helper can borrow the native stack while its caller
    // has a resident frame. It cannot suspend or change that frame.
    const auto prior = *c;
    OK(ebi_rt_v1_sync_enter(ctx, 128, 1));
    CHECK(!ebi_rt_v1_frame_cursor(ctx));
    CHECK(ebi_rt_v1_frame_grow(ctx, large) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_frame_shrink(ctx) == EBI_RT_NOT_OWNER);
    CHECK(ebi_rt_v1_yield_frame(ctx, first, first->bytes, unexpected) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_process_leave(ctx) == EBI_RT_BADARG);
    OK(ebi_rt_v1_sync_leave(ctx));
    CHECK(current(ctx, first)->value == untouched && !std::memcmp(c, &prior, sizeof(prior)));
    auto* parent = push(ctx, c->end - c->top);
    parent->value = 23;
    CHECK(c->top == c->end && frames(ctx).allocations == 1);
    const auto before = *c;
    OK(ebi_rt_test_fail_next(ctx, EBI_RT_TEST_FRAME_GROW, EBI_RT_SYSTEM_LIMIT));
    fail(large, EBI_RT_SYSTEM_LIMIT);
    OK(ebi_rt_v1_frame_grow(ctx, large));
    CHECK(ebi_rt_v1_yield_frame(ctx, parent, parent->bytes, unexpected) == EBI_RT_BADARG);
    fail(large * 2, EBI_RT_BADARG);
    OK(ebi_rt_v1_frame_shrink(ctx));

    std::array<Frame*, 6> reused{};
    for (unsigned run = 0; run < 3; ++run) {
        for (size_t i = 0; i < reused.size(); ++i) {
            auto* child = push(ctx, large);
            CHECK(!run || child == reused[i]);
            reused[i] = child;
            child->value = i + 1;
        }
        CHECK(ebi_rt_v1_frame_shrink(ctx) == EBI_RT_BADARG);
        CHECK(frames(ctx).used_bytes == before.stats.used_bytes + reused.size() * large);
        CHECK(frames(ctx).allocations == 1 + reused.size());
        for (size_t i = reused.size(); i; --i) {
            CHECK(current(ctx, reused[i - 1])->value == i);
            pop(ctx, reused[i - 1]);
        }
        CHECK(c->base == before.base && c->top == before.top && c->end == before.end);
        CHECK(current(ctx, parent)->value == 23 && first->value == untouched);
    }
    CHECK(frames(ctx).grows == 2 + 3 * reused.size());
    pop(ctx, parent);
    pop(ctx, first);
    CHECK(c->base == c->top && !c->frame && !stack(ctx).peak_bytes);
    CHECK(ebi_rt_v1_frame_shrink(ctx) == EBI_RT_BADARG);
    OK(ebi_rt_v1_process_leave(ctx));
    record(out, "segments", ctx);
}

void registration(std::ostream& out) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    auto* parent = push(ctx);
    auto* f = push(ctx);
    const char* atoms[] = {"other", "go", "go"};
    uint32_t index = 99;
    uint64_t result = untouched;
    std::thread([&] {
        Stats s{};
        s.pushes = 77;
        CHECK(ebi_rt_v1_frame_stats(&s, ctx) == EBI_RT_NOT_OWNER && s.pushes == 77);
        CHECK(!ebi_rt_v1_frame_cursor(ctx));
        CHECK(ebi_rt_v1_frame_grow(ctx, large) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_frame_shrink(ctx) == EBI_RT_NOT_OWNER);
        OK(ebi_rt_v1_send_atom(ctx, "go"));
        CHECK(ebi_rt_v1_receive_frame(&index, ctx, atoms, 3, 0, f, sizeof(Frame), unexpected) ==
              EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_yield_frame(ctx, f, sizeof(Frame), unexpected) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_invoke_frame(&result, ctx, nullptr, f, sizeof(Frame), noStart,
                                     noComplete) == EBI_RESUME_NOT_OWNER);
    }).join();
    auto reject = [&](void* address, uint64_t bytes) {
        CHECK(ebi_rt_v1_receive_frame(&index, ctx, atoms, 3, 0, address, bytes, unexpected) ==
              EBI_RT_BADARG);
        CHECK(ebi_rt_v1_yield_frame(ctx, address, bytes, unexpected) == EBI_RT_BADARG);
        CHECK(ebi_rt_v1_invoke_frame(&result, ctx, nullptr, address, bytes, noStart, noComplete) ==
              EBI_RESUME_BADARG);
        const auto m = mailbox(ctx);
        CHECK(index == 99 && result == untouched && m.queued == 1 && !m.receives && !m.timeouts &&
              !m.suspensions);
    };
    reject(nullptr, sizeof(Frame));
    reject(parent, 2 * sizeof(Frame));
    reject(&result, sizeof(Frame));
    for (auto size : {0, 1, 16, 48, 63, 65, 80})
        reject(f, size);
    const auto link = f->link;
    f->link.cursor = nullptr;
    reject(f, f->bytes);
    f->link = {link.cursor, nullptr};
    reject(f, f->bytes);
    f->link = link;
    CHECK(ebi_rt_v1_invoke_frame(&result, ctx, f, f, f->bytes, noStart, noComplete) ==
          EBI_RESUME_BADARG);
    OK(ebi_rt_v1_receive_frame(&index, ctx, atoms, 3, 0, f, f->bytes, unexpected));
    CHECK(index == 1 && mailbox(ctx).receives == 1);
    OK(ebi_rt_v1_receive_frame(&index, ctx, atoms, 3, 0, f, f->bytes, unexpected));
    CHECK(index == 3 && mailbox(ctx).timeouts == 1);
    pop(ctx, f);
    pop(ctx, parent);
    OK(ebi_rt_v1_process_leave(ctx));
    record(out, "registration", ctx);
}

uint64_t readWord(const void* p) {
    uint64_t n{};
    std::memcpy(&n, p, sizeof(n));
    return n;
}

int32_t publish(void* out, uint64_t n) {
    std::memcpy(out, &n, sizeof(n));
    return 0;
}

constexpr int32_t raised = -3;

int32_t selected(void* out, Context* ctx, const void* state, uint32_t index) {
    auto* f = current(ctx, state);
    CHECK(f->bytes == large && f->slot == out && index <= 1);
    auto* parent = reinterpret_cast<Frame*>(f->link.previous);
    CHECK(parent->self == parent && parent->value == 40);
    const auto value = f->value;
    pop(ctx, f);
    CHECK(current(ctx, parent) == parent);
    return index == 0 ? raised : publish(out, value + 1);
}

int32_t start(void* out, Context* ctx, const void* state) {
    auto* parent = current(ctx, state);
    CHECK(parent->slot ? out == parent->slot
                       : out == parent->call + EBI_RT_FRAME_CALL_BYTES - EBI_RT_FRAME_RESULT_BYTES);
    uint64_t unused = untouched;
    CHECK(ebi_rt_v1_invoke_frame(&unused, ctx, nullptr, parent, parent->bytes, noStart,
                                 noComplete) == EBI_RESUME_BADARG);
    CHECK(ebi_rt_v1_yield_frame(ctx, parent, parent->bytes, unexpected) == EBI_RT_BADARG);
    CHECK(unused == untouched);
    auto* child = push(ctx, large);
    child->value = parent->value;
    child->slot = out;
    static constexpr const char* atoms[] = {"raise", "go", "go"};
    uint32_t index = 99;
    const auto status =
        ebi_rt_v1_receive_frame(&index, ctx, atoms, 3, UINT64_MAX, child, child->bytes, selected);
    if (status == EBI_RT_OK)
        return selected(out, ctx, child, index);
    CHECK(status == EBI_RT_WAITING && index == 99);
    return EBI_RESUME_WAITING;
}

int32_t done(void* out, Context* ctx, const void* state, uint32_t index) {
    auto* f = current(ctx, state);
    CHECK(!index && f->value == 41 && !f->slot && !f->link.previous);
    const auto result = f->value + 1;
    OK(ebi_rt_v1_drop(ctx, f->buffer));
    pop(ctx, f);
    return publish(out, result);
}

int32_t complete(void* out, Context* ctx, const void* state, void* child, int32_t status) {
    auto* f = current(ctx, state);
    CHECK((!f->slot || child == f->slot) && f->value == 40);
    if (!status)
        f->value = readWord(child);
    if (!f->slot)
        return done(out, ctx, f, 0);
    OK(ebi_rt_v1_stack_pop(ctx, f->slot));
    f->slot = nullptr;
    if (status) {
        CHECK(status == raised);
        OK(ebi_rt_v1_drop(ctx, f->buffer));
        pop(ctx, f);
        return status;
    }
    CHECK(ebi_rt_v1_yield_frame(ctx, f, f->bytes, done) == EBI_RT_WAITING);
    return EBI_RESUME_WAITING;
}

enum class Path { ready, delayed, error, cancelActive, cancelParked };

void calls(std::ostream& out, Path path, const char* name) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    void* slot = nullptr;
    if (path != Path::ready)
        OK(ebi_rt_v1_stack_push(&slot, ctx, 8, 8, nullptr));
    auto* parent = push(ctx);
    parent->value = 40;
    parent->slot = slot;
    OK(ebi_rt_v1_alloc(&parent->buffer, ctx, 8));
    OK(ebi_rt_v1_send_atom(ctx, "unmatched"));
    if (!slot)
        OK(ebi_rt_v1_send_atom(ctx, "go"));
    uint64_t initial = untouched;
    const auto status =
        ebi_rt_v1_invoke_frame(&initial, ctx, slot, parent, parent->bytes, start, complete);
    const bool cancel = path == Path::cancelActive || path == Path::cancelParked;
    if (!slot) {
        CHECK(!status && initial == 42 && !mailbox(ctx).suspensions);
        OK(ebi_rt_v1_process_leave(ctx));
    } else {
        CHECK(status == EBI_RESUME_WAITING && initial == untouched);
        pending(ctx, EBI_RT_PENDING_RECEIVE);
        CHECK(frames(ctx).frames == 2 && frames(ctx).used_bytes == large + sizeof(Frame));
        // Registration seals the caller slot before the entry returns.
        void* extra = nullptr;
        CHECK(ebi_rt_v1_stack_pop(ctx, slot) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_stack_push(&extra, ctx, 0, 1, nullptr) == EBI_RT_NOT_OWNER);
        CHECK(!extra && stack(ctx).process_pushes == 1 && !stack(ctx).process_pops);
        CHECK(ebi_rt_v1_frame_grow(ctx, large) == EBI_RT_NOT_OWNER);
        CHECK(ebi_rt_v1_frame_shrink(ctx) == EBI_RT_NOT_OWNER);
        if (path == Path::cancelActive) {
            OK(ebi_rt_v1_context_exit(ctx));
            CHECK(frames(ctx).frames == 2 && stack(ctx).frames == 1);
        }
        OK(ebi_rt_v1_process_leave(ctx));
        if (cancel) {
            OK(ebi_rt_v1_context_exit(ctx));
            OK(ebi_rt_v1_context_exit(ctx));
            CHECK(ebi_rt_v1_resume(&initial, ctx) == EBI_RESUME_CLOSED);
            CHECK(mailbox(ctx).cancellations == 1 && mailbox(ctx).exit_discards == 1);
            CHECK(frames(ctx).exit_reclaims == 2 && stack(ctx).exit_reclaims == 1);
        } else {
            CHECK(ebi_rt_v1_process_enter(ctx) == EBI_RT_WAITING);
            uint64_t poll = untouched;
            for (unsigned i = 0; i < 5; ++i) {
                CHECK(ebi_rt_v1_resume(&poll, ctx) == EBI_RESUME_WAITING);
                pending(ctx, EBI_RT_PENDING_RECEIVE);
                CHECK(frames(ctx).pushes == 2 && !frames(ctx).pops && !mailbox(ctx).resumes);
            }
            std::thread([&] {
                // Between intervals an observer can read counters and enqueue data.
                CHECK(frames(ctx).frames == 2 && !ebi_rt_v1_frame_cursor(ctx));
                OK(ebi_rt_v1_send_atom(ctx, path == Path::error ? "raise" : "go"));
                CHECK(ebi_rt_v1_resume(&poll, ctx) == EBI_RESUME_NOT_OWNER);
                CHECK(ebi_rt_v1_context_exit(ctx) == EBI_RT_NOT_OWNER);
            }).join();
            CHECK(mailbox(ctx).queued == 2 && poll == untouched);
            uint64_t next = untouched;
            const auto resumed = ebi_rt_v1_resume(&next, ctx);
            CHECK(next == untouched && mailbox(ctx).receives == 1 && mailbox(ctx).queued == 1);
            CHECK(!stack(ctx).frames && stack(ctx).process_pops == 1);
            if (path == Path::error) {
                CHECK(resumed == raised && mailbox(ctx).resumes == 1);
            } else {
                CHECK(resumed == EBI_RESUME_WAITING);
                pending(ctx, EBI_RT_PENDING_YIELD);
                CHECK(frames(ctx).frames == 1 && frames(ctx).used_bytes == sizeof(Frame));
                uint64_t result = untouched;
                OK(ebi_rt_v1_resume(&result, ctx));
                CHECK(result == 42 && mailbox(ctx).resumes == 2 && next == untouched);
            }
        }
        CHECK(initial == untouched);
    }
    const auto f = frames(ctx);
    CHECK(f.pushes == 2 && f.pops == 2 && f.peak_bytes == large + sizeof(Frame));
    CHECK(f.exit_reclaims == (cancel ? 2u : 0u));
    ebi_rt_stats resources{};
    OK(ebi_rt_v1_stats(&resources, ctx));
    CHECK(resources.allocations == 1 && resources.releases == 1 && !resources.live_handles);
    CHECK(!resources.copied_bytes && resources.implicit_drops == !cancel &&
          resources.exit_reclaims == cancel);
    record(out, name, ctx);
}

// A legacy parent and a legacy final yield still copy their own inputs.
// The intervening resident child contributes no bytes to either copy.
int32_t legacyYield(void* out, Context*, const void* state, uint32_t index) {
    CHECK(!index && readWord(state) == 42);
    return publish(out, readWord(state));
}

int32_t legacyComplete(void*, Context* ctx, const void* state, void* child, int32_t status) {
    CHECK(!status && readWord(state) == 35 && readWord(child) == 7);
    uint64_t value = readWord(state) + readWord(child);
    CHECK(ebi_rt_v1_yield(ctx, &value, sizeof(value), legacyYield) == EBI_RT_WAITING);
    return EBI_RESUME_WAITING;
}

int32_t leaf(void* out, Context* ctx, const void* state, uint32_t index) {
    CHECK(!index);
    auto* f = current(ctx, state);
    const auto value = f->value;
    pop(ctx, f);
    return publish(out, value);
}

int32_t legacyStart(void*, Context* ctx, const void* state) {
    auto* f = push(ctx);
    f->value = 7;
    // An aligned host payload of the right size has no frame authority.
    CHECK(ebi_rt_v1_yield_frame(ctx, state, sizeof(Frame), unexpected) == EBI_RT_BADARG);
    CHECK(ebi_rt_v1_yield_frame(ctx, f, f->bytes, leaf) == EBI_RT_WAITING);
    return EBI_RESUME_WAITING;
}

void mixed(std::ostream& out) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    std::array<uint64_t, sizeof(Frame) / 8> original{35};
    uint64_t result = untouched;
    CHECK(ebi_rt_v1_invoke(&result, ctx, nullptr, original.data(), sizeof(original), legacyStart,
                           legacyComplete) == EBI_RESUME_WAITING);
    original.fill(0);
    OK(ebi_rt_v1_process_leave(ctx));
    pending(ctx, EBI_RT_PENDING_YIELD, sizeof(original));
    CHECK(frames(ctx).used_bytes == sizeof(Frame));
    CHECK(ebi_rt_v1_resume(&result, ctx) == EBI_RESUME_WAITING && result == untouched);
    pending(ctx, EBI_RT_PENDING_YIELD, sizeof(uint64_t));
    CHECK(!frames(ctx).frames);
    OK(ebi_rt_v1_resume(&result, ctx));
    CHECK(result == 42);
    record(out, "mixed_host_and_resident", ctx);
}

constexpr unsigned rounds = 256;
int32_t nextTurn(void* out, Context* ctx, const void* state, uint32_t index) {
    auto* f = current(ctx, state);
    ++f->value;
    CHECK(!index && f->value == mailbox(ctx).resumes);
    if (f->value == rounds)
        return leaf(out, ctx, state, index);
    CHECK(ebi_rt_v1_yield_frame(ctx, state, f->bytes, nextTurn) == EBI_RT_WAITING);
    return EBI_RESUME_WAITING;
}

void repeated(std::ostream& out) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    auto* f = push(ctx, large);
    CHECK(ebi_rt_v1_yield_frame(ctx, f, large, nextTurn) == EBI_RT_WAITING);
    OK(ebi_rt_v1_process_leave(ctx));
    uint64_t result = untouched;
    for (unsigned i = 0; i < rounds; ++i) {
        pending(ctx, EBI_RT_PENDING_YIELD);
        const auto s = frames(ctx);
        CHECK(s.pushes == 1 && !s.pops && s.used_bytes == large && s.allocations == 1);
        const bool last = i + 1 == rounds;
        CHECK(ebi_rt_v1_resume(&result, ctx) == (last ? 0 : EBI_RESUME_WAITING));
        CHECK(result == (last ? rounds : untouched));
    }
    CHECK(frames(ctx).pops == 1 && mailbox(ctx).resumes == rounds);
    record(out, "same_frame", ctx);
}

// Keep a legacy host between two resident callers. A second call uses
// exactly the trailer that was linked into the first completion chain.
int32_t innerStart(void*, Context* ctx, const void* state) {
    auto* caller = current(ctx, state);
    auto* child = push(ctx);
    child->value = caller->value;
    CHECK(ebi_rt_v1_yield_frame(ctx, child, child->bytes, leaf) == EBI_RT_WAITING);
    return EBI_RESUME_WAITING;
}

int32_t innerComplete(void* out, Context* ctx, const void* state, void* child, int32_t status) {
    auto* caller = current(ctx, state);
    CHECK(!status && readWord(child) == caller->value);
    if (caller->value == 1) {
        caller->value = 2;
        return ebi_rt_v1_invoke_frame(out, ctx, nullptr, caller, caller->bytes, innerStart,
                                      innerComplete);
    }
    CHECK(caller->value == 2);
    pop(ctx, caller);
    return publish(out, 3);
}

int32_t hostStart(void* out, Context* ctx, const void* state) {
    CHECK(readWord(state) == 10);
    auto* caller = push(ctx);
    caller->value = 1;
    return ebi_rt_v1_invoke_frame(out, ctx, nullptr, caller, caller->bytes, innerStart,
                                  innerComplete);
}

int32_t hostComplete(void* out, Context*, const void* state, void* child, int32_t status) {
    CHECK(!status && readWord(state) == 10 && readWord(child) == 3);
    return publish(out, 13);
}

void mixedChain(std::ostream& out, bool cancel) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    auto* parent = push(ctx);
    parent->value = 29;
    auto enter = [](void* slot, Context* owner, const void*) -> int32_t {
        const uint64_t state = 10;
        return ebi_rt_v1_invoke(slot, owner, nullptr, &state, sizeof(state), hostStart,
                                hostComplete);
    };
    auto finish = [](void* slot, Context* owner, const void* state, void* child, int32_t status) {
        auto* caller = current(owner, state);
        CHECK(!status && caller->value == 29 && readWord(child) == 13);
        pop(owner, caller);
        return publish(slot, 42);
    };
    uint64_t result = untouched;
    CHECK(ebi_rt_v1_invoke_frame(&result, ctx, nullptr, parent, parent->bytes, enter, finish) ==
          EBI_RESUME_WAITING);
    OK(ebi_rt_v1_process_leave(ctx));
    pending(ctx, EBI_RT_PENDING_YIELD, sizeof(uint64_t));
    CHECK(ebi_rt_v1_resume(&result, ctx) == EBI_RESUME_WAITING && result == untouched);
    pending(ctx, EBI_RT_PENDING_YIELD, sizeof(uint64_t));
    CHECK(frames(ctx).frames == 3 && frames(ctx).pops == 1);
    if (cancel) {
        OK(ebi_rt_v1_context_exit(ctx));
        CHECK(frames(ctx).exit_reclaims == 3 && result == untouched);
    } else {
        CHECK(!ebi_rt_v1_resume(&result, ctx) && result == 42);
    }
    record(out, cancel ? "mixed_chain_cancel" : "mixed_chain", ctx);
}

void closeInChild(std::ostream& out) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    auto* parent = push(ctx);
    uint64_t result = untouched;
    auto close = [](void*, Context* owner, const void*) -> int32_t {
        CHECK(ebi_rt_v1_process_leave(owner) == EBI_RT_BADARG);
        OK(ebi_rt_v1_context_exit(owner));
        OK(ebi_rt_v1_process_leave(owner));
        return 0;
    };
    CHECK(ebi_rt_v1_invoke_frame(&result, ctx, nullptr, parent, parent->bytes, close, noComplete) ==
          EBI_RESUME_CLOSED);
    CHECK(result == untouched && frames(ctx).exit_reclaims == 1);
    record(out, "close_in_child", ctx);
}

void unbalanced(std::ostream& out) {
    Owner ctx;
    OK(ebi_rt_v1_process_enter(ctx));
    auto* parent = push(ctx);
    uint64_t result = untouched;
    auto broken = [](void*, Context* owner, const void*) -> int32_t {
        push(owner, large);
        return 0; // Attempt completion while the child still hides the caller.
    };
    CHECK(ebi_rt_v1_invoke_frame(&result, ctx, nullptr, parent, parent->bytes, broken,
                                 noComplete) == EBI_RESUME_TRAP);
    CHECK(result == untouched && frames(ctx).frames == 2);
    OK(ebi_rt_v1_process_leave(ctx));
    CHECK(frames(ctx).exit_reclaims == 2 && ebi_rt_v1_process_enter(ctx) == EBI_RT_CLOSED);
    record(out, "unbalanced_child", ctx);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc <= 2 && ebi_rt_abi_version() == EBI_RT_ABI_V1);
    std::ofstream file;
    if (argc == 2)
        file.open(argv[1]);
    std::ostream& out = argc == 2 ? static_cast<std::ostream&>(file) : std::cout;
    segments(out);
    registration(out);
    calls(out, Path::ready, "ready");
    calls(out, Path::delayed, "receive_then_yield");
    calls(out, Path::error, "exception");
    calls(out, Path::cancelActive, "cancel_before_leave");
    calls(out, Path::cancelParked, "cancel_parked");
    mixed(out);
    mixedChain(out, false);
    mixedChain(out, true);
    closeInChild(out);
    repeated(out);
    unbalanced(out);
    CHECK(out.flush());
}
