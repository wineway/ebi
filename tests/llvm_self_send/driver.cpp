#include "../llvm_frames.hpp"

#include <cstdlib>
#include <iostream>
#include <thread>

using Context = ebi_rt_context;
using Status = int32_t;
using Number = __int128;

extern "C" {
Status ebi_12_plain_effect_main_0(Number*, Context*);
Status ebi_9_mail_loop_from_host_0(Number*, Context*);
Status ebi_9_mail_loop_from_second_0(Number*, Context*);
Status ebi_9_mail_loop_start_0(Number*, Context*);
Status ebi_9_mail_loop_switched_0(Number*, Context*);
Status ebi_9_mail_loop_marked_0(uint8_t*, Context*);
Status ebi_6_sender_send_0(uint8_t*, Context*);
}

static void check(bool valid, int line) {
    if (!valid) {
        std::cerr << "failed at line " << line << '\n';
        std::exit(1);
    }
}
#define CHECK(x) check((x), __LINE__)

static void run(uint64_t mode) {
    Context* ctx{};
    constexpr uint64_t limit = 1 << 20;
    CHECK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, limit) == EBI_RT_OK);
    ebi_rt_stack_config config{limit, mode, limit, limit, 0};
    CHECK(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    uint64_t peak{};
    auto state = [&](unsigned sends, unsigned receives, unsigned waits, bool pending = false) {
        ebi_rt_mailbox_stats m{};
        CHECK(ebi_rt_v1_mailbox_stats(&m, ctx) == EBI_RT_OK);
        CHECK(m.sends == sends && m.receives == receives && m.queued == sends - receives);
        CHECK(m.pending == pending && m.suspensions == waits && m.resumes + pending == waits);
        CHECK(!m.timeouts && !m.cancellations && !m.exit_discards);
        // Only the non-tail caller and its selected callback can be parked.
        auto f = pending ? parkedFrames(ctx, 2) : releasedFrames(ctx);
        if (receives && !peak)
            peak = f.peak_bytes;
        CHECK(f.peak_bytes == peak && f.used_bytes == (pending ? peak : 0));
        CHECK(f.allocations == unsigned(peak != 0));
    };
    constexpr Number untouched = 0x76543210;
    Number out = untouched;
    auto send = [&](const char* msg) {
        CHECK(ebi_rt_v1_send_atom(ctx, msg) == EBI_RT_OK);
    };
    auto resume = [&](const char* msg) {
        const auto before = parkedFrames(ctx, 2);
        std::thread sender([&] {
            send(msg);
            CHECK(ebi_rt_v1_resume(&out, ctx) == EBI_RESUME_NOT_OWNER);
        });
        sender.join();
        CHECK(out == untouched && sameFrameStats(before, parkedFrames(ctx, 2)));
        return ebi_rt_v1_resume(&out, ctx);
    };

    // A host sender cannot enter the process to impersonate self(), even
    // before the first owner entry.
    uint8_t result = 77;
    std::thread other([&] { CHECK(ebi_6_sender_send_0(&result, ctx) == EBI_RESUME_NOT_OWNER); });
    other.join();
    CHECK(result == 77);
    state(0, 0, 0);
    // Both reads complete synchronously, without any host sends.
    CHECK(ebi_12_plain_effect_main_0(&out, ctx) == 0 && out == -1);
    state(2, 2, 0);
    CHECK(peak && frameStats(ctx).pushes == 3);
    // Messages already queued by the host must win over the two self sends.
    send("one");
    CHECK(ebi_12_plain_effect_main_0(&out, ctx) == 0 && out == 1);
    state(5, 4, 0);
    // The other callback skips 'one' and selects five and two in that order.
    CHECK(ebi_9_mail_loop_switched_0(&out, ctx) == 0 && out == 3);
    state(7, 6, 0);
    out = untouched;
    CHECK(ebi_9_mail_loop_from_host_0(&out, ctx) == EBI_RESUME_WAITING && out == untouched);
    state(7, 7, 1, true);
    CHECK(resume("zero") == 0 && out == 1);
    state(8, 8, 1);

    out = untouched;
    CHECK(ebi_9_mail_loop_start_0(&out, ctx) == EBI_RESUME_WAITING && out == untouched);
    state(9, 9, 2, true);
    CHECK(resume("one") == 0 && out == -1);
    state(10, 10, 2);
    // Suspend on both calls and retain the first result through the second.
    out = untouched;
    CHECK(ebi_9_mail_loop_from_second_0(&out, ctx) == EBI_RESUME_WAITING && out == untouched);
    state(10, 10, 3, true);
    const auto first = frameStats(ctx);
    CHECK(resume("two") == EBI_RESUME_WAITING && out == untouched);
    state(11, 11, 4, true);
    const auto second = frameStats(ctx);
    CHECK(second.pops == first.pops + 1 && second.pushes == first.pushes + 1);
    CHECK(resume("five") == 0 && out == -3);
    state(12, 12, 4);

    result = 0;
    CHECK(ebi_9_mail_loop_marked_0(&result, ctx) == 0 && result == 1);
    state(13, 12, 4);
    // A module with no receive still needs a real mailbox and process context.
    result = 0;
    CHECK(ebi_6_sender_send_0(&result, ctx) == 0 && result == 1);
    state(14, 12, 4);
    CHECK(ebi_rt_v1_context_exit(ctx) == EBI_RT_OK);
    releasedFrames(ctx);
    result = 77;
    CHECK(ebi_6_sender_send_0(&result, ctx) == EBI_RESUME_CLOSED && result == 77);
    ebi_rt_v1_context_destroy(ctx);
    std::cout << mode << " -1 1 3 1 -1 -3 14 12 4 " << peak << '\n';
}

int main() {
    run(EBI_RT_MODE_PREEMPTIVE);
    run(EBI_RT_MODE_NONPREEMPTIVE);
}
