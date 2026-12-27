#include "ebi_mailbox.h"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>

using Context = ebi_rt_context;
using Status = int32_t;
using Byte = uint8_t;
using Word = uint16_t;

extern "C" {
Status ebi_8_yielding_pause_0(Byte*, Context*);
Status ebi_8_yielding_bound_0(Byte*, Context*);
Status ebi_8_yielding_returned_0(Byte*, Context*);
Status ebi_8_yielding_around_2(Word*, Context*, Byte, Byte);
Status ebi_8_yielding_twice_2(Word*, Context*, Byte, Byte);
Status ebi_8_yielding_slot_2(Word*, Context*, Byte, Byte);
Status ebi_8_yielding_via_2(Word*, Context*, Byte, Byte);
Status ebi_8_yielding_drain_0(Byte*, Context*);
Status ebi_8_yielding_stages_2(Byte*, Context*, Byte, Byte);
Status ebi_8_yielding_replace_2(Byte*, Context*, Byte, Byte);
}

namespace {
constexpr Status ok = 0, badarith = 1, mismatch = 3, waiting = EBI_RESUME_WAITING;
constexpr Byte x = 84, y = 3, untouched = 0xe3;
constexpr Word marker = 0xabcd;
constexpr uint64_t budget = 1 << 20;
constexpr uint32_t none = EBI_RT_PENDING_NONE, yielded = EBI_RT_PENDING_YIELD;
constexpr uint32_t receiving = EBI_RT_PENDING_RECEIVE;

struct Trial {
    const char* name;
    std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> owner{nullptr,
                                                                         ebi_rt_v1_context_destroy};
    Context* ctx{};
    std::thread::id last = std::this_thread::get_id();
    uint64_t migrations{};

    void check(bool condition, std::source_location loc = std::source_location::current()) const {
        if (!condition)
            throw std::runtime_error(std::string(name) + " failed at " + loc.file_name() + ":" +
                                     std::to_string(loc.line()));
    }

    Trial(const char* label, uint64_t mode, uint64_t quota = 2) : name(label) {
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 3, budget) == EBI_RT_OK);
        owner.reset(ctx);
        ebi_rt_stack_config config{quota, mode, budget, budget, 0};
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
        check(kind() == none);
    }

    uint32_t kind() const {
        uint32_t pending = UINT32_MAX;
        check(ebi_rt_v1_pending_kind(&pending, ctx) == EBI_RT_OK);
        return pending;
    }

    ebi_rt_mailbox_stats mail() const {
        ebi_rt_mailbox_stats m{};
        check(!ebi_rt_v1_mailbox_stats(&m, ctx));
        check(m.pending == uint64_t(kind() != none) && !m.timeouts &&
              m.sends == m.receives + m.queued + m.exit_discards &&
              m.suspensions == m.resumes + m.pending + m.cancellations);
        return m;
    }

    ebi_rt_stack_stats stack() const {
        ebi_rt_stack_stats s{};
        check(!ebi_rt_v1_stack_stats(&s, ctx));
        check(!s.native_bytes && !s.native_reserved && !s.work_reserved && !s.sync_depth &&
              s.sync_entries == s.sync_leaves && s.native_pushes == s.native_pops);
        check(s.process_pushes == s.process_pops + s.frames && s.process_bytes == s.used_bytes &&
              s.used_bytes == 2 * s.frames && s.peak_bytes <= s.quota);
        return s;
    }

    ebi_rt_stats heap() const {
        ebi_rt_stats r{};
        check(!ebi_rt_v1_stats(&r, ctx));
        check(r.allocations == r.releases + r.live_handles &&
              r.releases == r.implicit_drops + r.explicit_frees + r.exit_reclaims);
        return r;
    }

    void parked(Status code, uint32_t expected, uint64_t stage, uint64_t frames) const {
        auto m = mail();
        check(code == waiting && kind() == expected && m.suspensions == stage &&
              m.resumes == stage - 1 && !m.cancellations && m.resumes == migrations);
        check(stack().frames == frames);
        if (frames)
            check(m.saved_bytes > 0);
        // A rejected resume or fresh entry must leave the old callback live.
        Byte probe = untouched;
        check(ebi_rt_v1_resume(nullptr, ctx) == EBI_RESUME_BADARG);
        check(ebi_8_yielding_pause_0(&probe, ctx) == EBI_RESUME_NOT_OWNER && probe == untouched);
        auto saved = mail();
        check(kind() == expected && saved.saved_bytes == m.saved_bytes &&
              saved.resumes == m.resumes && saved.suspensions == m.suspensions &&
              saved.queued == m.queued && stack().frames == frames);
    }

    void send(const char* atom) const { check(ebi_rt_v1_send_atom(ctx, atom) == EBI_RT_OK); }

    // Alternate between the host and a joined worker. Consecutive OS threads
    // may reuse an id, so always keep the host alive across each handoff.
    Status resume(void* destination) {
        Status code = -1;
        std::thread::id current;
        auto run = [&] {
            current = std::this_thread::get_id();
            code = ebi_rt_v1_resume(destination, ctx);
        };
        if (last == std::this_thread::get_id()) {
            std::thread other(run);
            other.join();
        } else {
            run();
        }
        check(current != last);
        last = current;
        ++migrations;
        check(mail().resumes == migrations);
        return code;
    }

    void done(Status status, uint64_t result) const {
        auto m = mail();
        auto s = stack();
        auto r = heap();
        check(kind() == none && !m.saved_bytes && !m.queued && migrations == m.resumes);
        check(!s.frames && s.process_allocations == s.process_releases);
        check(!r.live_handles && !r.active_blocks && !r.charged_bytes && !r.active_bytes);
        std::cout << name << ' ' << s.mode << ' ' << status << ' ' << result << ' ' << migrations
                  << ' ' << m.suspensions << ' ' << m.resumes << ' ' << m.cancellations << ' '
                  << m.sends << ' ' << m.receives << ' ' << m.timeouts << ' ' << m.exit_discards
                  << ' ' << s.peak_bytes << ' ' << s.process_pushes << ' ' << s.process_pops << ' '
                  << s.native_pushes << ' ' << s.native_pops << ' ' << s.sync_entries << ' '
                  << s.sync_leaves << ' ' << s.sync_fallbacks << ' ' << s.limit_failures << ' '
                  << s.exit_reclaims << ' ' << r.allocations << ' ' << r.explicit_frees << ' '
                  << r.implicit_drops << ' ' << r.exit_reclaims << '\n';
    }

    void cancel() const {
        auto before = mail();
        auto frames = stack().frames;
        auto handles = heap().live_handles;
        check(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK);
        Word out = marker;
        Status code = ebi_rt_v1_resume(&out, ctx);
        check(code == EBI_RESUME_CLOSED && out == marker && mail().cancellations == 1 &&
              mail().exit_discards == before.queued && stack().exit_reclaims == frames &&
              heap().exit_reclaims == handles);
        done(code, out);
    }
};

void empty(uint64_t mode, const char* name, Status (*entry)(Byte*, Context*), Byte expected) {
    Trial t(name, mode, 0);
    Byte initial = untouched, out = untouched;
    t.parked(entry(&initial, t.ctx), yielded, 1, 0);
    t.check(!t.mail().saved_bytes && initial == untouched);
    auto code = t.resume(&out);
    t.check(code == ok && initial == untouched && out == expected);
    t.check(ebi_rt_v1_resume(&initial, t.ctx) == EBI_RESUME_BADARG && initial == untouched);
    t.done(code, out);
}

void around(uint64_t mode) {
    Trial t("around", mode, 6);
    void* outer = nullptr;
    t.check(!ebi_rt_v1_stack_push(&outer, t.ctx, 2, 1, nullptr) && outer);
    std::memcpy(outer, "AB", 2);
    Word initial = marker, out = marker;
    t.parked(ebi_8_yielding_around_2(&initial, t.ctx, x, y), yielded, 1, 2);
    auto children = [&](uint64_t calls) {
        auto s = t.stack();
        bool allow = mode == EBI_RT_MODE_NONPREEMPTIVE;
        t.check(s.peak_bytes == 6 && s.process_pushes == (allow ? 2 : 2 + calls) &&
                s.native_pushes == (allow ? calls : 0) && s.sync_entries == (allow ? calls : 0) &&
                s.sync_fallbacks == (allow ? 0 : calls));
        t.check(initial == marker && !std::memcmp(outer, "AB", 2));
    };
    children(1);
    auto code = t.resume(&out);
    children(2);
    t.check(code == ok && out == 2 * (x + y) && t.stack().frames == 1);
    t.check(!ebi_rt_v1_stack_pop(t.ctx, outer));
    t.done(code, out);
}

void twice(uint64_t mode, bool shortStack) {
    Trial t(shortStack ? "short" : "twice", mode, shortStack ? 2 : 4);
    Word initial = marker, middle = marker, out = marker;
    t.parked(ebi_8_yielding_twice_2(&initial, t.ctx, x, y), yielded, 1, 1);
    t.check(initial == marker && t.stack().process_pushes == 1);
    auto code = t.resume(&middle);
    t.check(initial == marker && middle == marker);
    if (shortStack) {
        t.check(code == EBI_RESUME_SYSTEM_LIMIT && t.stack().limit_failures == 1 &&
                t.stack().process_pushes == 1 && t.mail().suspensions == 1);
        t.done(code, middle);
        return;
    }
    t.parked(code, yielded, 2, 2);
    t.check(t.stack().process_pushes == 2);
    code = t.resume(&out);
    t.check(initial == marker && middle == marker && code == ok && out == 129 * y + 2 * x);
    t.done(code, out);
}

void slot(uint64_t mode, bool cancel) {
    Trial t(cancel ? "cancel_slot" : "slot", mode, 4);
    Word initial = marker, out = marker;
    t.parked(ebi_8_yielding_slot_2(&initial, t.ctx, x, y), yielded, 1, 2);
    t.check(initial == marker && t.stack().process_pushes == 2);
    if (cancel) {
        t.cancel();
        return t.check(initial == marker);
    }
    auto code = t.resume(&out);
    t.check(code == ok && initial == marker && out == 256 * x + y && t.stack().process_pushes == 2);
    t.done(code, out);
}

void via(uint64_t mode, bool immediate, bool cancel) {
    Trial t(cancel ? "cancel_child" : immediate ? "queued" : "delayed", mode, 4);
    t.send("old");
    if (immediate)
        t.send("ready");
    Word initial = marker, first = marker, second = marker, out = marker;
    t.parked(ebi_8_yielding_via_2(&initial, t.ctx, x, y), yielded, 1, 2);
    t.check(!t.mail().receives && t.mail().queued == (immediate ? 2u : 1u));
    t.check(initial == marker && t.stack().process_pushes == 2);
    if (cancel) {
        t.cancel();
        return t.check(initial == marker);
    }
    auto code = t.resume(&first);
    t.check(initial == marker && first == marker);
    if (!immediate) {
        t.parked(code, receiving, 2, 2);
        t.check(t.mail().queued == 1 && !t.mail().receives);
        auto saved = t.mail().saved_bytes;
        t.send("late");
        t.parked(ebi_rt_v1_resume(&second, t.ctx), receiving, 2, 2);
        t.check(t.mail().queued == 2 && t.mail().saved_bytes == saved && second == marker);
        t.send("ready");
        code = t.resume(&second);
    } else {
        t.send("late");
    }
    // The child is complete. Only the invoking frame remains suspended.
    t.parked(code, yielded, immediate ? 2 : 3, 1);
    t.check(t.mail().queued == 2 && t.mail().receives == 1 && t.stack().process_pushes == 2);
    code = t.resume(&out);
    t.check(code == ok && initial == marker && first == marker && second == marker);
    t.check(out == (x + y) * 64 + y && t.mail().queued == 2 && t.mail().receives == 1);
    for (auto expected : {71, 72}) {
        Byte selected = untouched;
        t.check(ebi_8_yielding_drain_0(&selected, t.ctx) == ok && selected == expected);
    }
    t.done(code, out);
}

void stages(uint64_t mode, const char* name, Byte divisor, unsigned cancelAt = 0) {
    Trial t(name, mode);
    Byte initial = untouched, middle = untouched, out = untouched;
    auto live = [&] {
        auto r = t.heap();
        t.check(r.allocations == 1 && !r.releases && r.live_handles == 1 && r.active_bytes == 3);
        t.check(initial == untouched && middle == untouched && t.stack().process_pushes == 1);
    };
    t.parked(ebi_8_yielding_stages_2(&initial, t.ctx, x, divisor), yielded, 1, 1);
    live();
    if (cancelAt == 1) {
        t.cancel();
        return t.check(initial == untouched);
    }
    t.parked(t.resume(&middle), yielded, 2, 1);
    live();
    if (cancelAt == 2) {
        t.cancel();
        return t.check(initial == untouched && middle == untouched);
    }
    auto code = t.resume(&out);
    t.check(initial == untouched && middle == untouched && code == (divisor ? ok : badarith));
    t.check(out == (divisor ? x / divisor : untouched));
    t.check(t.heap().allocations == 1 && t.heap().explicit_frees == 1);
    t.done(code, out);
}

void replace(uint64_t mode, const char* name, Byte a, Byte divisor, Status expected) {
    Trial t(name, mode);
    Byte initial = untouched, out = untouched;
    t.parked(ebi_8_yielding_replace_2(&initial, t.ctx, a, divisor), yielded, 1, 0);
    auto code = t.resume(&out);
    t.check(code == expected && initial == untouched && out == (code ? untouched : a / divisor));
    t.done(code, out);
}

void exercise(uint64_t mode) {
    empty(mode, "pause", ebi_8_yielding_pause_0, 7);
    empty(mode, "bound", ebi_8_yielding_bound_0, 1);
    empty(mode, "returned", ebi_8_yielding_returned_0, 1);
    around(mode);
    twice(mode, false);
    twice(mode, true);
    slot(mode, false);
    slot(mode, true);
    via(mode, false, false);
    via(mode, true, false);
    via(mode, false, true);
    stages(mode, "stages", 3);
    stages(mode, "pending_error", 0);
    stages(mode, "cancel_body", 3, 1);
    stages(mode, "cancel_after", 0, 2);
    replace(mode, "keep", 1, 1, ok);
    replace(mode, "keep_error", 1, 0, badarith);
    replace(mode, "replace", 2, 1, mismatch);
    replace(mode, "replace_error", 2, 0, mismatch);
}
} // namespace

int main() try {
    exercise(EBI_RT_MODE_PREEMPTIVE);
    exercise(EBI_RT_MODE_NONPREEMPTIVE);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
