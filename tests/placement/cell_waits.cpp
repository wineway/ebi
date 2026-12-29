#include "../llvm_frames.hpp"
#include "ebi_mailbox.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <source_location>
#include <string_view>
#include <thread>

using Context = ebi_rt_context;
using Word = uint32_t;
using Status = int32_t;

extern "C" {
Status ebi_10_cell_waits_park_2(Word*, Context*, Word, Word);
Status ebi_10_cell_waits_expire_1(Word*, Context*, Word);
Status ebi_10_cell_waits_twice_2(Word*, Context*, Word, Word);
Status ebi_10_cell_waits_parent_2(Word*, Context*, Word, Word);
Status ebi_10_cell_waits_later_1(Word*, Context*, Word);
Status ebi_10_cell_waits_embedded_2(Word*, Context*, Word, Word);
Status ebi_10_cell_waits_snapshots_2(Word*, Context*, Word, Word);
Status ebi_10_cell_waits_late_array_2(Word*, Context*, Word, Word);
Status ebi_10_cell_waits_around_child_2(Word*, Context*, Word, Word);
Status ebi_10_cell_waits_tagged_2(Word*, Context*, Word, Word);
}

namespace {
constexpr Word first = 0xfffffffe, next = 0x80000001, marker = 0x12345678;
constexpr Status waiting = EBI_RESUME_WAITING;
const char* current{};

void check(bool ok, std::source_location loc = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "%s failed in %s at line %u\n", current, loc.function_name(),
                     loc.line());
        std::exit(1);
    }
}

struct Cells {
    uint64_t allocations{1}, loads{}, stores{}, takes{}, frees{}, drops{}, reclaimed{};
    std::optional<uint64_t> copied{};
};

struct Trial {
    Context* ctx{};
    const uint64_t depth;
    const uint64_t cellBytes;

    Trial(const char* name, uint64_t mode, uint64_t quota = sizeof(Word), uint64_t levels = 1,
          uint64_t bytes = sizeof(Word))
        : depth(levels), cellBytes(bytes) {
        current = name;
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, cellBytes) == EBI_RT_OK);
        ebi_rt_stack_config config{4096, mode, 1 << 20, 1 << 20, 0};
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    }
    Trial(const Trial&) = delete;
    Trial& operator=(const Trial&) = delete;

    void send(const char* atom) const {
        std::thread([&] { check(ebi_rt_v1_send_atom(ctx, atom) == EBI_RT_OK); }).join();
    }

    ebi_rt_mailbox_stats mail() const {
        ebi_rt_mailbox_stats stats{};
        check(ebi_rt_v1_mailbox_stats(&stats, ctx) == EBI_RT_OK);
        check(stats.sends == stats.receives + stats.queued + stats.exit_discards);
        check(stats.suspensions == stats.resumes + stats.pending + stats.cancellations);
        return stats;
    }

    void cells(Cells want) const {
        ebi_rt_cell_stats c{};
        ebi_rt_stats s{};
        check(ebi_rt_v1_cell_stats(&c, ctx) == EBI_RT_OK && ebi_rt_v1_stats(&s, ctx) == EBI_RT_OK);
        check(c.allocations == want.allocations && c.loads == want.loads &&
              c.stores == want.stores);
        check(c.takes == want.takes && c.frees == want.frees && c.drops == want.drops &&
              c.exit_reclaims == want.reclaimed);
        auto releases = c.takes + c.frees + c.drops + c.exit_reclaims;
        check(releases <= c.allocations && s.releases == releases &&
              s.allocations == c.allocations);
        check(s.implicit_drops == c.drops && s.explicit_frees == c.frees &&
              s.exit_reclaims == c.exit_reclaims);
        check(s.live_handles == c.allocations - releases && s.active_blocks == s.live_handles);
        check(s.charged_bytes == s.live_handles * cellBytes && s.active_bytes == s.charged_bytes);
        auto full = (c.allocations + c.loads + c.stores + c.takes) * cellBytes;
        check(s.copied_bytes == want.copied.value_or(full));
    }

    void parked(uint32_t expected, uint64_t stage, Cells want = {}) const {
        uint32_t kind{};
        check(ebi_rt_v1_pending_kind(&kind, ctx) == EBI_RT_OK && kind == expected);
        auto m = mail();
        check(m.pending == 1 && !m.saved_bytes && m.suspensions == stage && m.resumes == stage - 1);
        auto f = parkedFrames(ctx, depth);
        check(f.pushes == depth && f.peak_bytes == f.used_bytes);
        cells(want);
    }

    // Delivery grants no right to consume a continuation or reclaim its cell.
    void rejectRemote() const {
        auto before = mail();
        auto frames = parkedFrames(ctx, depth);
        check(before.pending == 1);
        std::thread([&] {
            Word out = marker;
            check(ebi_rt_v1_resume(&out, ctx) == EBI_RESUME_NOT_OWNER && out == marker);
            check(ebi_rt_v1_context_exit(ctx) == EBI_RT_NOT_OWNER);
            auto after = mail();
            check(after.pending == 1 && after.saved_bytes == before.saved_bytes &&
                  after.queued == before.queued && after.resumes == before.resumes &&
                  after.receives == before.receives && !after.timeouts && !after.cancellations);
        }).join();
        check(sameFrameStats(frames, frameStats(ctx)));
    }

    Status resume(Word& out) const {
        rejectRemote();
        return ebi_rt_v1_resume(&out, ctx);
    }

    void cancel(Cells expected) const {
        rejectRemote();
        check(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK);
        check(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK);
        Word out = marker;
        check(ebi_rt_v1_resume(&out, ctx) == EBI_RESUME_CLOSED && out == marker);
        check(mail().cancellations == 1);
        cells(expected);
    }

    ~Trial() {
        auto m = mail();
        check(!m.pending && !m.saved_bytes);
        auto f = releasedFrames(ctx, m.cancellations ? depth : 0);
        check(f.pushes == depth);
        ebi_rt_stats r{};
        check(ebi_rt_v1_stats(&r, ctx) == EBI_RT_OK);
        check(!r.live_handles && !r.charged_bytes && r.allocations == r.releases);
        ebi_rt_stack_stats stack{};
        check(ebi_rt_v1_stack_stats(&stack, ctx) == EBI_RT_OK);
        check(!stack.frames && !stack.used_bytes && !stack.sync_depth &&
              stack.process_pushes == stack.process_pops &&
              stack.native_pushes == stack.native_pops &&
              stack.process_allocations == stack.process_releases);
        ebi_rt_v1_context_destroy(ctx);
    }
};

void receive(uint64_t mode) {
    {
        Trial t("immediate", mode);
        t.send("ready");
        Word out = marker;
        check(ebi_10_cell_waits_park_2(&out, t.ctx, first, next) == 0 && out == first);
        auto m = t.mail();
        check(!m.suspensions && m.receives == 1 && m.queued == 1);
        t.cells({.takes = 1});
    }
    for (bool cancel : {false, true}) {
        Trial t(cancel ? "cancel" : "message", mode);
        Word initial = marker, resumed = marker;
        check(ebi_10_cell_waits_park_2(&initial, t.ctx, first, next) == waiting &&
              initial == marker);
        t.parked(EBI_RT_PENDING_RECEIVE, 1);
        check(t.mail().queued == 1);
        if (cancel) {
            t.send("ready");
            t.cancel({.reclaimed = 1});
            check(t.mail().exit_discards == 2 && initial == marker);
            continue;
        }
        t.send("replace");
        check(t.resume(resumed) == 0 && initial == marker && resumed == next);
        auto m = t.mail();
        check(m.sends == 2 && m.receives == 1 && !m.timeouts && m.queued == 1);
        t.cells({.stores = 1, .takes = 1});
    }
    {
        Trial t("timeout", mode);
        Word initial = marker, resumed = marker;
        check(ebi_10_cell_waits_expire_1(&initial, t.ctx, first) == waiting && initial == marker);
        t.parked(EBI_RT_PENDING_RECEIVE, 1);
        // A matching message arriving after the deadline must stay queued.
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        t.send("replace");
        check(t.resume(resumed) == 0 && initial == marker && resumed == first);
        auto m = t.mail();
        check(m.sends == 1 && !m.receives && m.timeouts == 1 && m.queued == 1);
        t.cells({.loads = 1, .frees = 1});
    }
}

void tagged(uint64_t mode) {
    // The arms overlap in the image. Only the active fields and the tag
    // contribute to each copy, even when the complete value spans a yield.
    constexpr uint64_t bytes = 5 * sizeof(Word);
    for (Word x : {0u, 1u, first}) {
        auto arrays = x == 0 ? 0 : x == 1 ? 1 : 2;
        Cells done{.stores = 1, .takes = 1, .copied = 1 + 2 * (1 + arrays * 2 * sizeof(Word))};
        for (bool cancel : {false, true}) {
            Trial t("overlapping array projections", mode, bytes, 1, bytes);
            Word initial = marker, resumed = marker;
            check(ebi_10_cell_waits_tagged_2(&initial, t.ctx, x, next) == waiting);
            t.parked(EBI_RT_PENDING_YIELD, 1, done);
            check(frameStats(t.ctx).used_bytes == 48);
            if (cancel)
                t.cancel(done);
            else {
                check(t.resume(resumed) == 0 && resumed == (x == 1 ? next : x));
                t.cells(done);
            }
            check(initial == marker);
        }
    }
}

void snapshots(uint64_t mode) {
    // Both snapshots survive the take. Aliasing an array cannot reserve
    // another image, and neither wait may copy any payload.
    for (int cancel : {0, 1, 2}) {
        constexpr uint64_t bytes = 5 * sizeof(Word);
        constexpr Cells done{.loads = 1, .stores = 1, .takes = 1};
        Trial t("two independent images", mode, bytes, 1, bytes);
        Word initial = marker, resumed = marker;
        check(ebi_10_cell_waits_snapshots_2(&initial, t.ctx, first, next) == waiting);
        t.parked(EBI_RT_PENDING_YIELD, 1, done);
        auto frames = frameStats(t.ctx);
        check(frames.used_bytes == 64);
        if (cancel == 1) {
            t.cancel(done);
            continue;
        }
        check(t.resume(resumed) == waiting && resumed == marker);
        t.parked(EBI_RT_PENDING_YIELD, 2, done);
        check(sameFrameStats(frames, frameStats(t.ctx)));
        if (cancel == 2)
            t.cancel(done);
        else {
            check(t.resume(resumed) == 0 && resumed == next);
            t.cells(done);
        }
        check(initial == marker);
    }
    for (bool cancel : {false, true}) {
        constexpr uint64_t bytes = 2 * sizeof(Word);
        Trial t("snapshot defined after a yield", mode, bytes, 1, bytes);
        Word initial = marker, resumed = marker;
        check(ebi_10_cell_waits_late_array_2(&initial, t.ctx, first, next) == waiting);
        t.parked(EBI_RT_PENDING_YIELD, 1);
        check(t.resume(resumed) == waiting && resumed == marker);
        t.parked(EBI_RT_PENDING_RECEIVE, 2, {.takes = 1});
        if (cancel)
            t.cancel({.takes = 1});
        else {
            t.send("inspect");
            check(t.resume(resumed) == 0 && resumed == first);
            t.cells({.takes = 1});
        }
        check(initial == marker);
    }
}

void yields(uint64_t mode) {
    for (bool cancel : {false, true}) {
        constexpr uint64_t bytes = 3 * sizeof(Word);
        Trial t("inline array across yield", mode, bytes, 1, bytes);
        Word initial = marker, resumed = marker;
        check(ebi_10_cell_waits_embedded_2(&initial, t.ctx, first, next) == waiting);
        t.parked(EBI_RT_PENDING_YIELD, 1);
        if (cancel)
            t.cancel({.reclaimed = 1});
        else {
            check(t.resume(resumed) == 0 && resumed == next);
            t.cells({.loads = 1, .stores = 1, .takes = 1});
        }
        check(initial == marker);
    }
    for (bool cancel : {false, true}) {
        Trial t(cancel ? "cancel second yield" : "two yields", mode);
        Word initial = marker, intermediate = marker, resumed = marker;
        check(ebi_10_cell_waits_twice_2(&initial, t.ctx, first, next) == waiting);
        check(initial == marker);
        t.parked(EBI_RT_PENDING_YIELD, 1);
        auto firstFrame = frameStats(t.ctx);
        check(t.resume(intermediate) == waiting && intermediate == marker);
        t.parked(EBI_RT_PENDING_YIELD, 2, {.loads = 1, .stores = 1});
        check(sameFrameStats(firstFrame, frameStats(t.ctx)));
        if (cancel) {
            t.cancel({.loads = 1, .stores = 1, .reclaimed = 1});
        } else {
            check(t.resume(resumed) == 0 && resumed == next);
            check(t.mail().resumes == 2);
            t.cells({.loads = 2, .stores = 1, .frees = 1});
        }
        check(initial == marker && intermediate == marker);
    }
    for (bool enough : {false, true}) {
        Trial t("allocate on resume", mode, enough ? 4 : 3);
        Word initial = marker, resumed = marker;
        check(ebi_10_cell_waits_later_1(&initial, t.ctx, first) == waiting);
        t.parked(EBI_RT_PENDING_YIELD, 1, {.allocations = 0});
        check(t.resume(resumed) == (enough ? 0 : 3));
        check(initial == marker && resumed == (enough ? first : marker));
        t.cells(enough ? Cells{.takes = 1} : Cells{.allocations = 0});
    }
}

void children(uint64_t mode, Status (*entry)(Word*, Context*, Word, Word), uint64_t bytes,
              Cells before) {
    for (std::string_view scenario :
         {"immediate child", "deferred child", "error child", "cancel child"}) {
        Trial t(scenario.data(), mode, bytes, 2, bytes);
        Word initial = marker, resumed = marker;
        bool immediate = scenario == "immediate child", error = scenario == "error child";
        if (immediate)
            t.send("proceed");
        auto status = entry(&initial, t.ctx, first, error ? 0 : next);
        if (immediate) {
            check(status == 0 && initial == next && !t.mail().suspensions);
        } else {
            check(status == waiting && initial == marker);
            t.parked(EBI_RT_PENDING_RECEIVE, 1, before);
            check(t.resume(resumed) == waiting && resumed == marker);
            t.parked(EBI_RT_PENDING_RECEIVE, 1, before);
            if (scenario == "cancel child") {
                auto cancelled = before;
                cancelled.reclaimed = 1;
                t.cancel(cancelled);
                check(initial == marker && resumed == marker);
                continue;
            }
            t.send(error ? "divide" : "proceed");
            check(t.resume(resumed) == (error ? 1 : 0));
            check(initial == marker && resumed == (error ? marker : next));
        }
        check(t.mail().receives == 1);
        auto failed = before;
        failed.drops = 1;
        t.cells(error ? failed : Cells{.loads = 1, .stores = 1, .takes = 1});
    }
}
} // namespace

int main() {
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        receive(mode);
        yields(mode);
        snapshots(mode);
        tagged(mode);
        children(mode, ebi_10_cell_waits_parent_2, sizeof(Word), {});
        children(mode, ebi_10_cell_waits_around_child_2, 2 * sizeof(Word), {.loads = 1});
    }
    std::puts("cell waits passed");
}
