// Two overlapping process groups run the same Ebi code under different limits.
#include "ebi_processes.h"
#if TEST_VIEWS
#include "ebi_views.h"
#endif

#include <array>
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

using Context = ebi_rt_context;
extern "C" {
int32_t ebi_4_mail_main_0(uint32_t*, Context*);
int32_t __real_ebi_rt_v1_context_create(Context**, uint32_t, uint64_t, uint64_t);
int32_t __real_ebi_rt_v1_process_claim(uint32_t*, Context*);
int32_t __real_ebi_rt_v1_spawn(uint64_t*, Context*, const void*, uint64_t, ebi_rt_start_fn);
int32_t __real_ebi_rt_v1_process_enter(Context*);
int32_t __real_ebi_rt_v1_resume(void*, Context*);
int32_t __real_ebi_rt_v1_context_exit(Context*);
void __real_ebi_rt_v1_context_destroy(Context*);
}

namespace {
struct Member {
    char tag;
    uint32_t serial{};
    uint64_t pid{}, resumes{};
    bool started{}, exited{};
};

std::latch entered{2};
std::mutex lock;
std::set<uint32_t> claimed;
std::set<uint64_t> published;
thread_local std::map<Context*, Member> local;
thread_local Context* newest{};
thread_local uint32_t owner{};
thread_local uint64_t created{}, resumes{};
thread_local std::string order;

void publish(Context* ctx, uint64_t pid) {
    auto& member = local.at(ctx);
    assert(member.serial && (pid >> 32) == owner);
    assert(!member.pid && !member.started && !member.exited);
    member.pid = pid;
    std::lock_guard guard(lock);
    assert(published.insert(pid).second);
}

Member& running(Context* ctx) {
    auto& member = local.at(ctx);
    uint64_t pid{};
    assert(!ebi_rt_v1_self_pid(&pid, ctx) && pid == member.pid && !member.exited);
    return member;
}
} // namespace

// Every call, including a poll with no delivery, must stay on the thread
// that created its process context.
extern "C" int32_t __wrap_ebi_rt_v1_context_create(Context** out, uint32_t abi, uint64_t quota,
                                                   uint64_t limit) {
    auto status = __real_ebi_rt_v1_context_create(out, abi, quota, limit);
    if (!status) {
        newest = *out;
        assert(local.emplace(*out, Member{static_cast<char>('0' + ++created)}).second);
    }
    return status;
}

extern "C" int32_t __wrap_ebi_rt_v1_process_claim(uint32_t* serial, Context* ctx) {
    int32_t status = __real_ebi_rt_v1_process_claim(serial, ctx);
    if (!status) {
        auto& member = local.at(ctx);
        assert(*serial && !member.serial && !member.pid);
        member.serial = *serial;
        if (member.tag == '1')
            owner = *serial;
        std::lock_guard guard(lock);
        assert(claimed.insert(*serial).second);
    }
    return status;
}

extern "C" int32_t __wrap_ebi_rt_v1_spawn(uint64_t* out, Context* sender, const void* data,
                                          uint64_t size, ebi_rt_start_fn start) {
    assert(running(sender).started);
    auto before = created;
    auto status = __real_ebi_rt_v1_spawn(out, sender, data, size, start);
    assert(created == before + !status);
    if (!status)
        publish(newest, *out);
    return status;
}

extern "C" int32_t __wrap_ebi_rt_v1_process_enter(Context* ctx) {
    auto& member = running(ctx);
    assert(!member.started);
    member.started = true;
    order += member.tag;
    return __real_ebi_rt_v1_process_enter(ctx);
}

extern "C" int32_t __wrap_ebi_rt_v1_resume(void* out, Context* ctx) {
    auto& member = running(ctx);
    assert(member.started);
    auto status = __real_ebi_rt_v1_resume(out, ctx);
    ebi_rt_mailbox_stats mail{};
    assert(!ebi_rt_v1_mailbox_stats(&mail, ctx));
    if (mail.resumes == member.resumes) {
        assert(status == EBI_RESUME_WAITING);
    } else {
        assert(mail.resumes == member.resumes + 1);
        ++member.resumes;
        ++resumes;
        order += member.tag;
    }
    return status;
}

extern "C" int32_t __wrap_ebi_rt_v1_context_exit(Context* ctx) {
    auto& member = local.at(ctx);
    assert(member.pid && !member.exited);
    member.exited = true;
    return __real_ebi_rt_v1_context_exit(ctx);
}

extern "C" void __wrap_ebi_rt_v1_context_destroy(Context* ctx) {
    assert(local.at(ctx).exited && local.erase(ctx) == 1);
    __real_ebi_rt_v1_context_destroy(ctx);
}

namespace {
int32_t start(void* slot, Context* ctx) {
    uint64_t pid{};
    assert(!ebi_rt_v1_self_pid(&pid, ctx));
    publish(ctx, pid);
    entered.arrive_and_wait();
    return ebi_4_mail_main_0(static_cast<uint32_t*>(slot), ctx);
}

std::string run(uint64_t mode, const char* const* args) {
    auto number = [&](int i) {
        return std::strtoull(args[i], nullptr, 10);
    };
    constexpr uint64_t budget = 1 << 20;
    ebi_process_config config{
        number(0), {2, mode, budget, budget, EBI_RT_STACK_MIN_RESERVE}, number(1), number(2)};
    Context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, config.quota, config.quota));
    constexpr uint32_t marker = 0xbad0cafe;
    alignas(16) std::array<uint32_t, 9> out{};
    out.fill(marker);
    ebi_process_stats group{};
    assert(!ebi_process_v1_run(&out[4], sizeof(uint32_t), ctx, start, &config, &group));
    std::ostringstream row;
    row << "status=" << group.status << " order=" << order;
    if (!group.status) {
        row << " value=" << out[4];
        out[4] = marker;
    }
    for (auto word : out)
        assert(word == marker);

    assert(local.size() == 1 && local.at(ctx).exited);
    ebi_rt_stats heap{};
    ebi_rt_stack_stats stack{};
    ebi_rt_frame_stats frame{};
    ebi_rt_mailbox_stats mail{};
    assert(!ebi_rt_v1_stats(&heap, ctx) && !ebi_rt_v1_stack_stats(&stack, ctx));
    assert(!ebi_rt_v1_mailbox_stats(&mail, ctx));
    assert(!ebi_rt_v1_frame_stats(&frame, ctx));
    assert(!frame.used_bytes && !frame.frames && frame.pops == frame.pushes);
    assert(group.child_frame_pops == group.child_frame_pushes);
    assert(!group.child_suspensions || group.child_frame_peak_bytes >= 16);
    assert(!mail.suspensions || frame.peak_bytes >= 16);
    assert(bool(frame.exit_reclaims) == bool(mail.cancellations));
    assert(bool(group.child_frame_exit_reclaims) == bool(group.child_mailbox_cancellations));
    assert(created == 1 + group.spawned && resumes == mail.resumes + group.child_resumes);
    assert(order.size() == group.turns);
    assert(!heap.live_handles && !heap.charged_bytes && !heap.active_bytes && !heap.active_blocks);
    assert(!stack.used_bytes && !stack.frames && !stack.sync_depth && stack.mode == mode);
    assert(!stack.native_reserved && !stack.work_reserved);
    assert(!mail.queued && !mail.pending && !mail.saved_bytes);

#define COUNTER(source, prefix, field) row << " " prefix #field "=" << source.field
#define GROUP(field) COUNTER(group, "group_", field)
#define MAIL(field) COUNTER(mail, "mailbox_", field)
    GROUP(status);
    GROUP(spawned);
    GROUP(completed);
    GROUP(failed);
    GROUP(stopped);
    GROUP(peak);
    GROUP(sent);
    GROUP(discarded);
    GROUP(turns);
    GROUP(child_allocations);
    GROUP(child_releases);
    GROUP(child_exit_reclaims);
    GROUP(child_cell_exit_reclaims);
    GROUP(child_stack_exit_reclaims);
    GROUP(child_frame_pushes);
    GROUP(child_frame_pops);
    GROUP(child_frame_exit_reclaims);
    GROUP(child_frame_peak_bytes);
    GROUP(child_mailbox_cancellations);
    GROUP(child_mailbox_exit_discards);
    GROUP(child_suspensions);
    GROUP(child_resumes);
    GROUP(child_view_collections);
    GROUP(child_view_reclaimed_objects);
    MAIL(sends);
    MAIL(receives);
    MAIL(timeouts);
    MAIL(suspensions);
    MAIL(resumes);
    MAIL(cancellations);
    MAIL(exit_discards);
    COUNTER(heap, "", quota);
    COUNTER(heap, "", allocations);
    COUNTER(heap, "", releases);
    COUNTER(heap, "", exit_reclaims);
    COUNTER(heap, "", implicit_drops);
    COUNTER(heap, "", explicit_frees);
    COUNTER(stack, "stack_", mode);
    COUNTER(stack, "stack_", quota);
    COUNTER(frame, "frame_", frames);
    COUNTER(frame, "frame_", used_bytes);
    COUNTER(frame, "frame_", pushes);
    COUNTER(frame, "frame_", pops);
    COUNTER(frame, "frame_", exit_reclaims);
    COUNTER(frame, "frame_", peak_bytes);
#if TEST_VIEWS
    ebi_rt_view_stats view{};
    assert(!ebi_rt_v1_view_stats(&view, ctx));
    assert(!view.objects && !view.roots && !view.pins && !view.active_bytes);
    COUNTER(view, "view_", collections);
    COUNTER(view, "view_", moved_bytes);
    COUNTER(view, "view_", reclaimed_objects);
#endif
    ebi_rt_v1_context_destroy(ctx);
    assert(local.empty());
    return row.str();
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 7);
    std::string cooperative;
    std::thread thread([&] { cooperative = run(EBI_RT_MODE_NONPREEMPTIVE, argv + 1); });
    auto conservative = run(EBI_RT_MODE_UNKNOWN, argv + 4);
    thread.join();
    std::cout << cooperative << '\n' << conservative << '\n';
}
