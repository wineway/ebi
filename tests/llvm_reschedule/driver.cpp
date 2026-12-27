#include "../llvm_frames.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <source_location>
#include <thread>

using Context = ebi_rt_context;
extern "C" {
int32_t ebi_6_rounds_run_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_6_rounds_slot_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_6_rounds_step_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_6_rounds_pair_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_6_rounds_check_1(uint8_t*, Context*, uint8_t);
}

static void check(bool pass, std::source_location where = std::source_location::current()) {
    if (!pass) {
        std::fprintf(stderr, "reschedule failed at line %u\n", where.line());
        std::abort();
    }
}

static auto process(unsigned mode, unsigned quota) {
    Context* ctx{};
    check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0) == EBI_RT_OK);
    ebi_rt_stack_config cfg{quota, mode, 65536, 65536, EBI_RT_STACK_MIN_RESERVE};
    check(ebi_rt_v1_stack_configure(ctx, &cfg) == EBI_RT_OK);
    return std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)>(
        ctx, ebi_rt_v1_context_destroy);
}

static auto target(bool slot, bool mutual) {
    if (mutual)
        return slot ? ebi_6_rounds_pair_3 : ebi_6_rounds_step_3;
    return slot ? ebi_6_rounds_slot_3 : ebi_6_rounds_run_3;
}

static void rotate(unsigned mode, bool slot, bool mutual, unsigned rounds) {
    const unsigned quota = slot ? 4 : 2;
    auto owner = process(mode, quota);
    auto* ctx = owner.get();
    auto entry = target(slot, mutual);
    uint16_t result = UINT16_MAX;
    int32_t status = entry(&result, ctx, rounds, 1, 2);
    const auto initial = parkedFrames(ctx, 1u + slot);
    check(initial.allocations == 1 && initial.grows == 1);
    // Probe ownership at both ends of each half, even after many tail transfers.
    const unsigned middle = (rounds + 1) / 2;
    for (unsigned n = 0; n != rounds; ++n) {
        check(status == EBI_RESUME_WAITING && result == UINT16_MAX);
        if (n == 0 || n + 1 == middle || n == middle || n + 1 == rounds) {
            const auto before = parkedFrames(ctx, 1u + slot);
            check(before.used_bytes == initial.used_bytes &&
                  before.allocations == initial.allocations);
            std::thread other(
                [&] { check(ebi_rt_v1_resume(&result, ctx) == EBI_RESUME_NOT_OWNER); });
            other.join();
            check(result == UINT16_MAX && sameFrameStats(before, frameStats(ctx)));
            uint32_t kind = 0;
            ebi_rt_stack_stats parked{};
            check(ebi_rt_v1_pending_kind(&kind, ctx) == 0 && kind == EBI_RT_PENDING_YIELD);
            ebi_rt_mailbox_stats waiting{};
            check(ebi_rt_v1_mailbox_stats(&waiting, ctx) == 0 && waiting.pending == 1 &&
                  waiting.resumes == n && waiting.suspensions == n + 1 && !waiting.saved_bytes);
            check(ebi_rt_v1_stack_stats(&parked, ctx) == 0 && parked.used_bytes == quota &&
                  parked.frames == 1u + slot && !parked.native_bytes && !parked.sync_depth);
        }
        status = ebi_rt_v1_resume(&result, ctx);
    }
    check(status == 0 && result == ((rounds & 1) ? 513 : 258));
    ebi_rt_mailbox_stats mail{};
    ebi_rt_stack_stats stats{};
    check(ebi_rt_v1_mailbox_stats(&mail, ctx) == 0 && !mail.pending && !mail.saved_bytes &&
          mail.suspensions == rounds && mail.resumes == rounds && !mail.receives &&
          mail.timeouts == (mutual && slot ? rounds : 0));
    check(ebi_rt_v1_stack_stats(&stats, ctx) == 0 && !stats.used_bytes && !stats.frames &&
          !stats.native_pushes && !stats.sync_entries && !stats.sync_fallbacks &&
          stats.process_pushes == rounds + slot && stats.process_pops == stats.process_pushes &&
          stats.process_peak == quota && stats.process_allocations == stats.process_releases);
    auto frames = releasedFrames(ctx);
    check(frames.allocations == initial.allocations && frames.grows == initial.grows);
    std::printf("%u %u %u %u %u", mode, unsigned(slot), unsigned(mutual), rounds, unsigned(result));
    for (auto count : {mail.saved_bytes, mail.timeouts, mail.resumes, stats.process_pushes,
                       stats.peak_bytes, initial.used_bytes, frames.peak_bytes, frames.pushes,
                       frames.pops, frames.grows, frames.allocations})
        std::printf(" %llu", static_cast<unsigned long long>(count));
    std::puts("");
}

int main() {
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        for (bool slot : {false, true}) {
            for (bool mutual : {false, true}) {
                for (unsigned n : {1u, 10000u, 100000u})
                    rotate(mode, slot, mutual, n);
                auto shortStack = process(mode, slot ? 3 : 1);
                auto entry = target(slot, mutual);
                uint16_t out = UINT16_MAX;
                check(entry(&out, shortStack.get(), 10, 1, 2) == EBI_RESUME_SYSTEM_LIMIT);
                ebi_rt_stack_stats stats{};
                check(ebi_rt_v1_stack_stats(&stats, shortStack.get()) == 0 && !stats.used_bytes &&
                      stats.limit_failures == 1 && out == UINT16_MAX);
                releasedFrames(shortStack.get());
            }
        }
        for (unsigned char flag : {0, 1}) {
            auto owner = process(mode, 4);
            uint8_t out = UINT8_MAX;
            check(ebi_6_rounds_check_1(&out, owner.get(), flag) == EBI_RESUME_WAITING);
            parkedFrames(owner.get(), 2);
            check(out == UINT8_MAX);
            check(ebi_rt_v1_resume(&out, owner.get()) == (flag ? 0 : 3));
            check(out == (flag ? 7 : UINT8_MAX));
            releasedFrames(owner.get());
        }
    }
}
