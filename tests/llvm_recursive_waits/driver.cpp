#include "../llvm_frames.hpp"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <pthread.h>
#include <thread>

using Context = ebi_rt_context;
using Number = __int128_t;
extern "C" {
int32_t ebi_15_recursive_waits_walk_3(Number*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_15_recursive_waits_recover_3(Number*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_15_recursive_waits_mutual_1(Number*, Context*, uint32_t);
int32_t ebi_15_recursive_waits_callback_1(Number*, Context*, uint32_t);
}

namespace {
constexpr unsigned depth = 4097;
constexpr Number sentinel = Number{12345} << 80;
constexpr int waiting = EBI_RESUME_WAITING;

void check(bool ok, std::source_location loc = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "recursive wait check failed at line %u\n", loc.line());
        std::abort();
    }
}

struct Sizes {
    uint64_t walk, recover, mutual, relay, callback, helper;
};

struct Process {
    Context* ctx{};
    Number slots[2]{sentinel, sentinel};
    unsigned active{};
    int32_t status{};

    Process(unsigned mode, unsigned quota) {
        check(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0));
        const ebi_rt_stack_config cfg{quota, mode, 65536, 65536, EBI_RT_STACK_MIN_RESERVE};
        check(!ebi_rt_v1_stack_configure(ctx, &cfg));
    }
    ~Process() { ebi_rt_v1_context_destroy(ctx); }

    ebi_rt_mailbox_stats mail() const {
        ebi_rt_mailbox_stats m{};
        check(!ebi_rt_v1_mailbox_stats(&m, ctx) && !m.saved_bytes);
        check(m.suspensions == m.resumes + m.pending + m.cancellations);
        check(m.sends == m.receives + m.queued + m.exit_discards);
        return m;
    }
    ebi_rt_stack_stats stack() const {
        ebi_rt_stack_stats s{};
        check(!ebi_rt_v1_stack_stats(&s, ctx));
        check(!s.sync_entries && !s.native_pushes && s.process_pushes == s.frames + s.process_pops);
        return s;
    }
    void parked(unsigned frames, uint64_t bytes, unsigned kind = EBI_RT_PENDING_YIELD) const {
        check(status == waiting && slots[0] == sentinel && slots[1] == sentinel);
        uint32_t k{};
        check(!ebi_rt_v1_pending_kind(&k, ctx) && k == kind);
        check(parkedFrames(ctx, frames).used_bytes == bytes);
    }
    void resume() {
        check(status == waiting && slots[0] == sentinel && slots[1] == sentinel);
        active ^= 1;
        status = ebi_rt_v1_resume(&slots[active], ctx);
        check(slots[active ^ 1] == sentinel);
    }
    void finished(int expected, Number value = sentinel) const {
        check(status == expected && slots[active] == value && slots[active ^ 1] == sentinel);
        const auto f = releasedFrames(ctx);
        check(f.grows > 1 && f.pushes == f.pops);
        const auto s = stack();
        check(!s.used_bytes && !s.frames && !s.exit_reclaims);
        check(s.process_allocations == s.process_releases && !mail().cancellations);
    }
    void markers(unsigned entered, unsigned returned = 0) const {
        const char* patterns[] = {"entered", "returned"};
        auto unexpected = [](void*, Context*, const void*, uint32_t) -> int32_t {
            std::abort();
        };
        check(!ebi_rt_v1_process_enter(ctx));
        for (unsigned i = 0; i < entered + returned; ++i) {
            uint32_t selected = UINT32_MAX;
            check(!ebi_rt_v1_receive(&selected, ctx, patterns, 2, 0, nullptr, 0, unexpected));
            check(selected == (i >= entered ? 1u : 0u));
        }
        check(!ebi_rt_v1_process_leave(ctx));
        check(!mail().queued && !mail().timeouts);
    }
};

enum class Case { Ready, Deferred, Arithmetic, Catch, Short, Cancel, Growth };

void walk(unsigned mode, const Sizes& bytes, Case path) {
    const bool ready = path == Case::Ready;
    const bool growth = path == Case::Growth;
    const bool caught = path == Case::Catch || growth;
    const bool shortStack = path == Case::Short;
    const unsigned n = growth ? 2 * depth : depth + shortStack;
    const unsigned x = path == Case::Arithmetic || path == Case::Catch ? 0 : 7;
    const unsigned y = 3;
    Process run(mode, 2 * n - shortStack);
    if (ready)
        check(!ebi_rt_v1_send_atom(run.ctx, "done"));
    auto start = caught ? ebi_15_recursive_waits_recover_3 : ebi_15_recursive_waits_walk_3;
    run.status = start(run.slots, run.ctx, n, x, y);
    const auto prefix = caught ? bytes.recover : 0;
    for (unsigned i = 1; i <= depth; ++i) {
        run.parked(i + caught, i * bytes.walk + prefix);
        check(run.stack().used_bytes == 2 * i && run.stack().frames == i);
        const auto m = run.mail();
        check(m.suspensions == i && m.sends == i + ready && !m.receives);
#ifdef EBI_RT_TESTING
        if (growth && i == depth)
            check(!ebi_rt_test_fail_next(run.ctx, EBI_RT_TEST_FRAME_GROW, EBI_RT_ENOMEM));
#endif
        run.resume();
    }
    if (shortStack) {
        run.finished(EBI_RESUME_SYSTEM_LIMIT);
        check(run.stack().limit_failures == 1 && run.stack().peak_bytes == 2 * depth);
        check(run.mail().sends == depth && !run.mail().receives);
        run.markers(depth);
        return;
    }
    if (growth) {
        // The next requested segment fails before its first activation can
        // send a marker. Unwind to the outer finalizer on the original fiber.
        while (run.stack().frames) {
            check(run.mail().sends < n);
            run.resume();
        }
        run.parked(1, bytes.recover);
        auto m = run.mail();
        check(m.sends >= depth && m.sends < n && m.suspensions == m.sends + 1);
        check(!m.receives && !run.stack().limit_failures);
        run.resume();
        run.finished(0, -12);
        run.markers(m.sends);
        return;
    }
    if (!ready) {
        run.parked(depth + 1 + caught, (depth + 1) * bytes.walk + prefix, EBI_RT_PENDING_RECEIVE);
        auto before = frameStats(run.ctx);
        run.resume();
        check(sameFrameStats(before, frameStats(run.ctx)) && run.mail().sends == depth);
        if (path == Case::Cancel) {
            check(!ebi_rt_v1_context_exit(run.ctx));
            check(!ebi_rt_v1_context_exit(run.ctx));
            releasedFrames(run.ctx, depth + 1);
            check(run.stack().exit_reclaims == depth && !run.stack().used_bytes);
            check(run.mail().cancellations == 1 && run.mail().exit_discards == depth);
            run.resume();
            check(run.status == EBI_RESUME_CLOSED && run.slots[run.active] == sentinel);
            return;
        }
        std::thread sender([&] {
            check(!ebi_rt_v1_send_atom(run.ctx, "done"));
            Number other = sentinel;
            check(ebi_rt_v1_resume(&other, run.ctx) == EBI_RESUME_NOT_OWNER && other == sentinel);
        });
        sender.join();
        check(sameFrameStats(before, frameStats(run.ctx)) && !run.mail().receives);
        run.resume();
    }
    if (caught) {
        run.parked(1, bytes.recover);
        check(!run.stack().frames);
        run.resume();
        run.finished(0, -3);
    } else if (!x) {
        run.finished(1);
    } else {
        // Odd depth swaps X and Y before the terminal division.
        const auto sum = ((depth + 1) / 2) * (256 * x + y) + (depth / 2) * (256 * y + x);
        run.finished(0, sum + y / x);
    }
    const auto m = run.mail();
    check(m.sends == depth + 1 + (x ? depth : 0) && m.receives == 1);
    check(m.suspensions == depth + !ready + caught && !m.timeouts);
    check(run.stack().process_pushes == depth && run.stack().peak_bytes == 2 * depth);
    run.markers(depth, x ? depth : 0);
}

#ifndef EBI_RT_TESTING
void indirect(unsigned mode, const Sizes& bytes, bool callback) {
    Process run(mode, 0);
    auto start = callback ? ebi_15_recursive_waits_callback_1 : ebi_15_recursive_waits_mutual_1;
    auto head = callback ? bytes.callback : bytes.mutual;
    auto saved = callback ? bytes.helper : bytes.relay;
    run.status = start(run.slots, run.ctx, depth);
    for (unsigned i = 0; i < depth; ++i) {
        run.parked(i + 1, head + i * saved);
        run.resume();
    }
    if (!callback)
        for (unsigned i = depth; i; --i) {
            run.parked(i, i * saved);
            run.resume();
        }
    run.finished(0, callback ? 5 + 2 * depth : depth);
    check(run.mail().resumes == (callback ? depth : 2 * depth));
    check(!run.stack().process_pushes && !run.mail().sends);
}
#endif

void* exercise(void* arg) {
    const auto& sizes = *static_cast<Sizes*>(arg);
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
#ifdef EBI_RT_TESTING
        walk(mode, sizes, Case::Growth);
#else
        for (auto path : {Case::Ready, Case::Deferred, Case::Arithmetic, Case::Catch, Case::Short,
                          Case::Cancel})
            walk(mode, sizes, path);
        indirect(mode, sizes, false);
        indirect(mode, sizes, true);
#endif
    }
    return nullptr;
}
} // namespace

int main(int argc, char** argv) {
    check(argc == 7);
    auto size = [&](int i) {
        return std::strtoull(argv[i], nullptr, 10);
    };
    Sizes sizes{size(1), size(2), size(3), size(4), size(5), size(6)};
    // Keep the native stack smaller than the retained process frames.
    pthread_attr_t attrs;
    pthread_t owner;
    check(!pthread_attr_init(&attrs));
    check(!pthread_attr_setstacksize(&attrs, 256 * 1024));
    check(!pthread_create(&owner, &attrs, exercise, &sizes));
    check(!pthread_attr_destroy(&attrs));
    check(!pthread_join(owner, nullptr));
}
