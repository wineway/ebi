// Linux production-library stress probe. Link wrapping counts real pthread
// queries. No substitute attributes, clock thresholds or counter resets in
// the runtime are required.
#include "ebi_runtime.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <pthread.h>
#include <sys/resource.h>
#include <thread>
#include <ucontext.h>

namespace {
#define REQUIRE(expr)                                                                              \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #expr);                                     \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)
#define OK(expr) REQUIRE((expr) == EBI_RT_OK)
thread_local unsigned queries{};
using Context = ebi_rt_context;
} // namespace

extern "C" int __real_pthread_getattr_np(pthread_t, pthread_attr_t*);
extern "C" int __wrap_pthread_getattr_np(pthread_t thread, pthread_attr_t* attr) {
    ++queries;
    return __real_pthread_getattr_np(thread, attr);
}

namespace {
constexpr unsigned workerCalls = 25000;
constexpr unsigned mainCalls = 2000;

Context* makeContext() {
    Context* ctx{};
    OK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0));
    const ebi_rt_stack_config config{8, EBI_RT_MODE_NONPREEMPTIVE, UINT64_MAX, 1, 0};
    OK(ebi_rt_v1_stack_configure(ctx, &config));
    return ctx;
}

void repeat(Context* ctx, unsigned count) {
    alignas(8) uint8_t native[8];
    for (unsigned i = 0; i < count; ++i) {
        void* slot{};
        OK(ebi_rt_v1_process_enter(ctx));
        OK(ebi_rt_v1_sync_enter(ctx, 1024, 1));
        OK(ebi_rt_v1_stack_push(&slot, ctx, 8, 8, native));
        REQUIRE(slot == native);
        OK(ebi_rt_v1_stack_pop(ctx, slot));
        OK(ebi_rt_v1_sync_leave(ctx));
        OK(ebi_rt_v1_process_leave(ctx));
    }
    ebi_rt_stack_stats stats{};
    OK(ebi_rt_v1_stack_stats(&stats, ctx));
    REQUIRE(stats.native_pushes == stats.native_pops && stats.native_pushes >= count);
    REQUIRE(!stats.used_bytes && !stats.process_allocations && stats.native_peak == 8);
}

thread_local Context* current;
thread_local int32_t switched;
thread_local bool active;

void onAlternateStack() {
    if (active)
        REQUIRE(ebi_rt_v1_context_exit(current) == EBI_RT_NOT_OWNER);
    switched = active ? ebi_rt_v1_sync_leave(current) : ebi_rt_v1_sync_enter(current, 1024, 1);
}

void switchStacks(Context* ctx, bool duringGrant) {
    current = ctx;
    active = duringGrant;
    switched = EBI_RT_OK;
    constexpr size_t size = 256 * 1024;
    const auto alternate = std::make_unique<unsigned char[]>(size);
    ucontext_t original{}, temporary{};
    OK(getcontext(&temporary));
    temporary.uc_stack.ss_sp = alternate.get();
    temporary.uc_stack.ss_size = size;
    temporary.uc_link = &original;
    makecontext(&temporary, onAlternateStack, 0);
    if (active)
        OK(ebi_rt_v1_sync_enter(ctx, 1024, 1));
    OK(swapcontext(&original, &temporary));
    if (active) {
        REQUIRE(switched == EBI_RT_NOT_OWNER);
        OK(ebi_rt_v1_sync_leave(ctx));
    } else {
        REQUIRE(switched != EBI_RT_OK);
        ebi_rt_stack_stats s{};
        OK(ebi_rt_v1_stack_stats(&s, ctx));
        REQUIRE(s.last_fallback == EBI_RT_FALLBACK_UNAVAILABLE);
    }
    repeat(ctx, 1);
}

unsigned worker() {
    auto* ctx = makeContext();
    pthread_attr_t attr;
    size_t guard{};
    OK(__real_pthread_getattr_np(pthread_self(), &attr));
    OK(pthread_attr_getguardsize(&attr, &guard));
    OK(pthread_attr_destroy(&attr));
    const auto before = queries;
    repeat(ctx, workerCalls);
    const auto measured = queries - before;
    REQUIRE(measured == (guard ? 1u : workerCalls));
    switchStacks(ctx, true);
    switchStacks(ctx, false);
    ebi_rt_v1_context_destroy(ctx);
    return measured;
}

bool reduceLimit(Context* ctx) {
    struct rlimit original{};
    OK(getrlimit(RLIMIT_STACK, &original));
    if (original.rlim_cur <= EBI_RT_STACK_MIN_RESERVE)
        return false;
    // Only this isolated test process changes its own soft limit, and only
    // across a single entry attempt. The old soft and hard limits are restored.
    const struct rlimit reduced{EBI_RT_STACK_MIN_RESERVE, original.rlim_max};
    OK(setrlimit(RLIMIT_STACK, &reduced));
    const auto status = ebi_rt_v1_sync_enter(ctx, 1024, 1);
    OK(setrlimit(RLIMIT_STACK, &original));
    REQUIRE(status != EBI_RT_OK);
    repeat(ctx, 1);
    return true;
}
} // namespace

int main(int argc, char** argv) {
    REQUIRE(argc == 2);
    auto* ctx = makeContext();
    repeat(ctx, mainCalls);
    const auto mainQueries = queries;
    const auto reduced = reduceLimit(ctx);
    ebi_rt_v1_context_destroy(ctx);
    std::array<unsigned, 4> counts{};
    std::array<std::thread, 4> threads;
    for (size_t i = 0; i < threads.size(); ++i)
        threads[i] = std::thread([&, i] { counts[i] = worker(); });
    for (auto& thread : threads)
        thread.join();
    auto* report = std::fopen(argv[1], "w");
    REQUIRE(report);
    std::fprintf(
        report,
        R"({"main_calls":%u,"main_pthread_queries":%u,"lowered_limit":%s,"calls_per_worker":%u,"worker_pthread_queries":[%u,%u,%u,%u],"alternate_stack_rejections":8})",
        mainCalls, mainQueries, reduced ? "true" : "false", workerCalls, counts[0], counts[1],
        counts[2], counts[3]);
    REQUIRE(std::fclose(report) == 0);
    std::puts("PASS fixed worker bounds, alternate stacks and changing soft limit");
}
