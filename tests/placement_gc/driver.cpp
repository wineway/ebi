#include "../llvm_frames.hpp"
#include "ebi_mailbox.h"
#include "ebi_views.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

using Context = ebi_rt_context;
using Binary = ebi_rt_binary;
using Count = std::array<uint64_t, 2>; // non_neg_integer() in the x86-64 controlled ABI

extern "C" {
int32_t ebi_6_rooted_probe_0(Binary*, Context*);
int32_t ebi_6_rooted_interval_2(Binary*, Context*, uint8_t, uint8_t);
int32_t ebi_6_rooted_empty_0(Binary*, Context*);
int32_t ebi_6_rooted_short_0(Binary*, Context*);
int32_t ebi_6_rooted_pair_0(Count*, Context*);
int32_t ebi_6_rooted_ignored_0(uint8_t*, Context*);
int32_t ebi_6_rooted_regional_0(Binary*, Context*);
int32_t ebi_6_rooted_tail_1(uint8_t*, Context*, uint8_t);
int32_t ebi_6_rooted_parked_0(Count*, Context*);
int32_t ebi_6_rooted_nested_0(Count*, Context*);
int32_t ebi_6_rooted_mixed_1(Count*, Context*, uint8_t);
int32_t ebi_6_rooted_into_raw_0(Binary*, Context*);
int32_t ebi_6_rooted_catch_before_1(Count*, Context*, uint8_t);
int32_t ebi_6_rooted_catch_after_1(Count*, Context*, uint8_t);
int32_t ebi_6_rooted_catch_child_0(Count*, Context*);
int32_t ebi_6_rooted_waiting_child_0(Count*, Context*);
int32_t ebi_6_rooted_handler_2(Count*, Context*, uint8_t, uint8_t);
int32_t ebi_6_rooted_cleaning_1(Count*, Context*, uint8_t);
int32_t ebi_6_rooted_copy_after_1(Binary*, Context*, uint8_t);
}

#define CHECK(test)                                                                                \
    do {                                                                                           \
        if (!(test)) {                                                                             \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #test);                                \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

namespace {
constexpr int32_t badarith = 1, badmatch = 3;
constexpr Binary marker{nullptr, UINT64_MAX};

struct Trial {
    Context* ctx{};
    std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> owner{nullptr,
                                                                         ebi_rt_v1_context_destroy};

    explicit Trial(uint64_t quota, uint64_t maxBlock = 64, uint64_t manual = 4) {
        CHECK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, manual, maxBlock) == EBI_RT_OK);
        owner.reset(ctx);
        CHECK(ebi_rt_v1_view_set_quota(ctx, quota) == EBI_RT_OK);
    }

    ~Trial() { releasedFrames(ctx, mail().cancellations); }

    ebi_rt_view_stats views() const {
        ebi_rt_view_stats stats{};
        CHECK(ebi_rt_v1_view_stats(&stats, ctx) == EBI_RT_OK);
        CHECK(!stats.pins);
        return stats;
    }

    ebi_rt_stats heap() const {
        ebi_rt_stats stats{};
        CHECK(ebi_rt_v1_stats(&stats, ctx) == EBI_RT_OK);
        CHECK(!stats.live_handles && !stats.charged_bytes);
        return stats;
    }

    ebi_rt_mailbox_stats mail() const {
        ebi_rt_mailbox_stats stats{};
        CHECK(ebi_rt_v1_mailbox_stats(&stats, ctx) == EBI_RT_OK);
        return stats;
    }

    void parked(uint64_t roots, uint64_t bytes, uint64_t extra = 0, uint64_t allocations = 0,
                uint64_t depth = 1) const {
        auto v = views();
        auto m = mail();
        CHECK(v.roots == roots && v.objects == roots && v.active_bytes == bytes);
        CHECK(m.pending == 1 && m.suspensions == 1 && !m.resumes && !m.saved_bytes);
        auto f = parkedFrames(ctx, depth);
        CHECK(f.pushes == depth && f.used_bytes >= 16 * depth + 8 * roots + extra);
        CHECK(heap().allocations == allocations);
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
        CHECK(sameFrameStats(f, frameStats(ctx)));
        auto moved = views();
        CHECK(moved.collections == 1 && moved.moved_objects == roots && moved.moved_bytes == bytes);
        CHECK(moved.roots == roots && !moved.pinned_skips && !moved.reclaimed_objects);
    }

    void rejectRemote(const char* atom = nullptr) const {
        auto before = mail();
        auto roots = views();
        auto frames = frameStats(ctx);
        std::thread([&] {
            if (atom)
                CHECK(ebi_rt_v1_send_atom(ctx, atom) == EBI_RT_OK);
            Count denied{7, 8};
            CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_NOT_OWNER);
            CHECK(ebi_rt_v1_resume(&denied, ctx) == EBI_RESUME_NOT_OWNER);
            CHECK(denied[0] == 7 && denied[1] == 8);
            CHECK(ebi_rt_v1_context_exit(ctx) == EBI_RT_NOT_OWNER);
            auto after = mail();
            CHECK(after.pending == 1 && after.saved_bytes == before.saved_bytes &&
                  after.queued == before.queued + (atom != nullptr) && !after.resumes &&
                  !after.cancellations);
            auto saved = views();
            CHECK(saved.roots == roots.roots && saved.collections == roots.collections &&
                  saved.moved_objects == roots.moved_objects);
        }).join();
        CHECK(sameFrameStats(frames, frameStats(ctx)));
    }

    int32_t resume(void* out, const char* atom = nullptr) const {
        rejectRemote(atom);
        auto status = ebi_rt_v1_resume(out, ctx);
        releasedFrames(ctx);
        auto m = mail();
        CHECK(!m.pending && !m.saved_bytes && m.resumes == 1 && m.suspensions == 1);
        CHECK(ebi_rt_v1_resume(out, ctx) == EBI_RESUME_BADARG);
        return status;
    }

    void reclaim(uint64_t objects, uint64_t bytes) const {
        auto before = views();
        CHECK(!before.roots && before.objects == objects && before.active_bytes == bytes);
        CHECK(ebi_rt_v1_view_collect(ctx) == EBI_RT_OK);
        auto after = views();
        CHECK(!after.objects && !after.active_bytes && !after.roots);
        CHECK(after.reclaimed_objects == before.reclaimed_objects + objects);
        CHECK(after.reclaimed_bytes == before.reclaimed_bytes + bytes);
    }
};

void moveAndWrite() {
    Trial t(2, 64, 2);
    Binary initial = marker, out = marker;
    CHECK(ebi_6_rooted_probe_0(&initial, t.ctx) == EBI_RESUME_WAITING);
    t.parked(1, 2);
    CHECK(t.resume(&out) == 0);
    CHECK(initial.size == marker.size && !initial.data);
    auto heap = t.heap();
    CHECK(heap.allocations == 1 && heap.freezes == 1 && heap.copied_bytes == 4);
    // Dropping the root does not refund uncollected payload or retry the call.
    CHECK(ebi_6_rooted_probe_0(&initial, t.ctx) == EBI_RESUME_SYSTEM_LIMIT);
    CHECK(t.mail().suspensions == 1 && t.views().collections == 1);
    t.reclaim(1, 2);
    CHECK(out.size == 2 && out.data[0] == 7 && out.data[1] == 9);
    ebi_rt_v1_release_binary(&out);
}

void errors() {
    for (bool singleLimit : {false, true}) {
        Trial t(singleLimit ? 2 : 1, singleLimit ? 1 : 2);
        Binary out = marker;
        CHECK(ebi_6_rooted_probe_0(&out, t.ctx) == EBI_RESUME_SYSTEM_LIMIT);
        CHECK(!out.data && out.size == marker.size && !t.heap().allocations);
        CHECK(!t.mail().suspensions && !t.views().collections);
        t.reclaim(0, 0);
    }
    {
        Trial t(2);
        Count result{7, 8};
        CHECK(ebi_6_rooted_pair_0(&result, t.ctx) == EBI_RESUME_SYSTEM_LIMIT);
        CHECK(result[0] == 7 && result[1] == 8 && !t.mail().suspensions);
        t.reclaim(1, 2); // the preceding successful root was unwound
    }
    for (bool noSpace : {false, true}) {
        Trial t(2, 64, noSpace ? 0 : 1);
        Binary out = marker;
        CHECK(ebi_6_rooted_short_0(&out, t.ctx) == EBI_RESUME_WAITING);
        t.parked(1, 2);
        CHECK(t.resume(&out) == badmatch && !out.data && out.size == marker.size);
        auto heap = t.heap();
        CHECK(heap.allocations == !noSpace && heap.implicit_drops == !noSpace &&
              !heap.copied_bytes);
        t.reclaim(1, 2);
    }
}

void waitAndExit() {
    for (bool cancel : {false, true}) {
        Trial t(3);
        Count result{7, 8};
        CHECK(ebi_6_rooted_pair_0(&result, t.ctx) == EBI_RESUME_WAITING);
        t.parked(2, 3);
        if (cancel) {
            t.rejectRemote();
            CHECK(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_OK);
            CHECK(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_OK);
            CHECK(ebi_rt_v1_resume(&result, t.ctx) == EBI_RESUME_CLOSED);
            CHECK(result[0] == 7 && result[1] == 8 && t.mail().cancellations == 1);
            auto v = t.views();
            CHECK(!v.roots && !v.objects && !v.active_bytes && v.reclaimed_objects == 2);
        } else {
            CHECK(t.resume(&result) == 0 && result[0] == 3 && result[1] == 0);
            t.reclaim(2, 3);
        }
    }
}

void savedRoots() {
    Count result{};
    {
        Trial t(3);
        CHECK(ebi_6_rooted_parked_0(&result, t.ctx) == EBI_RESUME_WAITING);
        t.parked(2, 3);
        auto frames = frameStats(t.ctx);
        CHECK(ebi_rt_v1_resume(&result, t.ctx) == EBI_RESUME_WAITING && t.views().roots == 2);
        CHECK(sameFrameStats(frames, frameStats(t.ctx)));
        CHECK(t.resume(&result, "ready") == 0 && result[0] == 2 && result[1] == 0);
        t.reclaim(2, 3);
    }
    {
        Trial t(1);
        CHECK(ebi_6_rooted_nested_0(&result, t.ctx) == EBI_RESUME_WAITING);
        t.parked(1, 1, 0, 0, 2);
        CHECK(t.resume(&result) == 0 && result[0] == 6 && result[1] == 0);
        t.reclaim(1, 1);
    }
    {
        Trial t(1);
        CHECK(ebi_6_rooted_mixed_1(&result, t.ctx, 255) == EBI_RESUME_WAITING);
        t.parked(1, 1, 1);
        CHECK(t.resume(&result) == 0 && result[0] == 256 && result[1] == 0);
        t.reclaim(1, 1);
    }
}

void protectedRoots() {
    for (uint8_t divisor : {0, 1}) {
        for (bool wait : {false, true}) {
            Trial t(2);
            Count result{7, 8};
            if (wait) {
                CHECK(ebi_6_rooted_catch_after_1(&result, t.ctx, divisor) == EBI_RESUME_WAITING);
                t.parked(1, 2, 1);
                CHECK(t.resume(&result) == 0);
            } else {
                CHECK(ebi_6_rooted_catch_before_1(&result, t.ctx, divisor) == 0);
            }
            CHECK(result[0] == (divisor ? 2u : 3u) && !result[1]);
            t.reclaim(1, 2);
        }
        // An after can suspend with either a pending scalar or an exception.
        Trial t(2);
        Count result{7, 8};
        CHECK(ebi_6_rooted_cleaning_1(&result, t.ctx, divisor) == EBI_RESUME_WAITING);
        t.parked(1, 2, divisor ? 2 : 0);
        CHECK(t.resume(&result) == (divisor ? 0 : badarith));
        CHECK(result == (divisor ? Count{1, 0} : Count{7, 8}));
        t.reclaim(1, 2);
    }
    for (bool fits : {false, true}) {
        for (bool wait : {false, true}) {
            Trial t(fits ? 3 : 2);
            Count result{7, 8};
            if (wait) {
                CHECK(ebi_6_rooted_waiting_child_0(&result, t.ctx) == EBI_RESUME_WAITING);
                t.parked(1, 2, 0, 0, 2);
                CHECK(t.resume(&result) == 0);
            } else {
                CHECK(ebi_6_rooted_catch_child_0(&result, t.ctx) == 0);
            }
            CHECK(result[0] == (fits ? 1u : 2u) && !result[1]);
            t.reclaim(fits ? 2 : 1, fits ? 3 : 2);
        }
    }
}

void parkedHandler() {
    {
        Trial t(2, 64, 2);
        Binary out = marker;
        CHECK(ebi_6_rooted_copy_after_1(&out, t.ctx, 0) == EBI_RESUME_WAITING);
        t.parked(1, 2, 0, 1);
        CHECK(t.heap().implicit_drops == 1 && !out.data && out.size == marker.size);
        CHECK(t.resume(&out) == 0);
        auto heap = t.heap();
        CHECK(heap.allocations == 2 && heap.implicit_drops == 1 && heap.freezes == 1);
        t.reclaim(1, 2);
        CHECK(out.size == 2 && out.data[0] == 7 && out.data[1] == 9);
        ebi_rt_v1_release_binary(&out);
    }
    for (uint8_t mode : {0, 1, 2}) {
        Trial t(2);
        Count result{7, 8};
        CHECK(ebi_6_rooted_handler_2(&result, t.ctx, 0, mode) == EBI_RESUME_WAITING);
        t.parked(1, 2, 8);
        ebi_rt_stack_stats stack{};
        CHECK(ebi_rt_v1_stack_stats(&stack, t.ctx) == EBI_RT_OK);
        CHECK(stack.process_pushes == 2 && stack.process_pops == 1 && stack.frames == 1);
        if (mode == 2) {
            t.rejectRemote();
            CHECK(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_OK);
            CHECK(ebi_rt_v1_resume(&result, t.ctx) == EBI_RESUME_CLOSED);
            CHECK(t.mail().cancellations == 1 && !t.views().roots && !t.views().objects);
        } else {
            CHECK(t.resume(&result, "retry") == (mode ? 0 : badarith));
            t.reclaim(1, 2);
        }
        CHECK(result == (mode == 1 ? Count{3, 0} : Count{7, 8}));
        CHECK(ebi_rt_v1_stack_stats(&stack, t.ctx) == EBI_RT_OK);
        CHECK(!stack.frames && !stack.used_bytes && stack.exit_reclaims == (mode == 2));
    }
}

void changeGrant(bool nativeFirst, bool shortQuota) {
    Trial t(2, 64, 5);
    auto configure = [&](bool native, uint64_t quota) {
        ebi_rt_stack_config cfg{quota, EBI_RT_MODE_NONPREEMPTIVE, native ? 65536u : 0u, 1000,
                                EBI_RT_STACK_MIN_RESERVE};
        CHECK(!ebi_rt_v1_stack_configure(t.ctx, &cfg));
    };
    configure(nativeFirst, 4);
    Binary initial = marker, out = marker;
    CHECK(ebi_6_rooted_interval_2(&initial, t.ctx, 2, 1) == EBI_RESUME_WAITING);
    t.parked(1, 2, 9); // Move the bytes while the pair and first offset stay put.
    ebi_rt_stack_stats s{};
    CHECK(!ebi_rt_v1_stack_stats(&s, t.ctx));
    CHECK(s.frames == 1 && s.process_bytes == 2 && s.peak_bytes == 4);
    CHECK(!s.sync_depth && s.native_pushes == nativeFirst && s.native_pops == nativeFirst);
    CHECK(s.process_pushes == 2u - nativeFirst && s.process_pops == !nativeFirst);

    configure(!nativeFirst, shortQuota ? 3 : 4);
    CHECK(t.resume(&out) == (shortQuota ? EBI_RESUME_SYSTEM_LIMIT : 0));
    CHECK(initial.size == marker.size && !initial.data);
    CHECK(!ebi_rt_v1_stack_stats(&s, t.ctx));
    CHECK(!s.frames && !s.used_bytes && !s.native_reserved && !s.work_reserved && !s.sync_depth);
    CHECK(s.sync_entries == 1 && s.sync_leaves == 1 && s.sync_fallbacks == 1);
    CHECK(s.native_pushes == (nativeFirst || !shortQuota) && s.native_pops == s.native_pushes);
    CHECK(s.process_pushes == 3u - shortQuota - s.native_pushes &&
          s.process_pops == s.process_pushes);
    CHECK(s.limit_failures == shortQuota && t.heap().allocations == !shortQuota);
    t.reclaim(1, 2);
    if (shortQuota) {
        CHECK(out.size == marker.size && !out.data);
    } else {
        // offset(2,1) = 1 and offset(1,2) = 2.
        constexpr uint8_t expected[] = {0, 0, 0, 31, 77};
        CHECK(out.size == sizeof(expected) && !std::memcmp(out.data, expected, out.size));
        ebi_rt_v1_release_binary(&out);
    }
}

void otherUses() {
    Trial t(3);
    Binary out = marker;
    CHECK(!ebi_6_rooted_empty_0(&out, t.ctx) && !out.size);
    ebi_rt_v1_release_binary(&out);
    t.reclaim(1, 0);
    CHECK(!ebi_6_rooted_into_raw_0(&out, t.ctx));
    CHECK(out.size == 2 && !out.data[0] && out.data[1] == 255 && !t.heap().zeroed_bytes);
    ebi_rt_v1_release_binary(&out);
    t.reclaim(1, 2);
    CHECK(!ebi_6_rooted_regional_0(&out, t.ctx) && t.heap().arena_closes == 1);
    t.reclaim(1, 3);
    CHECK(out.size == 4 && !std::memcmp(out.data, "\0\4\0\5", 4));
    ebi_rt_v1_release_binary(&out);
    uint8_t byte{};
    CHECK(!ebi_6_rooted_ignored_0(&byte, t.ctx) && byte == 42);
    t.reclaim(1, 1);
    CHECK(!ebi_6_rooted_tail_1(&byte, t.ctx, 3) && byte == 1);
    t.reclaim(3, 3);
}
} // namespace

int main() {
    moveAndWrite();
    errors();
    waitAndExit();
    savedRoots();
    protectedRoots();
    parkedHandler();
    for (bool native : {false, true})
        for (bool limit : {false, true})
            changeGrant(native, limit);
    otherUses();
    std::puts("PASS rooted bytes, owner resumption, failure and exit");
}
