// Exercise the AOT object through its published ABI, including fresh
// result destinations after delivery from another thread.
#include "../llvm_frames.hpp"
#include "ebi_mailbox.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <source_location>
#include <thread>

using Context = ebi_rt_context;
using Status = int32_t;
using Byte = uint8_t;
using Word = uint16_t;

extern "C" {
Status ebi_9_protected_test_3(Word*, Context*, Byte, Byte, Byte);
Status ebi_9_protected_access_1(Byte*, Context*, Byte);
Status ebi_9_protected_fail_1(Byte*, Context*, Byte);
Status ebi_9_protected_during_2(Word*, Context*, Byte, Byte);
Status ebi_9_protected_holds_2(Word*, Context*, Byte, Byte);
Status ebi_9_protected_release_0(uint32_t*, Context*);
Status ebi_9_protected_pending_2(Byte*, Context*, Byte, Byte);
Status ebi_9_protected_nested_2(Byte*, Context*, Byte, Byte);
Status ebi_9_protected_stages_2(Byte*, Context*, Byte, Byte);
Status ebi_9_protected_chain_2(Byte*, Context*, Byte, Byte);
}

#ifdef EBI_AFTER_AUDIT
// A second link observes every attempted cleanup, including idempotent
// drops which would otherwise be invisible in the runtime's release count.
// All calls still run against the actual library. Each sender joins
// before the owner resumes the process or reads the counters.
static struct {
    uint64_t frees, drops, pops;
    bool capture;
    std::array<Byte, 2> contents;
} audit;

extern "C" {
Status __real_ebi_rt_v1_free(Context*, ebi_rt_handle);
Status __real_ebi_rt_v1_drop(Context*, ebi_rt_handle);
Status __real_ebi_rt_v1_stack_pop(Context*, void*);
Status __wrap_ebi_rt_v1_free(Context* ctx, ebi_rt_handle handle) {
    ++audit.frees;
    return __real_ebi_rt_v1_free(ctx, handle);
}
Status __wrap_ebi_rt_v1_drop(Context* ctx, ebi_rt_handle handle) {
    ++audit.drops;
    return __real_ebi_rt_v1_drop(ctx, handle);
}
Status __wrap_ebi_rt_v1_stack_pop(Context* ctx, void* slot) {
    ++audit.pops;
    if (audit.capture)
        std::memcpy(audit.contents.data(), slot, audit.contents.size());
    return __real_ebi_rt_v1_stack_pop(ctx, slot);
}
}
#endif

namespace {
constexpr Status ok = 0, badarith = 1, noMatch = 3, systemLimit = 12, waiting = EBI_RESUME_WAITING;
constexpr Word initial = 0xaaaa;
constexpr Byte marker = 0xd5;
constexpr uint64_t budget = 1 << 20;
const char* current{};

void check(bool valid, std::source_location loc = std::source_location::current()) {
    if (!valid) {
        std::fprintf(stderr, "after check failed in %s at %s line %u\n", current,
                     loc.function_name(), loc.line());
        std::abort();
    }
}

struct Trial {
    Context* ctx{};
    Trial(const char* name, uint64_t mode, uint64_t stackQuota = 2, uint64_t memoryQuota = 8) {
        current = name;
#ifdef EBI_AFTER_AUDIT
        audit = {};
#endif
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, memoryQuota, budget) == EBI_RT_OK);
        configure(mode, stackQuota);
    }
    Trial(const Trial&) = delete;
    Trial& operator=(const Trial&) = delete;

    void configure(uint64_t mode, uint64_t quota) const {
        ebi_rt_stack_config config{quota, mode, budget, budget, 0};
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    }

    ebi_rt_mailbox_stats mail() const {
        ebi_rt_mailbox_stats m{};
        check(ebi_rt_v1_mailbox_stats(&m, ctx) == EBI_RT_OK);
        check(!m.saved_bytes && m.suspensions == m.resumes + m.pending + m.cancellations);
        return m;
    }

    ebi_rt_stats heap() const {
        ebi_rt_stats r{};
        check(ebi_rt_v1_stats(&r, ctx) == EBI_RT_OK);
        check(r.allocations == r.releases + r.live_handles);
        return r;
    }

    ebi_rt_stack_stats stack() const {
        ebi_rt_stack_stats s{};
        check(ebi_rt_v1_stack_stats(&s, ctx) == EBI_RT_OK);
        check(!s.native_bytes && !s.sync_depth && s.sync_entries == s.sync_leaves);
        check(s.process_pushes == s.process_pops + s.frames && s.native_pushes == s.native_pops);
        return s;
    }

    void send(const char* atom) const { check(ebi_rt_v1_send_atom(ctx, atom) == EBI_RT_OK); }

    template <typename T>
    Status deliver(const char* atom, T* out) const {
        const auto before = mail();
        const auto resident = parkedFrames(ctx, 1);
        const T untouched = *out;
        std::thread sender([&] {
            send(atom);
            check(ebi_rt_v1_resume(out, ctx) == EBI_RESUME_NOT_OWNER);
        });
        sender.join();
        const auto queued = mail();
        check(sameFrameStats(resident, frameStats(ctx)));
        check(*out == untouched && queued.pending && queued.queued == before.queued + 1 &&
              queued.saved_bytes == before.saved_bytes && queued.resumes == before.resumes);
        return ebi_rt_v1_resume(out, ctx);
    }

    void parked(uint64_t frames, uint64_t bytes, uint64_t allocated = 1, uint64_t freed = 0) const {
        const auto m = mail();
        const auto s = stack();
        const auto r = heap();
        check(m.pending == 1 && !m.saved_bytes && m.resumes + 1 == m.suspensions);
        check(parkedFrames(ctx, 1).pushes == 1);
        check(s.frames == frames && s.process_bytes == 2 * frames && !s.native_pushes);
        check(r.allocations == allocated && r.explicit_frees == freed && !r.implicit_drops);
        check(r.charged_bytes == bytes && r.active_bytes == bytes && r.releases == freed);
        check(r.live_handles == allocated - freed);
    }

    ~Trial() {
        const auto m = mail();
        const auto s = stack();
        const auto r = heap();
        const auto f = releasedFrames(ctx, m.cancellations);
        check(!m.pending && !m.saved_bytes && !m.queued && m.sends == m.receives);
        check(!s.frames && !s.used_bytes && s.process_allocations == s.process_releases);
        check(!r.live_handles && !r.active_bytes && !r.active_blocks && !r.charged_bytes);
        check(r.allocations == r.releases &&
              r.releases == r.explicit_frees + r.implicit_drops + r.exit_reclaims);
#ifdef EBI_AFTER_AUDIT
        check(audit.frees == r.explicit_frees && audit.drops == r.implicit_drops);
        check(audit.pops + s.exit_reclaims == s.process_pops + s.native_pops);
#endif
        std::cout << current << ' ' << s.mode << ' ' << m.receives << ' ' << m.suspensions << ' '
                  << m.resumes << ' ' << m.cancellations << ' ' << s.peak_bytes << ' '
                  << s.process_pushes << ' ' << s.native_pushes << ' ' << s.limit_failures << ' '
                  << s.exit_reclaims << ' ' << r.allocations << ' ' << r.explicit_frees << ' '
                  << r.implicit_drops << ' ' << r.exit_reclaims << ' ' << f.peak_bytes << ' '
                  << f.pushes << ' ' << f.pops << ' ' << f.exit_reclaims << '\n';
        ebi_rt_v1_context_destroy(ctx);
    }
};

void caller(uint64_t mode) {
    Trial t("caller", mode, 4);
    void* outer{};
    check(ebi_rt_v1_stack_push(&outer, t.ctx, 2, 1, nullptr) == EBI_RT_OK);
    std::memcpy(outer, "xy", 2);
    Word value = initial;
#ifdef EBI_AFTER_AUDIT
    audit.capture = true;
#endif
    // make/3 wrote both fields, but its after expression failed. Only the
    // unpublished slot may be rolled back. The previous frame stays live.
    check(ebi_9_protected_test_3(&value, t.ctx, 209, 97, 0) == badarith && value == initial);
#ifdef EBI_AFTER_AUDIT
    check(audit.pops == 1 && audit.contents[0] == 209 && audit.contents[1] == 97);
    audit.capture = false;
#endif
    check(t.stack().used_bytes == 2 && t.stack().frames == 1);
    check(!std::memcmp(outer, "xy", 2));
    check(ebi_9_protected_test_3(&value, t.ctx, 111, 199, 1) == ok && value == 310);
    t.configure(mode, 3);
    check(ebi_9_protected_test_3(&value, t.ctx, 1, 2, 0) == systemLimit && value == 310);
    auto s = t.stack();
    check(s.frames == 1 && s.peak_bytes == 4 && s.limit_failures == 1);
    check(s.native_pushes == (mode == EBI_RT_MODE_NONPREEMPTIVE ? 2u : 0u));
    check(s.process_pushes + s.native_pushes == 3 && !std::memcmp(outer, "xy", 2));
    check(ebi_rt_v1_stack_pop(t.ctx, outer) == EBI_RT_OK);
}

void synchronous(uint64_t mode, uint32_t atom) {
    {
        Trial t("access", mode);
        uint32_t result = UINT32_MAX;
        check(ebi_9_protected_release_0(&result, t.ctx) == ok && result == atom);
        Byte n = marker;
        check(ebi_9_protected_access_1(&n, t.ctx, 0) == badarith && n == marker);
        check(t.heap().explicit_frees == 2);
        check(ebi_9_protected_access_1(&n, t.ctx, 2) == ok && n == 2);
        check(ebi_9_protected_access_1(&n, t.ctx, 0) == badarith && n == 2);
        check(t.heap().allocations == 4 && t.heap().explicit_frees == 4);
    }
    {
        Trial t("override", mode);
        Byte n = marker;
        check(ebi_9_protected_fail_1(&n, t.ctx, 0) == noMatch && n == marker);
        check(ebi_9_protected_fail_1(&n, t.ctx, 2) == noMatch && n == marker);
        check(ebi_9_protected_fail_1(&n, t.ctx, 1) == ok && n == 5);
        check(ebi_9_protected_nested_2(&n, t.ctx, 0, 1) == badarith && n == 5);
        check(ebi_9_protected_nested_2(&n, t.ctx, 0, 2) == noMatch && n == 5);
        check(ebi_9_protected_nested_2(&n, t.ctx, 8, 0) == noMatch && n == 5);
        check(ebi_9_protected_nested_2(&n, t.ctx, 8, 1) == ok && n == 15);
        check(t.heap().allocations == 4 && t.heap().explicit_frees == 4);
    }
    {
        Trial t("short_stack", mode, 1);
        Word n = initial;
        check(ebi_9_protected_during_2(&n, t.ctx, 1, 2) == systemLimit && n == initial);
        check(t.heap().implicit_drops == 1 && !t.heap().explicit_frees);
        check(!t.mail().suspensions && t.stack().limit_failures == 1);
    }
    {
        Trial t("short_heap", mode, 2, 0);
        uint32_t n = UINT32_MAX;
        check(ebi_9_protected_release_0(&n, t.ctx) == noMatch && n == UINT32_MAX);
        check(!t.heap().allocations && !t.mail().suspensions);
    }
}

using WordEntry = Status (*)(Word*, Context*, Byte, Byte);

void oneWait(uint64_t mode, const char* name, WordEntry entry, Byte y, const char* atom,
             Status expected, Word value, bool immediate = false) {
    Trial t(name, mode);
    const unsigned frames = entry == ebi_9_protected_during_2;
    Word destination = initial;
    if (immediate) {
        t.send(atom);
        check(entry(&destination, t.ctx, 241, y) == expected && !t.mail().suspensions);
    } else {
        Word original = initial;
        check(entry(&original, t.ctx, 241, y) == waiting && original == initial);
        t.parked(frames, 8);
        check(ebi_rt_v1_resume(&destination, t.ctx) == waiting && destination == initial);
        t.parked(frames, 8);
        check(t.deliver(atom, &destination) == expected && original == initial);
        check(t.mail().suspensions == 1 && t.mail().resumes == 1);
    }
    check(destination == value && t.mail().receives == 1 && t.heap().explicit_frees == 1);
    check(t.heap().allocations == 1 && t.stack().process_pushes == frames);
    check(ebi_rt_v1_resume(&destination, t.ctx) == EBI_RESUME_BADARG && destination == value);
}

void pending(uint64_t mode, const char* name, Byte denominator, const char* message,
             Status expected, Byte value) {
    Trial t(name, mode);
    Byte original = marker, destination = marker;
    check(ebi_9_protected_pending_2(&original, t.ctx, 84, denominator) == waiting);
    t.parked(0, 8);
    check(t.deliver(message, &destination) == expected);
    check(original == marker && destination == value);
    check(t.heap().explicit_frees == 1 && t.mail().receives == 1 && t.mail().resumes == 1);
}

void twoWaits(uint64_t mode, const char* name, bool nested, Byte y, bool cancel = false) {
    Trial t(name, mode);
    Byte original = marker, middle = marker, destination = marker;
    auto entry = nested ? ebi_9_protected_chain_2 : ebi_9_protected_stages_2;
    check(entry(&original, t.ctx, 84, y) == waiting);
    t.parked(!nested, 8, nested ? 2 : 1);
    const auto frame = frameStats(t.ctx);
    check(t.deliver(nested ? "inner" : "body", &middle) == waiting);
    check(sameFrameStats(frame, frameStats(t.ctx)));
    check(original == marker && middle == marker);
    // The outer after cannot run until the inner after has finished.
    if (nested)
        t.parked(0, 3, 2, 1);
    else
        t.parked(1, 8);
    check(t.mail().resumes == 1 && t.mail().suspensions == 2);
    if (cancel) {
        check(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_OK);
        check(ebi_rt_v1_resume(&destination, t.ctx) == EBI_RESUME_CLOSED && destination == marker);
        check(t.mail().cancellations == 1 && t.heap().exit_reclaims == 1);
        check(t.stack().exit_reclaims == static_cast<unsigned>(!nested));
    } else {
        check(t.deliver(nested ? "outer" : "cleanup", &destination) == (y ? ok : badarith));
        check(destination == (y ? 84 / y : marker));
        check(t.heap().explicit_frees == (nested ? 2u : 1u) && t.mail().resumes == 2);
    }
    check(original == marker && middle == marker && t.stack().process_pushes == uint64_t(!nested));
}

void delivery(uint64_t mode) {
    oneWait(mode, "during", ebi_9_protected_during_2, 245, "ready", ok, 486);
    oneWait(mode, "during_error", ebi_9_protected_during_2, 0, "fault", badarith, initial);
    oneWait(mode, "during_other", ebi_9_protected_during_2, 2, "end_now", ok, 7);
    oneWait(mode, "holds", ebi_9_protected_holds_2, 244, "ready", ok, 485);
    oneWait(mode, "immediate", ebi_9_protected_during_2, 240, "ready", ok, 481, true);
    oneWait(mode, "immediate_after", ebi_9_protected_holds_2, 240, "ready", ok, 481, true);
    pending(mode, "pending", 3, "ready", ok, 28);
    pending(mode, "pending_error", 0, "ready", badarith, marker);
    pending(mode, "pending_replace", 0, "replace", noMatch, marker);
    pending(mode, "pending_discard", 2, "replace", noMatch, marker);
    twoWaits(mode, "stages", false, 3);
    twoWaits(mode, "stages_error", false, 0);
    twoWaits(mode, "stages_kill", false, 3, true);
    twoWaits(mode, "chain", true, 3);
    twoWaits(mode, "chain_error", true, 0);
    twoWaits(mode, "chain_kill", true, 0, true);
}
} // namespace

int main(int argc, char** argv) {
    check(argc == 2);
    auto atom = static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10));
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        caller(mode);
        synchronous(mode, atom);
        delivery(mode);
    }
}
