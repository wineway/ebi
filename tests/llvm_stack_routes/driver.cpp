#include "ebi_mailbox.h"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <source_location>
#include <thread>

using Context = ebi_rt_context;
extern "C" {
int32_t ebi_7_routing_sync_2(uint16_t*, Context*, uint8_t, uint8_t);
int32_t ebi_7_routing_before_2(uint16_t*, Context*, uint8_t, uint8_t);
int32_t ebi_7_routing_child_2(uint16_t*, Context*, uint8_t, uint8_t);
int32_t ebi_7_routing_parked_2(uint16_t*, Context*, uint8_t, uint8_t);
int32_t ebi_7_routing_loop_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_7_routing_deferred_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_7_routing_retained_2(uint16_t*, Context*, uint8_t, uint8_t);
}

static void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "stack route failed at line %u\n", where.line());
        std::abort();
    }
}

enum class Path { sync, yield, receive, invoke, deferred };

struct Policy {
    uint64_t mode, space, work;
    unsigned native; // Expected native slots per complete pair/2 call.
    uint64_t lastFallback{EBI_RT_FALLBACK_NONE};
    uint64_t reserve{EBI_RT_STACK_MIN_RESERVE};

    ebi_rt_stack_config config(unsigned quota) const { return {quota, mode, space, work, reserve}; }
};

static Context* process(const Policy& policy, unsigned quota) {
    Context* ctx{};
    check(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0));
    auto config = policy.config(quota);
    check(!ebi_rt_v1_stack_configure(ctx, &config));
    return ctx;
}

static ebi_rt_stack_stats stats(Context* ctx, unsigned pending = 0, unsigned slots = 0) {
    ebi_rt_frame_stats f{};
    check(!ebi_rt_v1_frame_stats(&f, ctx) && f.frames == pending && f.pushes == f.pops + pending);
    check(bool(f.used_bytes) == bool(pending));
    ebi_rt_stack_stats s{};
    check(!ebi_rt_v1_stack_stats(&s, ctx) && s.frames == slots && s.used_bytes == 2 * slots);
    check(s.process_bytes == s.used_bytes && s.process_pushes == s.process_pops + slots);
    check(!s.native_bytes && !s.native_reserved && !s.work_reserved && !s.sync_depth &&
          s.native_pushes == s.native_pops && s.sync_entries == s.sync_leaves);
    return s;
}

// A full grant covers both reservations. If only leaf/2 fits, pair/2 uses
// the process stack and leaf/2 gets its own grant. A short quota rejects
// the second reservation after its placement has already been selected.
static void verify(const ebi_rt_stack_stats& before, const ebi_rt_stack_stats& after,
                   const Policy& policy, unsigned calls, bool limit = false, unsigned slots = 0) {
    const auto native = calls * policy.native - (limit && policy.native);
    check(after.native_pushes == before.native_pushes + native);
    check(after.process_pushes == before.process_pushes + slots + 2 * calls - native - limit);
    check(after.limit_failures == before.limit_failures + limit);
    check(after.sync_entries == before.sync_entries + (policy.native ? calls : 0));
    check(after.sync_fallbacks == before.sync_fallbacks + (2 - policy.native) * calls);
    check(!calls || after.last_fallback == policy.lastFallback);
}

static void exercise(const Policy& policy, unsigned quota) {
    auto* ctx = process(policy, quota);
    auto test = [&](auto entry, Path path, unsigned pairs) {
        const bool shortStack = quota < 4;
        auto before = stats(ctx);
        unsigned remaining = shortStack ? 1 : pairs;
        uint16_t initial = UINT16_MAX, result = UINT16_MAX;
        auto status = entry(&initial, ctx, 37, 45);
        if (path == Path::deferred || (path != Path::sync && !shortStack)) {
            check(status == EBI_RESUME_WAITING && initial == UINT16_MAX);
            auto waiting = stats(ctx, path == Path::invoke ? 2 : 1);
            verify(before, waiting, policy, pairs / 2);
            before = waiting;
            remaining -= pairs / 2;
            if (path == Path::receive || path == Path::invoke)
                check(!ebi_rt_v1_send_atom(ctx, "done"));
            status = ebi_rt_v1_resume(&result, ctx);
            check(initial == UINT16_MAX);
        } else {
            result = initial;
        }
        check(status == (shortStack ? EBI_RESUME_SYSTEM_LIMIT : 0));
        constexpr unsigned first = 82 + 82 / 37, second = 82 + 82 / 45;
        auto expected = pairs == 1 ? first : (first + second) * (pairs / 2);
        check(result == (shortStack ? UINT16_MAX : expected));
        verify(before, stats(ctx), policy, remaining, shortStack);
    };
    auto loop = [](auto entry) {
        return [entry](uint16_t* out, Context* context, uint8_t x, uint8_t y) {
            return entry(out, context, 100000, x, y);
        };
    };
    test(ebi_7_routing_sync_2, Path::sync, 1);
    test(ebi_7_routing_before_2, Path::yield, 2);
    test(ebi_7_routing_child_2, Path::receive, 2);
    test(ebi_7_routing_parked_2, Path::invoke, 4);
    test(loop(ebi_7_routing_loop_3), Path::sync, 1);
    test(loop(ebi_7_routing_deferred_3), Path::deferred, 1);
    ebi_rt_v1_context_destroy(ctx);
}

static void retained(const Policy& first, const Policy& second, int32_t expected) {
    auto* ctx = process(first, 6);
    const bool limit = expected == EBI_RESUME_SYSTEM_LIMIT;
    constexpr int32_t badarith = 1;
    uint16_t initial = UINT16_MAX, result = UINT16_MAX;
    auto start = stats(ctx);
    auto code = ebi_7_routing_retained_2(&initial, ctx, 37, expected == badarith ? 0 : 45);
    check(code == EBI_RESUME_WAITING && initial == UINT16_MAX);
    auto parked = stats(ctx, 1, 1);
    verify(start, parked, first, 1, false, 1);

    // Only the owner may change the next grant. The caller's two bytes
    // stay charged to the process while the fiber is parked.
    auto config = second.config(limit ? 5 : 6);
    std::thread other([&] {
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_NOT_OWNER);
        check(ebi_rt_v1_resume(&result, ctx) == EBI_RESUME_NOT_OWNER);
    });
    other.join();
    auto tooSmall = second.config(1);
    check(ebi_rt_v1_stack_configure(ctx, &tooSmall) == EBI_RT_BADARG);
    auto unchanged = stats(ctx, 1, 1);
    check(result == UINT16_MAX && unchanged.quota == 6 && unchanged.mode == first.mode &&
          unchanged.native_limit == first.space && unchanged.work_budget == first.work);
    check(!ebi_rt_v1_stack_configure(ctx, &config));
    check(ebi_rt_v1_resume(&result, ctx) == expected);
    check(initial == UINT16_MAX && result == (expected ? UINT16_MAX : 167));
    verify(parked, stats(ctx), second, 1, limit);
    ebi_rt_v1_context_destroy(ctx);
}

int main(int argc, char** argv) {
    check(argc == 5);
    auto value = [&](unsigned i) {
        return std::strtoull(argv[i], nullptr, 10);
    };
    auto inner = value(1), space = value(2), child = value(3), work = value(4);
    check(space > inner && inner && work > child && child);
    constexpr auto mode = EBI_RT_MODE_NONPREEMPTIVE;
    const Policy full{mode, space, work, 2};
    const Policy preempt{EBI_RT_MODE_PREEMPTIVE, space, work, 0, EBI_RT_FALLBACK_PREEMPTIVE};
    const Policy narrow{mode, inner, work, 1};
    const Policy denied{mode, space, child - 1, 0, EBI_RT_FALLBACK_BUDGET};
    for (auto policy : {full, preempt, narrow, denied, Policy{mode, space, child, 1},
                        Policy{mode, inner - 1, work, 0, EBI_RT_FALLBACK_LIMIT},
                        Policy{mode, space, work, 0, EBI_RT_FALLBACK_HEADROOM, UINT64_MAX}})
        for (unsigned quota : {3, 4})
            exercise(policy, quota);
    for (auto second : {full, preempt, narrow, denied})
        for (int32_t status : {0, 1, int(EBI_RESUME_SYSTEM_LIMIT)})
            retained(second.native ? preempt : full, second, status);
}
