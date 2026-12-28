#include "../llvm_frames.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>

using Byte = uint8_t;
using Word = __int128_t;
using Context = ebi_rt_context;
using Entry = int32_t(Word*, Context*, Byte, Byte);

extern "C" {
Entry ebi_6_resume_bound_2, ebi_6_resume_argument_2, ebi_6_resume_operand_2;
Entry ebi_6_resume_multiple_2, ebi_6_resume_nested_2, ebi_6_resume_discard_2;
Entry ebi_6_resume_chain_2, ebi_6_resume_chosen_2, ebi_6_resume_short_2;
Entry ebi_6_resume_decision_2, ebi_6_resume_protected_2, ebi_6_resume_pending_2;
Entry ebi_6_resume_receive_value_2, ebi_6_resume_resource_2, ebi_6_resume_fail_first_2;
Entry ebi_6_resume_fail_second_2, ebi_6_resume_skip_all_2;
Entry ebi_6_resume_joined_2, ebi_6_resume_tuple_value_2, ebi_6_resume_adjacent_2;
Entry ebi_6_resume_rethrow_2, ebi_6_resume_recovered_2;
Entry ebi_6_resume_reference_2, ebi_6_resume_closed_2;
Entry ebi_6_resume_branch_2, ebi_6_resume_alternatives_2;
int32_t __real_ebi_rt_v1_send_atom(Context*, const char*);
}

static std::string events;

extern "C" int32_t __wrap_ebi_rt_v1_send_atom(Context* ctx, const char* atom) {
    events += atom;
    return __real_ebi_rt_v1_send_atom(ctx, atom);
}

namespace {
constexpr Word untouched = (Word{0x1234} << 88) + 0xabcd;
constexpr uint64_t budget = 1 << 20;
unsigned trials;

void run(uint64_t mode, Entry* fn, Byte x, Byte d, std::string_view trace, unsigned waits,
         Word expected, int32_t status = 0, bool cancel = false,
         std::source_location caller = std::source_location::current()) {
    auto check = [&](bool condition, std::source_location at = std::source_location::current()) {
        if (!condition)
            throw std::runtime_error("case at line " + std::to_string(caller.line()) +
                                     " failed at line " + std::to_string(at.line()) +
                                     " with events " + events + " for " + std::to_string(x) + ", " +
                                     std::to_string(d));
    };
    Context* ctx{};
    check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 1, budget) == EBI_RT_OK);
    std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> owner(ctx,
                                                                         ebi_rt_v1_context_destroy);
    ebi_rt_stack_config config{64, mode, budget, budget, 0};
    check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    events.clear();
    Word slots[]{untouched, untouched, untouched, untouched};
    int32_t code = fn(slots, ctx, x, d);
    const bool resource = fn == ebi_6_resume_resource_2;
    const bool receive =
        fn == ebi_6_resume_receive_value_2 || (fn == ebi_6_resume_alternatives_2 && !d);
    for (unsigned i = 0; i < waits; ++i) {
        check(code == EBI_RESUME_WAITING && slots[i] == untouched);
        uint32_t kind{};
        check(!ebi_rt_v1_pending_kind(&kind, ctx));
        check(kind == (receive ? EBI_RT_PENDING_RECEIVE : EBI_RT_PENDING_YIELD));
        const bool child = fn == ebi_6_resume_chain_2 || fn == ebi_6_resume_rethrow_2 ||
                           fn == ebi_6_resume_recovered_2 ||
                           (fn == ebi_6_resume_branch_2 && d == 1);
        const unsigned depth = child ? 2 : 1;
        parkedFrames(ctx, depth);
        if (cancel) {
            check(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK);
            check(ebi_rt_v1_resume(slots + i + 1, ctx) == EBI_RESUME_CLOSED);
            check(slots[i + 1] == untouched && events == trace);
            releasedFrames(ctx, depth);
            ebi_rt_stats heap{};
            check(!ebi_rt_v1_stats(&heap, ctx) && !heap.live_handles &&
                  heap.exit_reclaims == unsigned(resource));
            ++trials;
            return;
        }
        if (receive)
            check(__real_ebi_rt_v1_send_atom(ctx, "go") == EBI_RT_OK);
        code = ebi_rt_v1_resume(slots + i + 1, ctx);
    }
    check(code == status && events == trace);
    for (unsigned i = 0; i < 4; ++i)
        check(slots[i] == (i == waits && !status ? expected : untouched));
    releasedFrames(ctx);
    ebi_rt_mailbox_stats mail{};
    check(!ebi_rt_v1_mailbox_stats(&mail, ctx));
    check(mail.resumes == waits && mail.suspensions == waits && !mail.saved_bytes &&
          !mail.cancellations && mail.receives == unsigned(receive) && mail.queued == trace.size());
    ebi_rt_stats heap{};
    check(!ebi_rt_v1_stats(&heap, ctx));
    check(!heap.live_handles && !heap.charged_bytes && !heap.exit_reclaims &&
          heap.allocations == heap.releases);
    check(heap.explicit_frees == (resource ? 2 : 0) &&
          heap.implicit_drops == (resource ? (d ? 1 : 2) : 0));
    ++trials;
}

void exercise(uint64_t mode, Byte x, Byte d) {
    run(mode, ebi_6_resume_bound_2, x, d, d ? "baen" : "bcaen", d ? 2 : 3, x + (d ? x / d : 99));
    run(mode, ebi_6_resume_argument_2, x, d, "lap", 1, 256 * x + d);
    run(mode, ebi_6_resume_reference_2, x, d, "lap", 1, 256 * x + d);
    run(mode, ebi_6_resume_closed_2, x, d, "", 1, (d ? x / d : 1) + 5);
    run(mode, ebi_6_resume_branch_2, x, d,
        d == 0   ? "lcan"
        : d == 1 ? "lboan"
                 : "loan",
        d <= 1, (d ? x + x : 7) + d);
    run(mode, ebi_6_resume_alternatives_2, x, d, "loa", 1, (d ? d : x) + 1 + x);
    run(mode, ebi_6_resume_operand_2, x, d, "l", 1, 1000 * x + (d ? 10 / d : 7));
    run(mode, ebi_6_resume_multiple_2, x, d, "lale", 2, 10 * x + d);
    run(mode, ebi_6_resume_nested_2, x, d, d ? "laen" : "lacen", d ? 1 : 2,
        2 * (d ? x + 10 / d : 13));
    run(mode, ebi_6_resume_discard_2, x, d, d ? "an" : "can", 1, x + d);
    run(mode, ebi_6_resume_chain_2, x, d, d ? "lba" : "lbca", 1, x + (d ? x / d : 7));
    run(mode, ebi_6_resume_chosen_2, x, d, d ? "n" : "lan", d ? 0 : 1, x + (d ? 4 : 1));
    run(mode, ebi_6_resume_short_2, x, d, d ? "la" : "", !!d, (!d || x) ? 1 : 2);
    int q = d ? x / d : 8;
    run(mode, ebi_6_resume_decision_2, x, d, q == 8 ? "c" : "", 1, q == 8 ? 4 : q + 1);
    run(mode, ebi_6_resume_protected_2, x, d, d ? "loa" : "lca", 1, (d ? x + x / d : 15) + d);
    run(mode, ebi_6_resume_pending_2, x, d, "a", 2, 0, d ? 2 : 1);
    run(mode, ebi_6_resume_receive_value_2, x, d, d ? "la" : "lca", 1, x + (d ? x / d : 7));
    run(mode, ebi_6_resume_resource_2, x, d, d ? "ban" : "bcan", 1, (d ? x / d : 19) + 1);
    run(mode, ebi_6_resume_fail_first_2, x, d, d ? "lca" : "lba", 0, d ? 2 : 1);
    run(mode, ebi_6_resume_fail_second_2, x, d, "llcan", 0, 9);
    run(mode, ebi_6_resume_skip_all_2, x, d, "c", 0, d + 7);
    run(mode, ebi_6_resume_joined_2, x, d, d ? "" : "a", !d, d ? 4 : 2 * x);
    run(mode, ebi_6_resume_tuple_value_2, x, d, "", 1, d ? x / d + x : 15);
    int p = d ? 10 / d : 3;
    run(mode, ebi_6_resume_adjacent_2, x, d, "", 2, x + (p ? 10 / p : 3));
    run(mode, ebi_6_resume_rethrow_2, x, d, d ? "lban" : "lbacn", 1, d ? x + x / d + 1 : 9);
    run(mode, ebi_6_resume_recovered_2, x, d, d ? "boa" : "bca", 1, x + (d ? x / d + 10 : 4));
}
} // namespace

int main() {
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        for (auto x : {0, 8, 42, 255})
            for (auto d : {0, 1, 2, 3, 255})
                exercise(mode, x, d);
        run(mode, ebi_6_resume_resource_2, 11, 0, "b", 1, 0, 0, true);
        run(mode, ebi_6_resume_chain_2, 11, 0, "lb", 1, 0, 0, true);
    }
    std::cout << trials << " native exception and cleanup checks\n";
}
