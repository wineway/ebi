#include "ebi_processes.h"
#ifdef EBI_ENABLE_GC
#include "ebi_views.h"
#endif

#include <algorithm>
#include <array>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <latch>
#include <source_location>
#include <thread>

namespace {
using Context = ebi_rt_context;
using Pid = uint64_t;
using Status = int32_t;
constexpr uint8_t marker = 0xa6, answer = 0x5c;
constexpr Pid untouched = UINT64_MAX;
constexpr auto waiting = EBI_RESUME_WAITING;
constexpr uint64_t quota = 8, stackQuota = 64;

void check(bool condition, std::source_location here = std::source_location::current()) {
    if (!condition) {
        std::fprintf(stderr, "%s failed at line %u\n", here.function_name(), here.line());
        std::abort();
    }
}

void ok(Status status, std::source_location here = std::source_location::current()) {
    if (status != EBI_RT_OK) {
        std::fprintf(stderr, "unexpected runtime status %d in %s at line %u\n", status,
                     here.function_name(), here.line());
        std::abort();
    }
}

Pid self(Context* ctx) {
    Pid id{};
    ok(ebi_rt_v1_self_pid(&id, ctx));
    check(id != 0);
    return id;
}

Status unreachable(void*, Context*, const void*, uint32_t) {
    check(false);
    return EBI_RESUME_TRAP;
}

Status wait(Context* ctx, const char* atom, ebi_rt_resume_fn resume) {
    uint32_t index = UINT32_MAX;
    check(ebi_rt_v1_receive(&index, ctx, &atom, 1, UINT64_MAX, nullptr, 0, resume) ==
          EBI_RT_WAITING);
    check(index == UINT32_MAX);
    return waiting;
}

uint32_t poll(Context* ctx, std::initializer_list<const char*> atoms) {
    uint32_t index = UINT32_MAX;
    ok(ebi_rt_v1_receive(&index, ctx, atoms.begin(), atoms.size(), 0, nullptr, 0, unreachable));
    return index;
}

struct Local {
    ebi_rt_handle owner{};
    void* frame{};

    void reserve(Context* ctx, uint8_t tag) {
        ok(ebi_rt_v1_alloc(&owner, ctx, quota));
        ok(ebi_rt_v1_write(ctx, owner, 0, &tag, 1));
        ebi_rt_handle extra = untouched;
        check(ebi_rt_v1_alloc(&extra, ctx, 1) == EBI_RT_ENOMEM && extra == untouched);
        ok(ebi_rt_v1_stack_push(&frame, ctx, stackQuota, 1, nullptr));
        *static_cast<uint8_t*>(frame) = tag;
        void* overflow{};
        check(ebi_rt_v1_stack_push(&overflow, ctx, 1, 1, nullptr) == EBI_RT_SYSTEM_LIMIT &&
              !overflow);
    }

    void release(Context* ctx, uint8_t tag) const {
        uint8_t byte{};
        ok(ebi_rt_v1_load_u8(&byte, ctx, owner, 0));
        check(byte == tag && *static_cast<uint8_t*>(frame) == tag);
        ok(ebi_rt_v1_stack_pop(ctx, frame));
        ok(ebi_rt_v1_free(ctx, owner));
    }
};

// A separate host observation record for each simultaneous driver invocation.
struct Trial {
    Context* root{};
    ebi_process_entry start{};
    uint32_t width{};
    alignas(16) std::array<uint8_t, 48> output{};
    std::array<uint8_t, EBI_PROCESS_MAX_CAPTURE + 1> capture{};
    Pid parent{}, child{}, grandchild{}, successor{};
#ifdef EBI_ENABLE_GC
    ebi_rt_view_root view{};
#endif
    Local parentData, childData;
    uintptr_t slots[2][2]{};
    unsigned visits[2]{};
};

thread_local Trial trial;

void turn(void* out, Context* ctx, uint32_t index = 0) {
    const unsigned process = ctx != trial.root;
    check(index == 0 && self(ctx) == (process ? trial.child : trial.parent));
    check(
        std::all_of(trial.output.begin(), trial.output.end(), [](auto b) { return b == marker; }));
    auto address = reinterpret_cast<uintptr_t>(out);
    check(out && address % 16 == 0 && out != trial.output.data() + 16);
    const unsigned slot = trial.visits[process]++ % 2;
    auto& expected = trial.slots[process][slot];
    if (expected)
        check(address == expected);
    expected = address;
    check(address != trial.slots[process][1 - slot]);
    for (auto other : trial.slots[1 - process])
        check(address != other);
    // Even a dirty intermediate slot must not leak into the caller's destination.
    std::memset(out, marker + 1, trial.width);
}

Status done(void* out) {
    std::memset(out, answer, trial.width);
    return 0;
}

Status entry(void* out, Context* ctx) {
    check(ctx == trial.root);
    ok(ebi_rt_v1_process_enter(ctx));
    trial.parent = self(ctx);
    turn(out, ctx);
    auto status = trial.start(out, ctx);
    ok(ebi_rt_v1_process_leave(ctx));
    return status;
}

ebi_process_config config(uint64_t maximum, uint64_t cancel) {
    return {quota, {stackQuota, EBI_RT_MODE_NONPREEMPTIVE, 4096, 1024, 0}, cancel, maximum};
}

ebi_process_stats run(ebi_process_entry start, Status expected = 0, uint64_t maximum = 3,
                      uint64_t cancel = 0, uint32_t width = 8) {
    trial = {};
    trial.start = start;
    trial.width = width;
    trial.output.fill(marker);
    auto settings = config(maximum, cancel);
    Context*& root = trial.root;
    ok(ebi_rt_v1_context_create(&root, EBI_RT_ABI_V1, quota, quota));
    ebi_process_stats s{};
    ok(ebi_process_v1_run(trial.output.data() + 16, width, root, entry, &settings, &s));
    check(s.status == expected && s.peak >= 1 && s.peak <= maximum);
    check(s.fiber && s.fiber == (trial.parent >> 32) && s.idle_rounds <= s.empty_polls);
    check(s.spawned == s.completed + s.failed + s.stopped);
    check(s.child_allocations == s.child_releases);
    check(s.child_suspensions == s.child_resumes + s.child_mailbox_cancellations);
    for (unsigned i = 0; i < trial.output.size(); ++i) {
        bool published = !expected && i >= 16 && i < 16 + width;
        check(trial.output[i] == (published ? answer : marker));
    }
    Pid invalid = untouched;
    check(ebi_rt_v1_self_pid(&invalid, root) == EBI_RT_NOT_OWNER && invalid == untouched);
    ebi_rt_mailbox_stats mail{};
    ok(ebi_rt_v1_mailbox_stats(&mail, root));
    check(!mail.pending && !mail.saved_bytes && mail.cancellations == (expected == waiting));
    check(ebi_rt_v1_process_enter(root) == EBI_RT_CLOSED);
    ebi_process_stats duplicate{};
    duplicate.turns = untouched;
    check(ebi_process_v1_run(trial.output.data() + 16, width, root, entry, &settings, &duplicate) ==
          EBI_RT_CLOSED);
    check(duplicate.turns == untouched);
#ifdef EBI_ENABLE_GC
    if (trial.view) {
        ebi_rt_view_info info{};
        check(ebi_rt_v1_view_info(&info, root, trial.view) == EBI_RT_CLOSED);
        ebi_rt_view_stats views{};
        ok(ebi_rt_v1_view_stats(&views, root));
        check(!views.roots && !views.objects && views.reclaimed_objects == 1);
    }
#endif
    ok(ebi_rt_v1_context_exit(root));
    ok(ebi_rt_v1_mailbox_stats(&mail, root));
    check(!mail.pending && !mail.saved_bytes && mail.cancellations == (expected == waiting));
    ebi_rt_stats resources{};
    ok(ebi_rt_v1_stats(&resources, root));
    check(!resources.live_handles && !resources.charged_bytes &&
          resources.allocations == resources.releases);
    ebi_rt_v1_context_destroy(root);
    root = nullptr;
    return s;
}

Status grandchild(void*, Context* ctx, const void* raw) {
    Pid parent{};
    std::memcpy(&parent, raw, sizeof(parent));
    check(parent == trial.child && self(ctx) == trial.grandchild);
    Local local;
    local.reserve(ctx, 33);
    local.release(ctx, 33);
    ok(ebi_rt_v1_send_pid(ctx, parent, "finished"));
    return 0;
}

Status childDone(void* out, Context* ctx, const void*, uint32_t index) {
    turn(out, ctx, index);
    trial.childData.release(ctx, 22);
    ok(ebi_rt_v1_send_pid(ctx, trial.parent, "done"));
    std::memset(out, 0x33, trial.width);
    return 0;
}

Status childAgain(void* out, Context* ctx, const void*, uint32_t index) {
    turn(out, ctx, index);
    auto parent = self(ctx);
    ok(ebi_rt_v1_spawn(&trial.grandchild, ctx, &parent, sizeof(parent), grandchild));
    check(trial.grandchild != parent && trial.grandchild != trial.parent);
    return wait(ctx, "finished", childDone);
}

Status childReply(void* out, Context* ctx, const void*, uint32_t index) {
    turn(out, ctx, index);
    check(ebi_rt_v1_yield(ctx, nullptr, 0, childAgain) == EBI_RT_WAITING);
    return waiting;
}

Status child(void* out, Context* ctx, const void* raw) {
    turn(out, ctx);
    check(ctx != trial.root && raw && raw != trial.capture.data() &&
          reinterpret_cast<uintptr_t>(raw) % 16 == 0);
    Pid parent{};
    std::memcpy(&parent, raw, sizeof(parent));
    check(parent == trial.parent);
    auto bytes = static_cast<const uint8_t*>(raw);
    for (unsigned i = sizeof(Pid); i < EBI_PROCESS_MAX_CAPTURE; ++i)
        check(bytes[i] == uint8_t(i));
    Pid pid = untouched;
    check(ebi_rt_v1_self_pid(&pid, trial.root) == EBI_RT_NOT_OWNER && pid == untouched);
    check(ebi_rt_v1_spawn(&pid, trial.root, nullptr, 0, child) == EBI_RT_NOT_OWNER &&
          pid == untouched);
    check(ebi_rt_v1_send_pid(trial.root, parent, "fake") == EBI_RT_NOT_OWNER);
    uint8_t byte = marker;
    check(ebi_rt_v1_load_u8(&byte, ctx, trial.parentData.owner, 0) == EBI_RT_NOT_OWNER &&
          byte == marker);
    trial.childData.reserve(ctx, 22);
    check(poll(ctx, {"second", "first", "first"}) == 1);
    check(poll(ctx, {"second", "first"}) == 0 && poll(ctx, {"skipped"}) == 0);
    ok(ebi_rt_v1_send_pid(ctx, parent, "request"));
    return wait(ctx, "reply", childReply);
}

Status finish(void* out, Context* ctx, const void*, uint32_t index) {
    turn(out, ctx, index);
    trial.parentData.release(ctx, 11);
    return done(out);
}

Status reply(void* out, Context* ctx, const void*, uint32_t index) {
    turn(out, ctx, index);
    ok(ebi_rt_v1_send_pid(ctx, trial.child, "reply"));
    return wait(ctx, "done", finish);
}

Status conversation(void*, Context* ctx) {
    trial.parentData.reserve(ctx, 11);
    auto& data = trial.capture;
    std::memcpy(data.data(), &trial.parent, sizeof(Pid));
    for (unsigned i = sizeof(Pid); i < data.size(); ++i)
        data[i] = uint8_t(i);
    Pid id = untouched;
    check(ebi_rt_v1_spawn(&id, ctx, data.data(), data.size(), child) == EBI_RT_SYSTEM_LIMIT);
    check(ebi_rt_v1_spawn(&id, ctx, nullptr, 1, child) == EBI_RT_BADARG);
    check(ebi_rt_v1_spawn(&id, ctx, nullptr, 0, nullptr) == EBI_RT_BADARG && id == untouched);
    check(ebi_rt_v1_send_pid(ctx, 0, "bad") == EBI_RT_BADARG);
    check(ebi_rt_v1_send_pid(ctx, trial.parent, nullptr) == EBI_RT_BADARG);
    ok(ebi_rt_v1_spawn(&trial.child, ctx, data.data(), EBI_PROCESS_MAX_CAPTURE, child));
    check(trial.child != trial.parent && !trial.visits[1]);
    data.fill(0);
    for (auto atom : {"skipped", "first", "second"})
        ok(ebi_rt_v1_send_pid(ctx, trial.child, atom));
    return wait(ctx, "request", reply);
}

Status failed(void* out, Context* ctx, const void*) {
    turn(out, ctx);
    ebi_rt_handle owner{};
    ok(ebi_rt_v1_alloc(&owner, ctx, quota));
    ok(ebi_rt_v1_send_pid(ctx, trial.parent, "failed"));
    return 1;
}

Status replacement(void*, Context* ctx, const void*) {
    check(self(ctx) == trial.successor && self(ctx) != trial.child);
    check(poll(ctx, {"stale"}) == 1);
    ok(ebi_rt_v1_send_pid(ctx, trial.parent, "replacement"));
    return 0;
}

Status replaced(void* out, Context* ctx, const void*, uint32_t index) {
    turn(out, ctx, index);
    return done(out);
}

Status replace(void* out, Context* ctx, const void*, uint32_t index) {
    turn(out, ctx, index);
    // Reuse the live-process budget without reusing the terminated child's identity.
    ok(ebi_rt_v1_spawn(&trial.successor, ctx, nullptr, 0, replacement));
    check(trial.successor != trial.child);
    ok(ebi_rt_v1_send_pid(ctx, trial.child, "stale"));
    return wait(ctx, "replacement", replaced);
}

Status limited(void*, Context* ctx) {
    ok(ebi_rt_v1_spawn(&trial.child, ctx, nullptr, 0, failed));
    Pid id = untouched;
    check(ebi_rt_v1_spawn(&id, ctx, nullptr, 0, replacement) == EBI_RT_SYSTEM_LIMIT);
    check(id == untouched && !trial.visits[1]);
    return wait(ctx, "failed", replace);
}

#ifdef EBI_ENABLE_GC
ebi_rt_view_root keepView(Context* ctx) {
    const std::array<uint8_t, quota> payload{1, 2, 3, 4};
    ebi_rt_view_root view{}, extra = untouched;
    ok(ebi_rt_v1_view_create(&view, ctx, payload.data(), payload.size()));
    check(ebi_rt_v1_view_create(&extra, ctx, payload.data(), 1) == EBI_RT_ENOMEM);
    check(extra == untouched);
    return view;
}
#endif

Status park(void* out, Context* ctx, const void*) {
    turn(out, ctx);
    ebi_rt_handle buffer{}, cell{};
    constexpr ebi_rt_cell_type word{EBI_RT_CELL_ABI, 4, 4, "u32", "4"};
    constexpr uint32_t field = 0xdeadbeef;
    ok(ebi_rt_v1_alloc(&buffer, ctx, 4));
    ok(ebi_rt_v1_cell_alloc(&cell, ctx, &word, &field));
    void* slot{};
    ok(ebi_rt_v1_stack_push(&slot, ctx, stackQuota, 1, nullptr));
#ifdef EBI_ENABLE_GC
    ebi_rt_view_info info{};
    check(ebi_rt_v1_view_info(&info, ctx, trial.view) == EBI_RT_NOT_OWNER);
    // The driver collects live roots at suspension and reclaims them at exit.
    keepView(ctx);
#endif
    ok(ebi_rt_v1_send_pid(ctx, self(ctx), "unread"));
    ok(ebi_rt_v1_send_pid(ctx, trial.parent, "parked"));
    return wait(ctx, "never", unreachable);
}

template <Status outcome>
Status stop(void* out, Context* ctx, const void*, uint32_t index) {
    turn(out, ctx, index);
    if (outcome == waiting)
        return wait(ctx, "never", unreachable);
    return outcome ? outcome : done(out);
}

template <Status outcome>
Status stopping(void*, Context* ctx) {
#ifdef EBI_ENABLE_GC
    trial.view = keepView(ctx);
#endif
    ok(ebi_rt_v1_spawn(&trial.child, ctx, nullptr, 0, park));
    return wait(ctx, "parked", stop<outcome>);
}

template <Status outcome>
void cleanup() {
    auto s = run(stopping<outcome>, outcome, 2, outcome == waiting ? 2 : 0);
    check(s.spawned == 1 && s.stopped == 1 && s.peak == 2 && s.turns == 3 && s.sent == 2);
    check(s.child_allocations == 2 && s.child_exit_reclaims == 2);
    check(s.child_cell_exit_reclaims == 1 && s.child_stack_exit_reclaims == 1);
    check(s.child_mailbox_cancellations == 1 && s.child_mailbox_exit_discards == 1);
    check(s.child_suspensions == 1 && !s.child_resumes);
#ifdef EBI_ENABLE_GC
    check(s.child_view_collections == 1 && s.child_view_reclaimed_objects == 1);
#else
    check(!s.child_view_collections && !s.child_view_reclaimed_objects);
#endif
}

std::barrier both(2);
std::array<Pid, 2> roots{};
thread_local unsigned side{};

Status independent(void* out, Context* ctx) {
    roots[side] = self(ctx);
    both.arrive_and_wait();
    check(roots[0] != roots[1]);
    check(ebi_rt_v1_send_pid(ctx, roots[1 - side], "foreign") == EBI_RT_NOT_OWNER);
    ok(ebi_rt_v1_send_pid(ctx, roots[side], "local"));
    both.arrive_and_wait();
    check(poll(ctx, {"foreign"}) == 1 && poll(ctx, {"local"}) == 0);
    return done(out);
}

void overlap(unsigned which) {
    side = which;
    auto s = run(independent, 0, 1);
    check(s.sent == 1 && !s.discarded && !s.spawned && s.turns == 1 && s.peak == 1);
}

Status stale(void* out, Context* ctx) {
    for (auto old : roots)
        check(ebi_rt_v1_send_pid(ctx, old, "old") == EBI_RT_NOT_OWNER);
    return done(out);
}

struct Delivery {
    std::latch parked{1}, delivered{1};
    Context* receiver{};
    Pid pid{};
} delivery;

Status resumedByOwner(void* out, Context* ctx, const void*, uint32_t index) {
    delivery.delivered.wait();
    turn(out, ctx, index);
    check(self(ctx) == delivery.pid);
    // Only one callback may run. Both an older and a duplicate message
    // remain available in arrival order for ordinary selective receive.
    check(poll(ctx, {"go", "older"}) == 1);
    check(poll(ctx, {"go"}) == 0 && poll(ctx, {"go"}) == 1);
    trial.parentData.release(ctx, 91);
    return done(out);
}

Status externalWait(void*, Context* ctx) {
    trial.parentData.reserve(ctx, 91);
    delivery.receiver = ctx;
    delivery.pid = self(ctx);
    const auto status = wait(ctx, "go", resumedByOwner);
    delivery.parked.count_down();
    return status;
}

void externalDelivery() {
    std::thread sender([] {
        delivery.parked.wait();
        auto* ctx = delivery.receiver;
        // An unrelated fiber can finish and retire while this one waits.
        auto other = run(stale, 0, 1);
        check(other.fiber != (delivery.pid >> 32));
        Pid output = untouched;
        check(ebi_rt_v1_self_pid(&output, ctx) == EBI_RT_NOT_OWNER);
        check(ebi_rt_v1_spawn(&output, ctx, nullptr, 0, child) == EBI_RT_NOT_OWNER);
        check(ebi_rt_v1_process_enter(ctx) == EBI_RT_NOT_OWNER);
        check(ebi_rt_v1_resume(&output, ctx) == EBI_RESUME_NOT_OWNER);
        check(ebi_rt_v1_context_exit(ctx) == EBI_RT_NOT_OWNER && output == untouched);
        ok(ebi_rt_v1_send_atom(ctx, "older"));
        ok(ebi_rt_v1_send_atom(ctx, "go"));
        ok(ebi_rt_v1_send_atom(ctx, "go"));
        delivery.delivered.count_down();
    });
    const auto s = run(externalWait, 0, 1);
    sender.join();
    check(s.turns == 2 && !s.spawned && s.empty_polls == s.idle_rounds);
}

void invalid() {
    Context* ctx{};
    ok(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, quota));
    ok(ebi_rt_v1_process_enter(ctx));
    Pid pid = untouched;
    check(ebi_rt_v1_self_pid(&pid, ctx) == EBI_RT_NOT_OWNER && pid == untouched);
    check(ebi_rt_v1_spawn(&pid, ctx, nullptr, 0, child) == EBI_RT_NOT_OWNER && pid == untouched);
    check(ebi_rt_v1_send_pid(ctx, roots[0], "old") == EBI_RT_NOT_OWNER);
    ok(ebi_rt_v1_process_leave(ctx));

    auto settings = config(2, 0);
    ebi_process_stats stats{};
    stats.turns = untouched;
    std::array<uint8_t, 32> out;
    out.fill(marker);
    auto reject = [&](uint32_t width) {
        check(ebi_process_v1_run(out.data(), width, ctx, entry, &settings, &stats) ==
              EBI_RT_BADARG);
        check(stats.turns == untouched);
        check(std::all_of(out.begin(), out.end(), [](auto b) { return b == marker; }));
    };
    for (auto width : {0u, 3u, 17u})
        reject(width);
    settings.max_processes = 0;
    reject(8);
    settings.max_processes = EBI_PROCESS_MAX_LIMIT + 1;
    reject(8);
    settings = config(2, 0);
    // A former host entry cannot be adopted by a new group on the same worker.
    check(ebi_process_v1_run(out.data(), 8, ctx, entry, &settings, &stats) == EBI_RT_NOT_OWNER);
    ebi_rt_v1_context_destroy(ctx);
    ok(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, quota));
    std::thread foreign([&] {
        check(ebi_process_v1_run(out.data(), 8, ctx, entry, &settings, &stats) == EBI_RT_NOT_OWNER);
    });
    foreign.join();
    check(stats.turns == untouched);
    check(std::all_of(out.begin(), out.end(), [](auto b) { return b == marker; }));
    // A driver failure after queuing a child must not publish either output.
    auto missingContinuation = [](void* slot, Context* root) -> Status {
        ok(ebi_rt_v1_process_enter(root));
        Pid queued{};
        ok(ebi_rt_v1_spawn(&queued, root, nullptr, 0, child));
        std::memset(slot, answer, 8);
        ok(ebi_rt_v1_process_leave(root));
        return waiting;
    };
    check(ebi_process_v1_run(out.data(), 8, ctx, missingContinuation, &settings, &stats) ==
          EBI_RT_TRAP);
    check(ebi_rt_v1_process_enter(ctx) == EBI_RT_CLOSED);
    check(stats.turns == untouched);
    check(std::all_of(out.begin(), out.end(), [](auto b) { return b == marker; }));
    ok(ebi_rt_v1_context_exit(ctx));
    ebi_rt_v1_context_destroy(ctx);

    // A host callback that unwinds past its process interval cannot leave
    // the root active, even when the entry allocated a live process slot.
    ok(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, quota));
    auto throws = [](void*, Context* root) -> Status {
        ok(ebi_rt_v1_process_enter(root));
        Local data;
        data.reserve(root, 17);
        throw 17;
    };
    check(ebi_process_v1_run(out.data(), 8, ctx, throws, &settings, &stats) == EBI_RT_TRAP);
    check(stats.turns == untouched);
    check(std::all_of(out.begin(), out.end(), [](auto b) { return b == marker; }));
    ebi_rt_stack_stats stack{};
    ebi_rt_stats memory{};
    ok(ebi_rt_v1_stack_stats(&stack, ctx));
    ok(ebi_rt_v1_stats(&memory, ctx));
    check(!stack.frames && !stack.used_bytes && stack.exit_reclaims == 1);
    check(!memory.live_handles && !memory.active_blocks && memory.exit_reclaims == 1);
    check(ebi_rt_v1_process_enter(ctx) == EBI_RT_CLOSED);
    ebi_rt_v1_context_destroy(ctx);
}
} // namespace

int main() {
    auto group = run(conversation);
    check(group.spawned == 2 && group.completed == 2 && group.peak == 3 && group.turns == 8);
    check(group.sent == 7 && !group.discarded);
    check(group.child_allocations == 2 && !group.child_exit_reclaims &&
          !group.child_stack_exit_reclaims);
    check(group.child_suspensions == 3 && group.child_resumes == 3);
    check(trial.visits[0] == 3 && trial.visits[1] == 4);

    auto limit = run(limited, 0, 2);
    check(limit.spawned == 2 && limit.completed == 1 && limit.failed == 1 && limit.peak == 2);
    check(limit.sent == 2 && limit.discarded == 1 && limit.turns == 5);
    check(limit.child_allocations == 1 && limit.child_exit_reclaims == 1);

    cleanup<0>();
    cleanup<1>();
    cleanup<waiting>();
    auto early = run(stopping<waiting>, waiting, 2, 1);
    check(early.spawned == 1 && early.stopped == 1 && early.turns == 1 && !early.sent);
    check(!trial.visits[1] && !early.child_allocations && !early.child_mailbox_cancellations);

    std::thread peer(overlap, 1);
    overlap(0);
    peer.join();
    externalDelivery();
    invalid();
    for (auto width : {1u, 2u, 4u, 8u, 16u})
        check(!run(stale, 0, 1, 0, width).sent);
    std::puts("process group tests passed");
}
