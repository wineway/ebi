// The host supplies the messages. Both receive operations are in Ebi code.
#include "ebi_mailbox.h"

#include <cstdlib>
#include <iostream>

extern "C" int32_t ebi_8_retained_pair_0(uint8_t*, ebi_rt_context*);

static void check(bool ok) {
    if (!ok)
        std::exit(1);
}

int main() {
    for (uint64_t mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        constexpr uint64_t limit = 1 << 20;
        ebi_rt_context* ctx{};
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, limit) == EBI_RT_OK);
        ebi_rt_stack_config cfg{limit, mode, limit, limit, 0};
        check(ebi_rt_v1_stack_configure(ctx, &cfg) == EBI_RT_OK);
        auto send = [&](const char* tag) {
            check(ebi_rt_v1_send_atom(ctx, tag) == EBI_RT_OK);
        };
        auto pair = [&](uint8_t expected, uint64_t total, uint64_t timeouts) {
            uint8_t result = 255;
            check(ebi_8_retained_pair_0(&result, ctx) == 0 && result == expected);
            ebi_rt_mailbox_stats stats{};
            check(ebi_rt_v1_mailbox_stats(&stats, ctx) == EBI_RT_OK);
            check(stats.sends == total && stats.receives == total && stats.timeouts == timeouts);
            check(!stats.queued && !stats.pending && !stats.suspensions);
            std::cout << unsigned(result) << '\n';
        };
        send("zero");
        send("one");
        pair(1, 2, 0);
        send("one");
        send("zero");
        pair(0, 4, 0);
        send("one");
        pair(99, 5, 1);
        ebi_rt_v1_context_destroy(ctx);
    }
}
