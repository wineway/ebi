#include "../llvm_frames.hpp"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <cassert>
#include <cstdlib>
#include <memory>

using Context = ebi_rt_context;
extern "C" {
extern int fail_new;
int32_t ebi_8_resident_prime_0(uint8_t*, Context*);
int32_t ebi_8_resident_run_2(uint16_t*, Context*, uint8_t, uint8_t);
int32_t ebi_8_resident_deep_1(uint16_t*, Context*, uint8_t);
}

namespace {
constexpr uint16_t sentinel = 0xfefe;
constexpr int32_t waiting = EBI_RESUME_WAITING;

// The wrapper consumes this marker on the first new or new[]. Check it
// even on success, so falling back after a failed allocation cannot pass.
template <typename F>
void withoutAllocation(F body) {
    fail_new = 3;
    body();
    assert(fail_new == 3);
    fail_new = 0;
}

void twoChildren(Context* ctx) {
    uint16_t result = sentinel;
    const auto initial = frameStats(ctx);
    withoutAllocation([&] { assert(ebi_8_resident_run_2(&result, ctx, 5, 9) == waiting); });
    for (unsigned i = 0; i != 2; ++i) {
        const auto parked = parkedFrames(ctx, 3);
        assert(parked.allocations == initial.allocations && result == sentinel);
        // Enter a selective receive and then poll it with no matching atom.
        withoutAllocation([&] {
            assert(ebi_rt_v1_resume(&result, ctx) == waiting);
            assert(ebi_rt_v1_resume(&result, ctx) == waiting);
        });
        assert(sameFrameStats(parked, parkedFrames(ctx, 3)) && result == sentinel);
        assert(!ebi_rt_v1_send_atom(ctx, "go"));
        // The first completion immediately invokes another child in the
        // same parent frame. Its new link must survive the old completion.
        withoutAllocation([&] { assert(ebi_rt_v1_resume(&result, ctx) == (i ? 0 : waiting)); });
    }
    const auto end = frameStats(ctx);
    assert(result == 42 && end.frames == 0 && end.used_bytes == 0);
    assert(end.pushes == initial.pushes + 5 && end.pops == end.pushes);
}

void deep(Context* ctx, uint64_t peak, bool cancel) {
    uint16_t value = sentinel;
    assert(ebi_8_resident_deep_1(&value, ctx, 11) == waiting && value == sentinel);
    auto f = parkedFrames(ctx, DEPTH + 1);
    assert(f.used_bytes == peak && f.peak_bytes == peak && f.allocations == 2);
    if (cancel) {
        assert(!ebi_rt_v1_context_exit(ctx));
        assert(frameStats(ctx).exit_reclaims == DEPTH + 1 && value == sentinel);
    } else {
        assert(!ebi_rt_v1_resume(&value, ctx) && value == 11 + DEPTH);
    }
    f = frameStats(ctx);
    assert(!f.used_bytes && !f.frames && f.pushes == f.pops);
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 2);
    const uint64_t peak = std::strtoull(argv[1], nullptr, 10);
    Context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0));
    std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> owner(ctx,
                                                                         ebi_rt_v1_context_destroy);
    const ebi_rt_stack_config config{};
    assert(!ebi_rt_v1_stack_configure(ctx, &config));
    uint8_t byte = 255;
#ifdef EBI_RT_TESTING
    assert(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_FRAME_GROW, EBI_RT_ENOMEM));
    assert(ebi_8_resident_prime_0(&byte, ctx) == EBI_RESUME_SYSTEM_LIMIT && byte == 255);
    assert(!frameStats(ctx).pushes && !frameStats(ctx).allocations);
#endif
    assert(ebi_8_resident_prime_0(&byte, ctx) == waiting && byte == 255);
    assert(parkedFrames(ctx, 1).used_bytes == 16);
    withoutAllocation([&] { assert(!ebi_rt_v1_resume(&byte, ctx) && byte == 7); });
    twoChildren(ctx);
#ifdef EBI_RT_TESTING
    // Only the first segment is available. Fail a child expansion after
    // several successful parent reservations. No child wait may be published.
    uint16_t failed = sentinel;
    auto before = frameStats(ctx);
    assert(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_FRAME_GROW, EBI_RT_SYSTEM_LIMIT));
    assert(ebi_8_resident_deep_1(&failed, ctx, 11) == EBI_RESUME_SYSTEM_LIMIT &&
           failed == sentinel);
    auto after = frameStats(ctx);
    assert(!after.frames && !after.used_bytes && after.pushes == after.pops);
    assert(after.pushes > before.pushes + 1 && after.allocations == 1 && !after.exit_reclaims);
    ebi_rt_mailbox_stats mailbox{};
    assert(!ebi_rt_v1_mailbox_stats(&mailbox, ctx) && !mailbox.pending && mailbox.suspensions == 5);
#endif
    deep(ctx, peak, false);
    withoutAllocation([&] { deep(ctx, peak, false); });
    deep(ctx, peak, true);
    ebi_rt_stack_stats user{};
    assert(!ebi_rt_v1_stack_stats(&user, ctx));
    assert(!user.quota && !user.peak_bytes && !user.limit_failures);
}
