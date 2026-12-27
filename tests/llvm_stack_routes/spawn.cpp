// Every call to leaf/2 must use a fresh grant in its own process, including
// the calls made after the parent and the second child resume.
#include "ebi_processes.h"

#include <cassert>
#include <initializer_list>
#include <thread>

using Context = ebi_rt_context;
namespace {
struct Calls {
    Context* root{};
    Context* pending{};
    Context* granted{};
    std::thread::id owner = std::this_thread::get_id();
    uint64_t pids[4]{};
    unsigned probes{};
    unsigned leaves{};
    unsigned rootSlots{};
    unsigned childSlots{};
    unsigned nativeSlots{};
};
Calls calls;
} // namespace

extern "C" {
int32_t ebi_8_dispatch_main_0(uint32_t*, Context*);
int32_t __real_ebi_rt_v1_sync_enter(Context*, uint64_t, uint64_t);
int32_t __wrap_ebi_rt_v1_sync_enter(Context* ctx, uint64_t size, uint64_t work) {
    assert(std::this_thread::get_id() == calls.owner && !calls.pending && !calls.granted);
    assert(calls.probes < 4 && !ebi_rt_v1_self_pid(&calls.pids[calls.probes], ctx));
    calls.pending = ctx;
    ++calls.probes;
    auto status = __real_ebi_rt_v1_sync_enter(ctx, size, work);
    if (status == EBI_RT_OK)
        calls.granted = ctx;
    return status;
}

int32_t __real_ebi_rt_v1_sync_leave(Context*);
int32_t __wrap_ebi_rt_v1_sync_leave(Context* ctx) {
    assert(std::this_thread::get_id() == calls.owner && !calls.pending && calls.granted == ctx);
    calls.granted = nullptr;
    ++calls.leaves;
    return __real_ebi_rt_v1_sync_leave(ctx);
}

int32_t __real_ebi_rt_v1_stack_push(void**, Context*, uint64_t, uint64_t, void*);
int32_t __wrap_ebi_rt_v1_stack_push(void** out, Context* ctx, uint64_t size, uint64_t alignment,
                                    void* addr) {
    assert(std::this_thread::get_id() == calls.owner && calls.pending == ctx);
    assert(calls.granted == (addr ? ctx : nullptr));
    calls.pending = nullptr;
    if (ctx == calls.root)
        ++calls.rootSlots;
    else
        ++calls.childSlots;
    calls.nativeSlots += bool(addr);
    return __real_ebi_rt_v1_stack_push(out, ctx, size, alignment, addr);
}
}

static int32_t run(void* out, Context* ctx) {
    return ebi_8_dispatch_main_0(static_cast<uint32_t*>(out), ctx);
}

int main() {
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        calls = {};
        assert(!ebi_rt_v1_context_create(&calls.root, 1, 0, 0));
        ebi_process_config config{
            0, {2, mode, 1024 * 1024, 1024 * 1024, EBI_RT_STACK_MIN_RESERVE}, 0, 3};
        uint32_t result = 0;
        ebi_process_stats s{};
        assert(!ebi_process_v1_run(&result, sizeof(result), calls.root, run, &config, &s));
        assert(!s.status && result == 46 && s.spawned == 2 && s.completed == 2);
        assert(!s.stopped && !s.failed && s.child_suspensions == 1 && s.child_resumes == 1);
        assert(s.child_frame_pushes == 1 && s.child_frame_pops == 1 &&
               !s.child_frame_exit_reclaims && !s.child_stack_exit_reclaims);
        assert(calls.probes == 4 && calls.childSlots == 2 && calls.rootSlots == 2);
        auto [parent, first, second, resumed] = calls.pids;
        assert(parent == resumed && parent != first && parent != second && first != second);
        for (auto pid : calls.pids)
            assert((pid >> 32) == s.fiber);
        assert(calls.nativeSlots == (mode == EBI_RT_MODE_NONPREEMPTIVE ? 4u : 0u));
        assert(!calls.pending && !calls.granted && calls.leaves == calls.nativeSlots);
        ebi_rt_v1_context_destroy(calls.root);
    }
}
