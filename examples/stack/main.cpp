#include "ebi_mailbox.h"

#include <cstdio>
#include <memory>
#include <thread>

// See worker.abi.json for this module's Ebi entry signature and status codes.
extern "C" int32_t ebi_6_worker_wait_sum_2(uint16_t*, ebi_rt_context*, uint8_t, uint8_t);

static bool run(ebi_rt_stack_mode mode) {
    ebi_rt_context* ctx = nullptr;
    if (ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 1024, 1024) != EBI_RT_OK)
        return false;
    std::unique_ptr<ebi_rt_context, decltype(&ebi_rt_v1_context_destroy)> process(
        ctx, ebi_rt_v1_context_destroy);
    const ebi_rt_stack_config config{64, mode, 65536, 1000, EBI_RT_STACK_MIN_RESERVE};
    if (ebi_rt_v1_stack_configure(ctx, &config) != EBI_RT_OK)
        return false;

    // The first output slot may go out of scope while the process waits.
    {
        uint16_t first = UINT16_MAX;
        if (ebi_6_worker_wait_sum_2(&first, ctx, 1, 2) != EBI_RESUME_WAITING || first != UINT16_MAX)
            return false;
    }
    ebi_rt_stack_stats parked{};
    if (ebi_rt_v1_stack_stats(&parked, ctx) != EBI_RT_OK || parked.process_bytes != 2 ||
        parked.native_bytes != 0 || parked.sync_depth != 0)
        return false;

    if (ebi_rt_v1_send_atom(ctx, "other") != EBI_RT_OK ||
        ebi_rt_v1_send_atom(ctx, "ready") != EBI_RT_OK)
        return false;
    uint16_t result = UINT16_MAX;
    int32_t status = EBI_RESUME_WAITING;
    std::thread worker([&] { status = ebi_rt_v1_resume(&result, ctx); });
    worker.join();

    ebi_rt_stack_stats stats{};
    ebi_rt_mailbox_stats mailbox{};
    if (ebi_rt_v1_stack_stats(&stats, ctx) != EBI_RT_OK ||
        ebi_rt_v1_mailbox_stats(&mailbox, ctx) != EBI_RT_OK || status != 0 || result != 6 ||
        mailbox.queued != 1 || mailbox.pending || stats.used_bytes || stats.sync_depth ||
        stats.process_pushes + stats.native_pushes != 3 ||
        (mode != EBI_RT_MODE_NONPREEMPTIVE && stats.native_pushes))
        return false;
    std::printf("%s result=%u process=%llu native=%llu remaining=%llu\n",
                mode == EBI_RT_MODE_PREEMPTIVE ? "preemptive" : "nonpreemptive",
                static_cast<unsigned>(result),
                static_cast<unsigned long long>(stats.process_pushes),
                static_cast<unsigned long long>(stats.native_pushes),
                static_cast<unsigned long long>(stats.used_bytes));
    return true;
}

int main() {
    return run(EBI_RT_MODE_PREEMPTIVE) && run(EBI_RT_MODE_NONPREEMPTIVE) ? 0 : 1;
}
