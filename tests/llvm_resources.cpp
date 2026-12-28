// Exercise the exact Ebi objects. The driver only prepares caller-owned data,
// injects faults at the runtime ABI and checks outputs and resource counters.
#include "llvm_frames.hpp"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using Ctx = ebi_rt_context;
using Binary = ebi_rt_binary;
using Handle = ebi_rt_handle;
using Status = uint32_t;

extern "C" {
Status ebi_6_packet_preview_1(Binary*, Ctx*, const uint8_t*, uint64_t);
Status ebi_6_packet_encode_binary_1(Binary*, Ctx*, const uint8_t*, uint64_t);
Status ebi_9_certified_main_0(Binary*, Ctx*);
Status ebi_5_owned_pass_1(Handle*, Ctx*, Handle);
Status ebi_5_owned_choose_2(Handle*, Ctx*, Handle, Handle);
Status ebi_5_owned_copy_1(Binary*, Ctx*, const uint8_t*, uint64_t);
Status ebi_5_owned_fail_1(void*, Ctx*, uint32_t);
Status ebi_5_owned_wide_quotient_2(__int128*, Ctx*, __int128, __int128);
Status ebi_5_owned_wide_remainder_2(__int128*, Ctx*, __int128, __int128);
Status ebi_5_owned_early_0(void*, Ctx*);
Status ebi_5_owned_held_0(void*, Ctx*);
Status ebi_5_owned_loop_1(void*, Ctx*, uint32_t);
Status ebi_5_owned_drop_2(int32_t*, Ctx*, uint32_t, int32_t);
Status ebi_5_owned_prepare_1(void*, Ctx*, uint32_t);
Status ebi_5_owned_bounds_1(void*, Ctx*, const uint8_t*, uint64_t);
Status ebi_5_owned_huge_0(void*, Ctx*);
Status ebi_10_owned_wait_run_2(uint8_t*, Ctx*, Handle, Handle);
Status ebi_12_arena_checks_snapshot_1(Binary*, Ctx*, const uint8_t*, uint64_t);
Status ebi_12_arena_checks_retry_0(Binary*, Ctx*);
Status ebi_12_arena_checks_exhausted_0(void*, Ctx*);
Status ebi_12_arena_checks_fail_1(void*, Ctx*, uint32_t);
Status ebi_12_arena_checks_limit_1(void*, Ctx*, uint32_t);
}

namespace {
void check(bool condition, const std::string& label) {
    if (!condition)
        throw std::runtime_error(label);
}

struct Execution {
    Ctx* context{};
    explicit Execution(uint64_t quota = 16384, uint64_t max = 8192) {
        check(!ebi_rt_v1_context_create(&context, EBI_RT_ABI_V1, quota, max), "context");
    }
    ~Execution() { ebi_rt_v1_context_destroy(context); }
    operator Ctx*() const { return context; }
    ebi_rt_stats counters() const {
        ebi_rt_stats stats{};
        check(!ebi_rt_v1_stats(&stats, context), "stats");
        return stats;
    }
    void finish(const std::string& label, uint64_t allocations, uint64_t drops, uint64_t frees,
                uint64_t freezes, uint64_t snapshots = 0, uint64_t closes = 0) const {
        const auto s = counters();
        check(!s.charged_bytes && !s.live_handles && !s.active_blocks && !s.active_bytes,
              label + " leaked a resource before exit");
        check(s.allocations == allocations && s.releases == allocations, label + " storage");
        check(s.implicit_drops == drops && s.explicit_frees == frees && s.freezes == freezes &&
                  s.snapshots == snapshots && s.arena_closes == closes,
              label + " disposition");
        std::cout << label << ' ' << s.allocations << ' ' << s.releases << ' ' << s.implicit_drops
                  << ' ' << s.explicit_frees << ' ' << s.freezes << ' ' << s.snapshots << ' '
                  << s.zeroed_bytes << ' ' << s.copied_bytes << ' ' << s.chunks << ' '
                  << s.arena_closes << '\n';
    }
};

void acceptedOwners(bool failGrowth) {
    Execution run(2, 1);
    Handle a{}, b{};
    check(!ebi_rt_v1_alloc(&a, run, 1) && !ebi_rt_v1_alloc(&b, run, 1), "prepare owners");
    // Checked probes run inside a process interval supplied by the host.
    check(!ebi_rt_v1_process_enter(run), "enter checked call");
#ifdef EBI_RT_TESTING
    if (failGrowth)
        check(!ebi_rt_test_fail_next(run, EBI_RT_TEST_FRAME_GROW, EBI_RT_ENOMEM), "frame fault");
#endif
    uint8_t result = 255;
    const auto code = ebi_10_owned_wait_run_2(&result, run, a, b);
    check(!ebi_rt_v1_process_leave(run) && result == 255, "first output untouched");
    if (failGrowth) {
        ebi_rt_mailbox_stats mailbox{};
        check(code == EBI_RESUME_SYSTEM_LIMIT && !releasedFrames(run).pushes &&
                  !ebi_rt_v1_mailbox_stats(&mailbox, run) && !mailbox.suspensions,
              "failed entry published a wait");
        run.finish("owned-frame-failure", 2, 2, 0, 0);
        return;
    }
    check(code == EBI_RESUME_WAITING && parkedFrames(run, 1).used_bytes == 32 &&
              run.counters().live_handles == 2,
          "wait lost owners");
    uint8_t resumed = 255;
    check(!ebi_rt_v1_resume(&resumed, run) && resumed == 7 && result == 255 &&
              releasedFrames(run).pops == 1,
          "resume did not release owners");
    run.finish("owned-frame-complete", 2, 0, 2, 0);
}

void packets() {
    for (size_t n : {0, 1, 16, 255, 256, 257, 4096}) {
        std::vector<uint8_t> input(n);
        for (size_t i = 0; i < n; ++i)
            input[i] = uint8_t(i * 17 + 5);
        for (const auto& [name, operation] :
             std::array{std::pair{"preview", &ebi_6_packet_preview_1},
                        std::pair{"freeze", &ebi_6_packet_encode_binary_1},
                        std::pair{"copy", &ebi_5_owned_copy_1}}) {
            Execution run;
            Binary out{};
            const auto label = std::string(name) + "-" + std::to_string(n);
            check(operation(&out, run, input.data(), n) == 0, label + " status");
            const bool preview = operation == ebi_6_packet_preview_1;
            const bool copy = operation == ebi_5_owned_copy_1;
            size_t expected = preview ? std::min<size_t>(n, 16) : n;
            check(out.size == expected &&
                      (!n || (out.data && out.data != input.data() &&
                              std::equal(input.begin(), input.begin() + expected, out.data))),
                  label + " bytes");
            check(run.counters().copied_bytes == n + expected + (copy ? n : 0), label + " copies");
            run.finish(label, copy ? 2 : 1, copy, preview, !preview, 1);
            ebi_rt_v1_release_binary(&out);
        }
    }
}

void errors(Status enomem, Status systemLimit, Status bounds, Status huge) {
    const uint8_t data[]{8, 4, 1};
#ifdef EBI_RT_TESTING
    auto fail = [&](const char* name, auto fn, unsigned point, int fault, Status status,
                    unsigned allocated, unsigned dropped, unsigned frozen) {
        Execution run;
        check(!ebi_rt_test_fail_next(run, point, fault), "inject");
        Binary result{nullptr, 777};
        check(fn(&result, run, data, 3) == status && !result.data && result.size == 777, name);
        run.finish(name, allocated, dropped, 0, frozen);
    };
    fail("oom", ebi_6_packet_preview_1, EBI_RT_TEST_ALLOC, EBI_RT_ENOMEM, enomem, 0, 0, 0);
    fail("publish-failed", ebi_6_packet_preview_1, EBI_RT_TEST_PUBLISH, EBI_RT_ENOMEM, enomem, 1, 0,
         0);
    fail("write-trap", ebi_6_packet_preview_1, EBI_RT_TEST_WRITE, EBI_RT_TRAP, 7, 1, 1, 0);
    fail("read-trap", ebi_6_packet_preview_1, EBI_RT_TEST_READ, EBI_RT_TRAP, 7, 1, 1, 0);
    fail("copy-trap", ebi_5_owned_copy_1, EBI_RT_TEST_COPY, EBI_RT_TRAP, 7, 2, 2, 0);
    fail("freeze-trap", ebi_6_packet_encode_binary_1, EBI_RT_TEST_FREEZE, EBI_RT_TRAP, 7, 1, 0, 1);
#endif
    {
        Execution run(2);
        Binary result{nullptr, 777};
        check(ebi_6_packet_preview_1(&result, run, data, 3) == enomem && !result.data &&
                  result.size == 777,
              "quota refusal");
        run.finish("quota", 0, 0, 0, 0);
    }
    {
        Execution run(10, 2);
        Binary result{nullptr, 777};
        check(ebi_6_packet_preview_1(&result, run, data, 3) == systemLimit && result.size == 777,
              "limit after allocation");
        run.finish("system-limit", 0, 0, 0, 0);
    }
    {
        Execution run;
        uint8_t result = 199;
        check(ebi_5_owned_bounds_1(&result, run, data, 3) == bounds && result == 199, "bounds");
        run.finish("bounds", 1, 1, 0, 0);
    }
    {
        Execution run;
        uint8_t result = 199;
        check(ebi_5_owned_huge_0(&result, run) == huge && result == 199, "wide size");
        run.finish("wide-size", 0, 0, 0, 0);
    }
}

void scopes() {
    {
        Execution run(2);
        Binary out{};
        check(!ebi_9_certified_main_0(&out, run) && out.size == 1 && out.data[0] == 90,
              "wrong owner reached caller");
        check(run.counters().copied_bytes == 3, "two writes and one freeze");
        ebi_rt_v1_release_binary(&out);
        run.finish("certified", 2, 0, 1, 1, 1);
    }
    {
        Execution run;
        Handle a{}, b{}, result{};
        check(!ebi_rt_v1_alloc(&a, run, 1) && !ebi_rt_v1_alloc(&b, run, 1), "allocate inputs");
        const auto before = run.counters();
        check(!ebi_5_owned_pass_1(&result, run, b) && result == b, "identity");
        const auto after = run.counters();
        check(before.allocations == after.allocations && before.releases == after.releases &&
                  before.copied_bytes == after.copied_bytes,
              "direct handoff");
        check(!ebi_5_owned_choose_2(&result, run, a, b) && result == b, "second");
        check(ebi_rt_v1_free(run, a) == EBI_RT_CLOSED && !ebi_rt_v1_free(run, result),
              "return origin");
        run.finish("transfer", 2, 1, 1, 0);
    }
    std::array<uint64_t, 2> out{};
    {
        Execution run(1);
        check(ebi_5_owned_early_0(&out, run) == 0, "discard before next allocation");
        run.finish("discard", 2, 1, 1, 0);
    }
    {
        Execution run(1);
        check(ebi_5_owned_held_0(&out, run) == 3, "retained match");
        run.finish("retain", 1, 1, 0, 0);
    }
    {
        Execution run(1);
        check(ebi_5_owned_loop_1(&out, run, 100000) == 0, "tail loop");
        run.finish("tail", 100000, 100000, 0, 0);
    }
    {
        Execution run;
        check(ebi_5_owned_fail_1(&out, run, 0) == 1, "division");
        run.finish("arithmetic", 1, 1, 0, 0);
    }
    for (int divisor : {0, -1}) {
        Execution run(1);
        __int128 result = 97;
        auto status = ebi_5_owned_wide_quotient_2(&result, run,
                                                  std::numeric_limits<__int128>::min(), divisor);
        check(status == (divisor ? 4 : 1) && result == 97, "wide quotient failure");
        run.finish("quotient-" + std::to_string(divisor), 1, 1, 0, 0);
    }
    for (int divisor : {0, -7}) {
        Execution run(1);
        __int128 result = 97;
        auto status = ebi_5_owned_wide_remainder_2(&result, run,
                                                   std::numeric_limits<__int128>::min(), divisor);
        check(divisor ? !status && result == 4 : status == 1 && result == 97, "wide remainder");
        run.finish("remainder-" + std::to_string(divisor), 1, 1, 0, 0);
    }
    for (int32_t divisor : {0, 3}) {
        Execution run(1);
        int32_t result = -1;
        auto status = ebi_5_owned_drop_2(&result, run, 100'000, divisor);
        check(divisor ? !status && result == 3 : status == 1 && result == -1,
              "mutual tail transfer or argument failure");
        unsigned count = divisor ? 100'000 : 1;
        run.finish("tail-drop-" + std::to_string(divisor), count, count, 0, 0);
    }
    for (uint32_t divisor : {0, 1}) {
        Execution run;
        check(ebi_5_owned_prepare_1(&out, run, divisor) == 1 - divisor, "argument preparation");
        run.finish("prepare-" + std::to_string(divisor), 1, 1 - divisor, divisor, 0);
    }
}
void arenas(Status bounds, Status enomem, Status limit) {
    for (unsigned n : {0, 1, 64, 65}) {
        Execution run;
        Binary result{nullptr, 777};
        std::vector<uint8_t> input(n, 83);
        auto status = ebi_12_arena_checks_snapshot_1(&result, run, input.data(), n);
        auto label = "arena-snapshot-" + std::to_string(n);
        if (n > 64) {
            check(status == bounds && result.size == 777, label);
        } else {
            check(status == 0 && result.size == n &&
                      (!n || std::equal(input.begin(), input.end(), result.data)),
                  label);
            ebi_rt_v1_release_binary(&result);
        }
        run.finish(label, 1, 0, 0, 0, n <= 64, 1);
    }
    {
        Execution run;
        Binary out{};
        check(!ebi_12_arena_checks_retry_0(&out, run) && out.size == 2 && out.data[0] == 5 &&
                  out.data[1] == 9,
              "arena failed to preserve cursor");
        ebi_rt_v1_release_binary(&out);
        run.finish("arena-retry", 1, 0, 0, 0, 1, 1);
    }
    std::array<uint64_t, 2> out{};
    {
        Execution run;
        check(ebi_12_arena_checks_exhausted_0(&out, run) == 3, "arena failed match");
        run.finish("arena-match", 1, 0, 0, 0, 0, 1);
    }
    {
        Execution run;
        check(ebi_12_arena_checks_fail_1(&out, run, 0) == 1, "arena arithmetic");
        run.finish("arena-arithmetic", 1, 0, 0, 0, 0, 1);
    }
#ifdef EBI_RT_TESTING
    {
        Execution run;
        check(!ebi_rt_test_fail_next(run, EBI_RT_TEST_ARENA_ALLOC, EBI_RT_TRAP), "arena inject");
        check(ebi_12_arena_checks_fail_1(&out, run, 1) == 7, "arena child trap");
        run.finish("arena-child-trap", 1, 0, 0, 0, 0, 1);
    }
#endif
    {
        Execution run(2, 4);
        check(ebi_12_arena_checks_limit_1(&out, run, 3) == enomem, "arena quota");
        check(ebi_12_arena_checks_limit_1(&out, run, 5) == limit, "arena size limit");
        run.finish("arena-no-entry", 0, 0, 0, 0);
    }
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 8)
        return 2;
    packets();
    acceptedOwners(false);
#ifdef EBI_RT_TESTING
    acceptedOwners(true);
#endif
    errors(std::stoul(argv[1]), std::stoul(argv[2]), std::stoul(argv[3]), std::stoul(argv[4]));
    scopes();
    arenas(std::stoul(argv[5]), std::stoul(argv[6]), std::stoul(argv[7]));
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
