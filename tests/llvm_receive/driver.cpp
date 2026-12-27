// Exercise the compiler's generated entry points and continuations. The
// driver supplies only a process, messages, fresh result slots and workers.
#include "ebi_mailbox.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <pthread.h>
#include <source_location>
#include <thread>

using Status = int32_t;
using Context = ebi_rt_context;
using Binary = ebi_rt_binary;

extern "C" {
Status ebi_6_parked_wait_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_poll_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_timed_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_nested_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_fault_2(uint8_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_around_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_late_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_tail_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_owned_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_parked_vector_1(uint8_t*, Context*, uint8_t);
Status ebi_6_parked_snapshot_0(Binary*, Context*);
Status ebi_6_parked_probe_0(uint8_t*, Context*);
}

namespace {
constexpr Status success = 0, badarith = 1, match = 3, systemLimit = 12,
                 waiting = EBI_RESUME_WAITING;
constexpr uint16_t sentinel = 0xa55a;
constexpr uint8_t marker = 0xa5;
constexpr uint64_t ample = 1 << 20;

void check(bool ok, std::source_location loc = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "receive check failed in %s at line %u\n", loc.function_name(),
                     loc.line());
        std::exit(1);
    }
}

// Observation only. The saved address must be outside both workers' native
// stacks, and must never be dereferenced by the driver.
bool onCurrentStack(uint64_t address) {
    pthread_attr_t attr;
    check(!pthread_getattr_np(pthread_self(), &attr));
    void* base{};
    size_t length{};
    check(!pthread_attr_getstack(&attr, &base, &length));
    check(!pthread_attr_destroy(&attr));
    auto start = reinterpret_cast<uintptr_t>(base);
    return address >= start && address - start < length;
}

struct Trial {
    const char* name;
    Context* ctx{};
    unsigned migrations{};
    std::thread::id lastWorker{std::this_thread::get_id()};

    Trial(const char* what, uint64_t mode, uint64_t stackQuota, uint64_t heapQuota = 0,
          uint64_t nativeLimit = ample)
        : name(what) {
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, heapQuota, ample) == EBI_RT_OK);
        ebi_rt_stack_config config{stackQuota, mode, nativeLimit, ample, 0};
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    }
    Trial(const Trial&) = delete;
    Trial& operator=(const Trial&) = delete;

    ebi_rt_stack_stats stack() const {
        ebi_rt_stack_stats s{};
        check(ebi_rt_v1_stack_stats(&s, ctx) == EBI_RT_OK);
        check(!s.native_bytes && !s.sync_depth && !s.native_reserved && !s.work_reserved);
        check(s.native_pushes == s.native_pops && s.sync_entries == s.sync_leaves);
        check(s.peak_bytes <= s.quota);
        return s;
    }

    ebi_rt_mailbox_stats mail() const {
        ebi_rt_mailbox_stats m{};
        check(ebi_rt_v1_mailbox_stats(&m, ctx) == EBI_RT_OK);
        return m;
    }

    ebi_rt_stats resources() const {
        ebi_rt_stats r{};
        check(ebi_rt_v1_stats(&r, ctx) == EBI_RT_OK);
        return r;
    }

    void send(const char* tag) const { check(ebi_rt_v1_send_atom(ctx, tag) == EBI_RT_OK); }

    uint64_t parked(uint64_t bytes, uint64_t stage = 1) const {
        auto m = mail();
        check(m.pending == 1 && m.saved_bytes && m.suspensions == stage && m.resumes == stage - 1);
        auto s = stack();
        check(s.frames == 1 && s.used_bytes == bytes && s.process_bytes == bytes);
        check(s.process_pushes == s.process_pops + 1 && s.last_process_address);
        check(!onCurrentStack(s.last_process_address));
        return s.last_process_address;
    }

    Status resumeHere(void* out) {
        auto current = std::this_thread::get_id();
        check(lastWorker != current);
        check(!onCurrentStack(stack().last_process_address));
        lastWorker = current;
        ++migrations;
        return ebi_rt_v1_resume(out, ctx);
    }

    Status migrate(void* out) {
        Status status{-1};
        std::thread worker([&] { status = resumeHere(out); });
        worker.join();
        return status;
    }

    ~Trial() {
        auto m = mail();
        auto s = stack();
        auto r = resources();
        check(!m.pending && !m.saved_bytes && m.suspensions == m.resumes + m.cancellations);
        check(!s.frames && !s.used_bytes && !s.process_bytes && s.process_pushes == s.process_pops);
        check(s.process_allocations == s.process_releases);
        check(!r.live_handles && !r.charged_bytes && !r.active_bytes && !r.active_blocks);
        check(r.allocations == r.releases);
        std::cout << name << ' ' << s.mode << ' ' << migrations << ' ' << m.sends << ' '
                  << m.receives << ' ' << m.timeouts << ' ' << m.suspensions << ' ' << m.resumes
                  << ' ' << m.cancellations << ' ' << m.queued << ' ' << m.exit_discards << ' '
                  << s.peak_bytes << ' ' << s.process_pushes << ' ' << s.process_pops << ' '
                  << s.native_pushes << ' ' << s.native_pops << ' ' << s.limit_failures << ' '
                  << s.exit_reclaims << ' ' << r.allocations << ' ' << r.releases << ' '
                  << r.explicit_frees << ' ' << r.implicit_drops << ' ' << r.exit_reclaims << ' '
                  << r.copied_bytes << ' ' << r.snapshots << ' ' << s.quota << ' ' << s.process_peak
                  << ' ' << s.native_peak << ' ' << s.process_allocations << ' '
                  << s.process_releases << ' ' << s.sync_entries << ' ' << s.sync_leaves << ' '
                  << s.sync_fallbacks << ' ' << s.last_fallback << ' ' << s.native_limit << ' '
                  << s.work_budget << '\n';
        ebi_rt_v1_context_destroy(ctx);
    }
};

void migrate(uint64_t mode) {
    Trial t("migrate", mode, 2);
    uint16_t original = sentinel, next = sentinel;
    check(ebi_6_parked_wait_2(&original, t.ctx, 240, 241) == waiting && original == sentinel);
    auto slot = t.parked(2);
    check(t.stack().process_pushes == 1 && !t.stack().native_pushes);
    // A pending continuation exclusively owns the process. An ordinary
    // entry cannot take over, even if it needs no stack space itself.
    uint8_t probe = marker;
    check(ebi_6_parked_probe_0(&probe, t.ctx) == EBI_RESUME_NOT_OWNER && probe == marker);
    check(ebi_6_parked_wait_2(&next, t.ctx, 1, 2) == EBI_RESUME_NOT_OWNER && next == sentinel);
    check(ebi_rt_v1_resume(nullptr, t.ctx) == EBI_RESUME_BADARG);
    t.send("ignored");
    check(ebi_rt_v1_resume(&next, t.ctx) == waiting && next == sentinel);
    check(t.parked(2) == slot && t.mail().queued == 1);
    std::thread sender([&] {
        t.send("ready");
        check(ebi_6_parked_wait_2(&next, t.ctx, 1, 2) == EBI_RESUME_NOT_OWNER && next == sentinel);
    });
    sender.join();
    check(t.parked(2) == slot && t.mail().queued == 2);
    check(t.migrate(&next) == success && next == 481 && original == sentinel);
    check(t.mail().queued == 1 && t.mail().receives == 1 && t.mail().resumes == 1);
    check(t.stack().process_pushes == 1 && t.stack().process_pops == 1);
    check(ebi_rt_v1_resume(&next, t.ctx) == EBI_RESUME_BADARG && next == 481);
    check(ebi_6_parked_probe_0(&probe, t.ctx) == success && probe == 7);
}

void immediate(uint64_t mode) {
    Trial t("immediate", mode, 2);
    uint16_t out = sentinel;
    t.send("ignored");
    t.send("cancel");
    t.send("ready");
    // The oldest matching message wins even when its clause is second.
    check(ebi_6_parked_wait_2(&out, t.ctx, 3, 4) == success && out == 0);
    check(ebi_6_parked_poll_2(&out, t.ctx, 255, 255) == success && out == 510);
    check(ebi_6_parked_poll_2(&out, t.ctx, 3, 4) == success && out == 1);
    auto m = t.mail();
    check(!m.suspensions && !m.resumes && m.receives == 2 && m.timeouts == 1 && m.queued == 1);
    check(t.stack().process_pushes == 3 && !t.stack().native_pushes);
}

void timer(uint64_t mode) {
    Trial t("timer", mode, 2);
    uint16_t original = sentinel, out = sentinel;
    check(ebi_6_parked_timed_2(&original, t.ctx, 2, 5) == waiting && original == sentinel);
    t.parked(2);
    // A matching message arriving after the deadline belongs to the next wait.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    t.send("ready");
    check(t.migrate(&out) == success && out == 7 && original == sentinel);
    check(t.mail().timeouts == 1 && t.mail().queued == 1);
    check(ebi_6_parked_wait_2(&out, t.ctx, 11, 22) == success && out == 33);
    check(t.mail().receives == 1 && !t.mail().queued);
}

void nested(uint64_t mode) {
    Trial t("nested", mode, 2);
    uint16_t initial = sentinel, middle = sentinel, result = sentinel;
    check(ebi_6_parked_nested_2(&initial, t.ctx, 0xf1, 2) == waiting && initial == sentinel);
    auto slot = t.parked(2);
    t.send("step");
    check(t.migrate(&middle) == waiting && middle == sentinel);
    check(t.parked(2, 2) == slot && t.stack().process_pushes == 1 && !t.stack().process_pops);
    t.send("finish");
    check(t.resumeHere(&result) == success && result == 0xf102);
    check(initial == sentinel && middle == sentinel);
    check(t.mail().resumes == 2 && t.mail().receives == 2);
    check(t.stack().process_pushes == 1 && t.stack().process_pops == 1);
}

void around(uint64_t mode, bool baseline) {
    Trial t(baseline ? "baseline" : "around", mode, 4, 0, baseline ? 0 : ample);
    uint16_t initial = sentinel, result = sentinel;
    check(ebi_6_parked_around_2(&initial, t.ctx, 199, 251) == waiting && initial == sentinel);
    t.parked(2);
    bool native = !baseline && mode == EBI_RT_MODE_NONPREEMPTIVE;
    auto first = t.stack();
    check(first.peak_bytes == 4 && first.process_pushes == (native ? 1u : 2u));
    check(first.native_pushes == (native ? 1u : 0u));
    if (native)
        check(onCurrentStack(first.last_native_address));
    t.send("ready");
    check(t.migrate(&result) == success && result == 900 && initial == sentinel);
    auto last = t.stack();
    check(last.process_pushes == (native ? 1u : 3u) && last.native_pushes == (native ? 2u : 0u));
    check(last.sync_entries == (native ? 2u : 0u) && last.peak_bytes == 4);
    check(last.process_peak == (native ? 2u : 4u) && last.native_peak == (native ? 2u : 0u));
    check(last.sync_fallbacks == (native ? 0u : 2u));
    check(last.last_fallback == (native                           ? EBI_RT_FALLBACK_NONE
                                 : mode == EBI_RT_MODE_PREEMPTIVE ? EBI_RT_FALLBACK_PREEMPTIVE
                                                                  : EBI_RT_FALLBACK_LIMIT));
}

void fault(uint64_t mode) {
    Trial t("fault", mode, 2);
    uint8_t first = marker, out = marker;
    check(ebi_6_parked_fault_2(&first, t.ctx, 19, 0) == waiting && first == marker);
    t.parked(2);
    t.send("ready");
    check(t.migrate(&out) == badarith && first == marker && out == marker);
    check(t.stack().process_pops == 1 && t.mail().resumes == 1);
}

void owner(uint64_t mode, const char* name, const char* atom, bool explicitFree, bool throws) {
    Trial t(name, mode, 2, 3);
    uint16_t first = sentinel, result = sentinel;
    check(ebi_6_parked_owned_2(&first, t.ctx, 31, 0) == waiting && first == sentinel);
    auto slot = t.parked(2);
    auto live = t.resources();
    check(live.live_handles == 1 && live.charged_bytes == 3 && live.allocations == 1);
    check(ebi_rt_v1_resume(&result, t.ctx) == waiting && result == sentinel);
    check(t.parked(2) == slot && t.resources().allocations == 1);
    t.send(atom);
    check(t.migrate(&result) == (throws ? badarith : success));
    check(first == sentinel && result == (throws ? sentinel : explicitFree ? 31 : 0));
    auto released = t.resources();
    check(released.allocations == 1 && released.releases == 1 && !released.exit_reclaims);
    check(released.explicit_frees == explicitFree && released.implicit_drops == !explicitFree);
    check(t.stack().process_pushes == 1 && t.stack().process_pops == 1);
}

void exitOwner(uint64_t mode) {
    Trial t("exit", mode, 2, 3);
    uint16_t first = sentinel, next = sentinel;
    check(ebi_6_parked_owned_2(&first, t.ctx, 10, 12) == waiting && first == sentinel);
    t.parked(2);
    t.send("ready");
    std::thread retire([&] { check(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_OK); });
    retire.join();
    check(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_OK);
    check(ebi_rt_v1_resume(&next, t.ctx) == EBI_RESUME_CLOSED && next == sentinel);
    check(ebi_6_parked_wait_2(&next, t.ctx, 1, 2) == EBI_RESUME_CLOSED && next == sentinel);
    check(ebi_rt_v1_send_atom(t.ctx, "ready") == EBI_RT_CLOSED && first == sentinel);
    auto m = t.mail();
    check(m.cancellations == 1 && m.exit_discards == 1 && !m.receives && !m.resumes);
    check(t.stack().exit_reclaims == 1 && t.stack().process_pops == 1);
    auto r = t.resources();
    check(r.allocations == 1 && r.exit_reclaims == 1 && !r.implicit_drops && !r.explicit_frees);
}

void quotas(uint64_t mode) {
    {
        // Refusing the owner allocation fails the {ok, H} match before
        // either the point reservation or the selective receive can run.
        Trial t("short_owner", mode, 2, 2);
        t.send("ready");
        uint16_t out = sentinel;
        check(ebi_6_parked_owned_2(&out, t.ctx, 9, 10) == match && out == sentinel);
        check(!t.resources().allocations && !t.stack().process_pushes);
        check(t.mail().queued == 1 && !t.mail().suspensions);
    }
    {
        Trial t("short", mode, 1, 3);
        t.send("ready");
        uint16_t out = sentinel;
        check(ebi_6_parked_owned_2(&out, t.ctx, 9, 10) == systemLimit && out == sentinel);
        auto s = t.stack();
        check(s.limit_failures == 1 && !s.process_pushes && !s.peak_bytes);
        check(!t.mail().suspensions && t.mail().queued == 1 && !t.mail().receives);
        check(t.resources().allocations == 1 && t.resources().implicit_drops == 1);
    }
    {
        Trial t("short_inner", mode, 3);
        uint16_t out = sentinel;
        check(ebi_6_parked_around_2(&out, t.ctx, 1, 2) == systemLimit && out == sentinel);
        auto s = t.stack();
        check(s.limit_failures == 1 && s.process_pushes == 1 && s.process_pops == 1);
        check(s.peak_bytes == 2 && !t.mail().suspensions);
    }
    {
        // The outer slot fits. Only the resumed synchronous child exceeds
        // the shared quota, so failure must unwind the parked caller too.
        Trial t("short_resume", mode, 3);
        uint16_t first = sentinel, out = sentinel;
        check(ebi_6_parked_late_2(&first, t.ctx, 1, 2) == waiting && first == sentinel);
        t.parked(2);
        t.send("ready");
        check(t.migrate(&out) == systemLimit && first == sentinel && out == sentinel);
        auto s = t.stack();
        check(s.limit_failures == 1 && s.process_pushes == 1 && s.process_pops == 1);
        check(s.peak_bytes == 2 && t.mail().resumes == 1);
        check(ebi_rt_v1_resume(&out, t.ctx) == EBI_RESUME_BADARG && out == sentinel);
    }
    {
        // Tail transfer has already consumed the caller slot. The resumed
        // callee can use the same two bytes of logical stack allowance.
        Trial t("tail", mode, 2);
        uint16_t first = sentinel, out = sentinel;
        check(ebi_6_parked_tail_2(&first, t.ctx, 13, 23) == waiting && first == sentinel);
        t.parked(2);
        t.send("ready");
        check(t.migrate(&out) == success && first == sentinel && out == 36);
        auto s = t.stack();
        check(s.peak_bytes == 2 && !s.limit_failures && s.process_pushes + s.native_pushes == 2);
        check(s.native_pushes == (mode == EBI_RT_MODE_NONPREEMPTIVE));
    }
}

void payloads(uint64_t mode) {
    {
        Trial t("vector", mode, 4);
        uint8_t initial = marker, result = marker;
        check(ebi_6_parked_vector_1(&initial, t.ctx, 221) == waiting && initial == marker);
        t.parked(4);
        t.send("ready");
        check(t.migrate(&result) == success && result == 221 && initial == marker);
        check(t.stack().process_pushes == 1 && t.stack().process_pops == 1);
    }
    Binary copy{};
    {
        Trial t("snapshot", mode, 4);
        Binary initial{&marker, 1};
        check(ebi_6_parked_snapshot_0(&initial, t.ctx) == waiting);
        check(initial.data == &marker && initial.size == 1);
        t.parked(4);
        check(t.resources().copied_bytes == 2 && !t.resources().snapshots);
        t.send("ready");
        check(t.migrate(&copy) == success && copy.data && copy.size == 4);
        check(initial.data == &marker && initial.size == 1);
        check(t.resources().copied_bytes == 6 && t.resources().snapshots == 1);
        check(t.stack().process_pushes == 1 && t.stack().process_pops == 1);
    }
    const std::array<uint8_t, 4> wanted{0, 7, 9, 0};
    check(std::equal(wanted.begin(), wanted.end(), copy.data));
    ebi_rt_v1_release_binary(&copy);
}
} // namespace

int main() {
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        migrate(mode);
        immediate(mode);
        timer(mode);
        nested(mode);
        around(mode, true);
        around(mode, false);
        fault(mode);
        owner(mode, "free", "ready", true, false);
        owner(mode, "drop", "cancel", false, false);
        owner(mode, "throw", "crash", false, true);
        exitOwner(mode);
        quotas(mode);
        payloads(mode);
    }
}
