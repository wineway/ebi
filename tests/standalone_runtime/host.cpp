// Drive ordinary objects directly through the public process and resume ABI.
#include "ebi_mailbox.h"
#if TEST_VIEWS
#include "ebi_views.h"
#endif

#include <array>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <thread>

using Context = ebi_rt_context;
extern "C" int32_t ebi_6_launch_main_0(uint32_t*, Context*);

namespace {
constexpr uint32_t marker = 0xabcdf123;

void counters(Context* ctx) {
    ebi_rt_stats heap{};
    ebi_rt_mailbox_stats mail{};
    ebi_rt_stack_stats stack{};
    ebi_rt_frame_stats frame{};
    ebi_rt_cell_stats cell{};
    assert(!ebi_rt_v1_stats(&heap, ctx));
    assert(!ebi_rt_v1_mailbox_stats(&mail, ctx));
    assert(!ebi_rt_v1_stack_stats(&stack, ctx));
    assert(!ebi_rt_v1_frame_stats(&frame, ctx));
    assert(!ebi_rt_v1_cell_stats(&cell, ctx));

    // Addresses and physical headroom vary across worker threads and images.
#define READ(group, prefix, key) std::cout << " " prefix #key "=" << group.key
#define HEAP(key) READ(heap, "", key)
#define MAIL(key) READ(mail, "mailbox_", key)
#define STACK(key) READ(stack, "stack_", key)
#define CELL(key) READ(cell, "cell_", key)
    HEAP(quota);
    HEAP(charged_bytes);
    HEAP(live_handles);
    HEAP(active_bytes);
    HEAP(active_blocks);
    HEAP(allocations);
    HEAP(releases);
    HEAP(zeroed_bytes);
    HEAP(copied_bytes);
    HEAP(chunks);
    HEAP(snapshots);
    HEAP(explicit_frees);
    HEAP(implicit_drops);
    HEAP(freezes);
    HEAP(arena_closes);
    HEAP(exit_reclaims);
    MAIL(queued);
    MAIL(pending);
    MAIL(saved_bytes);
    MAIL(sends);
    MAIL(receives);
    MAIL(timeouts);
    MAIL(suspensions);
    MAIL(resumes);
    MAIL(cancellations);
    MAIL(exit_discards);
    STACK(quota);
    STACK(used_bytes);
    STACK(peak_bytes);
    STACK(process_bytes);
    STACK(process_peak);
    STACK(native_bytes);
    STACK(native_peak);
    STACK(process_pushes);
    STACK(process_pops);
    STACK(native_pushes);
    STACK(native_pops);
    STACK(process_allocations);
    STACK(process_releases);
    STACK(sync_entries);
    STACK(sync_fallbacks);
    STACK(sync_depth);
    STACK(frames);
    STACK(last_native_request);
    STACK(last_work_request);
    STACK(last_fallback);
    STACK(native_reserved);
    STACK(work_reserved);
    STACK(mode);
    STACK(native_limit);
    STACK(work_budget);
    STACK(reserve);
    STACK(sync_leaves);
    STACK(limit_failures);
    STACK(exit_reclaims);
    READ(frame, "frame_", frames);
    READ(frame, "frame_", used_bytes);
    READ(frame, "frame_", peak_bytes);
    READ(frame, "frame_", pushes);
    READ(frame, "frame_", pops);
    READ(frame, "frame_", grows);
    READ(frame, "frame_", allocations);
    READ(frame, "frame_", exit_reclaims);
    CELL(allocations);
    CELL(loads);
    CELL(stores);
    CELL(takes);
    CELL(frees);
    CELL(drops);
    CELL(exit_reclaims);
#if TEST_VIEWS
    ebi_rt_view_stats view{};
    assert(!ebi_rt_v1_view_stats(&view, ctx));
#define VIEW(key) READ(view, "view_", key)
    VIEW(quota);
    VIEW(objects);
    VIEW(active_bytes);
    VIEW(roots);
    VIEW(pins);
    VIEW(collections);
    VIEW(moved_objects);
    VIEW(moved_bytes);
    VIEW(pinned_skips);
    VIEW(reclaimed_objects);
    VIEW(reclaimed_bytes);
#endif
    std::cout << '\n';
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 5);
    auto number = [&](int i) -> uint64_t {
        return std::strtoull(argv[i], nullptr, 10);
    };
    const auto quota = number(1), cancel = number(4);
    Context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, quota));
    constexpr uint64_t budget = 1 << 20;
    const ebi_rt_stack_config config{number(2), number(3), budget, budget,
                                     EBI_RT_STACK_MIN_RESERVE};
    assert(!ebi_rt_v1_stack_configure(ctx, &config));
#if TEST_VIEWS
    assert(!ebi_rt_v1_view_set_quota(ctx, quota));
#endif

    // Keep every old result slot alive so a stale continuation write is visible.
    using Slot = std::array<uint32_t, 3>;
    constexpr Slot clean{41, marker, 42};
    std::deque<Slot> slots{clean};
    auto status = ebi_6_launch_main_0(&slots.back()[1], ctx);
    uint64_t saved = 0;
    while (status == EBI_RESUME_WAITING) {
        assert(slots.back() == clean);
        uint32_t kind{};
        ebi_rt_mailbox_stats mail{};
        assert(!ebi_rt_v1_pending_kind(&kind, ctx));
        assert(kind == EBI_RT_PENDING_YIELD || kind == EBI_RT_PENDING_RECEIVE);
        assert(!ebi_rt_v1_mailbox_stats(&mail, ctx) && mail.pending == 1);
        ebi_rt_frame_stats frame{};
        assert(!mail.saved_bytes && !ebi_rt_v1_frame_stats(&frame, ctx));
        assert(frame.frames && frame.used_bytes >= 16 * frame.frames);
        if (mail.suspensions != saved) {
            ++saved;
            assert(mail.suspensions == saved && mail.resumes + 1 == saved);
            if (saved == cancel)
                break;
#if TEST_VIEWS
            ebi_rt_view_stats view{};
            assert(!ebi_rt_v1_view_stats(&view, ctx));
            if (view.roots)
                assert(!ebi_rt_v1_view_collect(ctx));
#endif
        }
        if (kind == EBI_RT_PENDING_RECEIVE)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        slots.push_back(clean);
        status = ebi_rt_v1_resume(&slots.back()[1], ctx);
    }
    assert(!ebi_rt_v1_context_exit(ctx));
    std::cout << "status=" << status;
    if (!status) {
        std::cout << " value=" << slots.back()[1];
        slots.back()[1] = marker;
    }
    uint32_t again = marker;
    assert(ebi_rt_v1_resume(&again, ctx) == EBI_RESUME_CLOSED && again == marker);
    for (const auto& slot : slots)
        assert(slot == clean);
    counters(ctx);
    ebi_rt_v1_context_destroy(ctx);
}
