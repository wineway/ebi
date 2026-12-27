#include "../llvm_frames.hpp"
#include "ebi_mailbox.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <thread>

using Context = ebi_rt_context;
using Status = int32_t;

extern "C" {
Status ebi_8_awaiting_outer_2(uint32_t*, Context*, uint8_t, uint8_t);
Status ebi_8_awaiting_pair_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_8_awaiting_scalar_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_8_awaiting_twice_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_8_awaiting_guarded_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_8_awaiting_route_2(uint8_t*, Context*, uint8_t, uint8_t);
Status ebi_8_awaiting_chain_2(uint32_t*, Context*, uint8_t, uint8_t);
Status ebi_8_awaiting_closing_2(uint16_t*, Context*, uint8_t, uint8_t);
}

namespace {
constexpr Status ok = 0, badarith = 1, mismatch = 3, waiting = EBI_RESUME_WAITING;
constexpr uint32_t word = 0xa55a5aa5;
constexpr uint16_t half = 0xa55a;

void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid) {
        std::fprintf(stderr, "await check failed in %s at line %u\n", where.function_name(),
                     where.line());
        std::exit(1);
    }
}

struct Trial {
    const char* name;
    Context* ctx{};
    uint64_t savedPeak{}, parkedPeak{};

    Trial(const char* label, uint64_t mode, uint64_t quota) : name(label) {
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 1024) == EBI_RT_OK);
        ebi_rt_stack_config config{quota, mode, 1 << 20, 1 << 20, 0};
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    }
    Trial(const Trial&) = delete;
    Trial& operator=(const Trial&) = delete;

    ebi_rt_mailbox_stats mail() const {
        ebi_rt_mailbox_stats m{};
        check(ebi_rt_v1_mailbox_stats(&m, ctx) == EBI_RT_OK);
        check(m.sends == m.receives + m.queued + m.exit_discards);
        check(!m.saved_bytes && m.suspensions == m.resumes + m.pending + m.cancellations);
        return m;
    }

    ebi_rt_stack_stats stack(uint64_t live, uint64_t pushes, uint64_t peak) const {
        ebi_rt_stack_stats s{};
        check(ebi_rt_v1_stack_stats(&s, ctx) == EBI_RT_OK);
        check(s.frames == live && s.process_bytes == live * 2 && s.used_bytes == live * 2);
        check(s.peak_bytes == peak && s.process_peak == peak && peak <= s.quota);
        check(s.process_pushes == pushes && s.process_pops + live == pushes);
        check(!s.native_pushes && !s.native_bytes && !s.sync_depth);
        return s;
    }

    void parked(uint64_t stage = 1, uint64_t depth = 2) {
        auto m = mail();
        check(m.pending && !m.saved_bytes && m.suspensions == stage && m.resumes == stage - 1);
        auto f = parkedFrames(ctx, depth);
        if (f.used_bytes > parkedPeak)
            parkedPeak = f.used_bytes;
        if (m.saved_bytes > savedPeak)
            savedPeak = m.saved_bytes;
    }

    void send(const char* atom) const { check(ebi_rt_v1_send_atom(ctx, atom) == EBI_RT_OK); }

    // A sender cannot run the waiting call chain. Each segment must use
    // the new result address even if it immediately parks again.
    template <class T>
    Status resume(const char* atom, T* out) {
        const auto before = mail();
        const auto frames = frameStats(ctx);
        const auto marker = *out;
        std::thread([&] {
            send(atom);
            check(ebi_rt_v1_resume(out, ctx) == EBI_RESUME_NOT_OWNER);
        }).join();
        const auto queued = mail();
        check(sameFrameStats(frames, frameStats(ctx)));
        check(*out == marker && queued.resumes == before.resumes &&
              queued.pending == before.pending && queued.queued == before.queued + 1);
        return ebi_rt_v1_resume(out, ctx);
    }

    ~Trial() {
        auto m = mail();
        check(!m.pending && !m.saved_bytes && !m.timeouts);
        const auto f = releasedFrames(ctx, m.cancellations ? 2 : 0);
        ebi_rt_stack_stats s{};
        check(ebi_rt_v1_stack_stats(&s, ctx) == EBI_RT_OK);
        check(!s.frames && !s.used_bytes && s.process_pushes == s.process_pops);
        check(s.process_allocations == s.process_releases && !s.native_pushes);
        std::cout << name << ' ' << s.mode << ' ' << s.quota << ' ' << s.peak_bytes << ' '
                  << s.process_pushes << ' ' << s.process_pops << ' ' << s.limit_failures << ' '
                  << s.exit_reclaims << ' ' << m.receives << ' ' << m.suspensions << ' '
                  << m.resumes << ' ' << m.cancellations << ' ' << savedPeak << ' ' << parkedPeak
                  << ' ' << f.peak_bytes << ' ' << f.pushes << ' ' << f.pops << ' '
                  << f.exit_reclaims << '\n';
        ebi_rt_v1_context_destroy(ctx);
    }
};

void callerSlot(uint64_t mode) {
    {
        Trial t("deferred", mode, 6);
        uint32_t first = word, next = word;
        check(ebi_8_awaiting_outer_2(&first, t.ctx, 0xa1, 0x36) == waiting && first == word);
        t.parked();
        // Outer and the caller's result slot survive. The helper's third
        // temporary must be gone before the tail callee even sees a message.
        t.stack(2, 3, 6);
        auto frames = frameStats(t.ctx);
        check(ebi_rt_v1_resume(&next, t.ctx) == waiting && next == word);
        check(sameFrameStats(frames, frameStats(t.ctx)));
        t.stack(2, 3, 6);
        check(t.resume("ready", &next) == ok && next == 0xa13636a1 && first == word);
        t.stack(0, 3, 6);
        check(t.mail().receives == 1 && t.mail().resumes == 1);
    }
    {
        Trial t("immediate", mode, 6);
        t.send("swap");
        uint32_t out = word;
        check(ebi_8_awaiting_outer_2(&out, t.ctx, 0xa1, 0x36) == ok && out == 0xa136a136);
        t.stack(0, 3, 6);
        check(!t.mail().suspensions && t.mail().receives == 1);
    }
    {
        Trial t("pair", mode, 2);
        uint16_t first = half, next = half;
        check(ebi_8_awaiting_pair_2(&first, t.ctx, 17, 231) == waiting && first == half);
        t.parked();
        t.stack(1, 1, 2);
        check(t.resume("swap", &next) == ok && next == 0xe711 && first == half);
        t.stack(0, 1, 2);
    }
}

void unwind(uint64_t mode) {
    for (uint64_t quota : {3, 5}) {
        Trial t(quota == 3 ? "short_slot" : "short_helper", mode, quota);
        uint32_t out = word;
        t.send("ready");
        check(ebi_8_awaiting_outer_2(&out, t.ctx, 1, 2) == EBI_RESUME_SYSTEM_LIMIT && out == word);
        check(t.stack(0, quota / 2, quota - 1).limit_failures == 1);
        check(!t.mail().suspensions && !t.mail().receives && t.mail().queued == 1);
    }
    Trial t("exit", mode, 6);
    uint32_t first = word, next = word;
    check(ebi_8_awaiting_outer_2(&first, t.ctx, 9, 10) == waiting);
    t.parked();
    t.stack(2, 3, 6);
    t.send("ready");
    auto frames = frameStats(t.ctx);
    std::thread([&] { check(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_NOT_OWNER); }).join();
    check(sameFrameStats(frames, frameStats(t.ctx)));
    t.parked();
    t.stack(2, 3, 6);
    check(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_OK);
    check(ebi_rt_v1_resume(&next, t.ctx) == EBI_RESUME_CLOSED && next == word && first == word);
    check(t.stack(0, 3, 6).exit_reclaims == 2);
    check(t.mail().cancellations == 1 && t.mail().exit_discards == 1 && !t.mail().resumes);
}

void scalars(uint64_t mode) {
    {
        Trial t("nested", mode, 0);
        uint16_t first = half, middle = half, last = half;
        check(ebi_8_awaiting_scalar_2(&first, t.ctx, 81, 9) == waiting);
        t.parked(1, 3);
        auto frames = frameStats(t.ctx);
        check(t.resume("step", &middle) == waiting && middle == half);
        t.parked(2, 3);
        check(sameFrameStats(frames, frameStats(t.ctx)));
        check(t.resume("finish", &last) == ok && last == 18 * 128 + 81);
        check(first == half && middle == half && t.mail().receives == 2);
    }
    {
        Trial t("twice", mode, 0);
        uint16_t first = half, second = half, third = half, last = half;
        check(ebi_8_awaiting_twice_2(&first, t.ctx, 4, 44) == waiting);
        t.parked();
        check(t.resume("take", &second) == waiting && second == half);
        t.parked(2);
        auto frames = frameStats(t.ctx);
        check(frames.pushes == 3 && frames.pops == 1);
        check(t.resume("step", &third) == waiting && third == half);
        t.parked(3);
        check(sameFrameStats(frames, frameStats(t.ctx)));
        check(t.resume("finish", &last) == ok && last == 0x040b);
        check(first == half && second == half && third == half);
        check(t.mail().resumes == 3 && t.mail().receives == 3);
    }
    {
        Trial t("throw", mode, 0);
        uint16_t first = half, next = half;
        check(ebi_8_awaiting_scalar_2(&first, t.ctx, 37, 0) == waiting);
        t.parked(1, 3);
        check(t.resume("divide", &next) == badarith && first == half && next == half);
        check(ebi_rt_v1_resume(&next, t.ctx) == EBI_RESUME_BADARG && next == half);
    }
    for (uint8_t x : {0, 13}) {
        Trial t(x ? "public" : "private", mode, 0);
        uint8_t first = 0xa5, next = 0xa5;
        check(ebi_8_awaiting_route_2(&first, t.ctx, x, 44) == waiting && first == 0xa5);
        t.parked(1, 1);
        check(t.resume("take", &next) == ok && next == (x ? x : 44) && first == 0xa5);
    }
}

void protectedCall(uint64_t mode) {
    for (uint8_t y : {0, 6}) {
        Trial t(y ? "normal" : "catch", mode, 4);
        uint16_t first = half, next = half;
        check(ebi_8_awaiting_guarded_2(&first, t.ctx, 48, y) == waiting && first == half);
        t.parked(1, 3);
        t.stack(2, 2, 4);
        check(t.resume("divide", &next) == ok && first == half && next == (y ? 68 : 0x3000));
        check(!t.stack(0, y ? 2 : 3, 4).limit_failures);
    }
    // A successful after preserves the original body result or match
    // failure, while division by zero in the child supersedes that failure.
    for (Status expected : {ok, mismatch, badarith}) {
        Trial t(expected == ok ? "after" : expected == mismatch ? "preserve" : "override", mode, 2);
        uint16_t first = half, next = half;
        check(ebi_8_awaiting_closing_2(&first, t.ctx, 17, expected == ok) == waiting);
        t.parked();
        t.stack(1, 1, 2);
        check(t.resume(expected == badarith ? "divide" : "take", &next) == expected);
        check(first == half && next == (expected == ok ? 0x1101 : half));
        t.stack(0, 1, 2);
    }
}

void resumedSlots(uint64_t mode) {
    for (uint64_t quota : {3, 4}) {
        Trial t(quota == 4 ? "chain" : "short_resume", mode, quota);
        uint32_t first = word, second = word, last = word;
        check(ebi_8_awaiting_chain_2(&first, t.ctx, 9, 16) == waiting && first == word);
        t.parked();
        t.stack(0, 0, 0);
        auto status = t.resume("take", &second);
        check(first == word && second == word);
        if (quota == 3) {
            check(status == EBI_RESUME_SYSTEM_LIMIT && t.stack(0, 1, 2).limit_failures == 1);
            check(t.mail().receives == 1 && t.mail().suspensions == 1);
            continue;
        }
        check(status == waiting);
        t.parked(2);
        t.stack(2, 2, 4);
        check(t.resume("ready", &last) == ok && last == 0x10090910);
        check(first == word && second == word && t.mail().receives == 2);
        t.stack(0, 2, 4);
    }
}
} // namespace

int main() {
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        callerSlot(mode);
        unwind(mode);
        scalars(mode);
        protectedCall(mode);
        resumedSlots(mode);
    }
}
