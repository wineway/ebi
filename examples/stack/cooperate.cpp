#include "ebi_mailbox.h"

#include <cstdio>
#include <memory>

extern "C" int32_t ebi_9_cooperate_main_0(uint8_t*, ebi_rt_context*);

int main() {
    ebi_rt_context* ctx = nullptr;
    if (ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0) != EBI_RT_OK)
        return 1;
    std::unique_ptr<ebi_rt_context, decltype(&ebi_rt_v1_context_destroy)> process(
        ctx, ebi_rt_v1_context_destroy);
    uint8_t result = UINT8_MAX;
    int32_t status = ebi_9_cooperate_main_0(&result, ctx);
    for (unsigned i = 0; i != 2; ++i) {
        uint32_t kind{};
        if (status != EBI_RESUME_WAITING || result != UINT8_MAX ||
            ebi_rt_v1_pending_kind(&kind, ctx) != EBI_RT_OK || kind != EBI_RT_PENDING_YIELD)
            return 1;
        // The scheduler runs each turn on the system fiber that created the process.
        status = ebi_rt_v1_resume(&result, ctx);
    }
    ebi_rt_mailbox_stats stats{};
    if (status != 0 || result != 7 || ebi_rt_v1_mailbox_stats(&stats, ctx) != EBI_RT_OK ||
        stats.pending || stats.queued || stats.timeouts || stats.suspensions != 2 ||
        stats.resumes != 2)
        return 1;
    std::printf("%u\n", static_cast<unsigned>(result));
}
