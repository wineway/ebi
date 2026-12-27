#include "ebi_runtime.h"
#ifdef EBI_TEST_LLVM
#include "ebi_runtime_test.h"
#endif
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(condition)                                                                         \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "%s:%d: %s failed\n", __func__, __LINE__, #condition);                 \
            exit(EXIT_FAILURE);                                                                    \
        }                                                                                          \
    } while (0)
#define OK(call) REQUIRE((call) == EBI_RT_OK)

_Static_assert(sizeof(ebi_rt_handle) == 8, "V1 handles are i64");
_Static_assert(sizeof(ebi_rt_stats) == 16 * sizeof(uint64_t), "V1 statistic slots");
_Static_assert(sizeof(ebi_rt_stack_config) == 5 * sizeof(uint64_t), "V1 stack configuration");
_Static_assert(sizeof(ebi_rt_stack_stats) == 32 * sizeof(uint64_t), "V1 stack statistics");
_Static_assert(EBI_RT_OK == 0 && EBI_RT_ENOMEM == 1 && EBI_RT_SYSTEM_LIMIT == 2 &&
                   EBI_RT_BOUNDS == 3 && EBI_RT_BADARG == 4 && EBI_RT_NOT_OWNER == 5 &&
                   EBI_RT_CLOSED == 6 && EBI_RT_TRAP == 7 && EBI_RT_ABI_MISMATCH == 8 &&
                   EBI_RT_WAITING == 9,
               "V1 runtime status codes");

static void stack_abi(ebi_rt_context* ctx) {
    ebi_rt_stack_config config = {8, EBI_RT_MODE_PREEMPTIVE, 1024, 64, 0};
    ebi_rt_stack_stats stats;
    ebi_rt_binary saved = {0};
    const uint8_t input[] = {2, 3, 5, 7};
    void *first = NULL, *second = NULL, *old = (void*)&stats;
    OK(ebi_rt_v1_process_enter(ctx));
    OK(ebi_rt_v1_stack_configure(ctx, &config));
    REQUIRE(ebi_rt_v1_sync_enter(ctx, 1024, 64) != EBI_RT_OK);
    REQUIRE(ebi_rt_v1_sync_leave(ctx) == EBI_RT_BADARG);
    OK(ebi_rt_v1_stack_push(&first, ctx, 4, 4, NULL));
    OK(ebi_rt_v1_stack_push(&second, ctx, 4, 4, NULL));
    REQUIRE(ebi_rt_v1_stack_push(&old, ctx, 1, 1, NULL) == EBI_RT_SYSTEM_LIMIT);
    REQUIRE(old == &stats);
    OK(ebi_rt_v1_stack_write(ctx, first, 0, input, sizeof(input)));
    OK(ebi_rt_v1_stack_copy(ctx, first, 0, second, 0, sizeof(input)));
    OK(ebi_rt_v1_stack_read(&saved, ctx, second, 0, sizeof(input)));
    OK(ebi_rt_v1_stack_pop(ctx, second));
    OK(ebi_rt_v1_stack_pop(ctx, first));
    OK(ebi_rt_v1_process_leave(ctx));
    OK(ebi_rt_v1_stack_stats(&stats, ctx));
    REQUIRE(!stats.frames && !stats.used_bytes && stats.peak_bytes == 8);
    REQUIRE(stats.process_allocations == stats.process_releases && !stats.native_pushes);
    REQUIRE(stats.last_fallback == EBI_RT_FALLBACK_PREEMPTIVE);
    REQUIRE(saved.size == sizeof(input) && !memcmp(input, saved.data, sizeof(input)));
    ebi_rt_v1_release_binary(&saved);
}

static void raw_abi(ebi_rt_context* ctx) {
    ebi_rt_handle heap, arena, child;
    uint8_t byte = 42, loaded = 98;
    ebi_rt_binary out = {&byte, 9};
    OK(ebi_rt_v1_alloc_uninit(&heap, ctx, 1));
    OK(ebi_rt_v1_arena_open(&arena, ctx, 1));
    OK(ebi_rt_v1_arena_alloc_uninit(&child, ctx, arena, 1));
    REQUIRE(ebi_rt_v1_require_initialized(ctx, child) == EBI_RT_BADARG);
    REQUIRE(ebi_rt_v1_check_range(ctx, child, 0, 1) == EBI_RT_BADARG);
    REQUIRE(ebi_rt_v1_load_u8(&loaded, ctx, child, 0) == EBI_RT_BADARG && loaded == 98);
    REQUIRE(ebi_rt_v1_copy(ctx, child, 0, heap, 0, 1) == EBI_RT_BADARG);
    REQUIRE(ebi_rt_v1_read(&out, ctx, heap, 0, 1) == EBI_RT_BADARG);
    REQUIRE(out.data == &byte && out.size == 9);
    OK(ebi_rt_v1_write(ctx, child, 0, &byte, 1));
    OK(ebi_rt_v1_copy(ctx, child, 0, heap, 0, 1));
    OK(ebi_rt_v1_arena_close(ctx, arena));
    OK(ebi_rt_v1_require_initialized(ctx, heap));
    OK(ebi_rt_v1_check_range(ctx, heap, 0, 1));
    OK(ebi_rt_v1_load_u8(&loaded, ctx, heap, 0));
    REQUIRE(loaded == byte);
    OK(ebi_rt_v1_freeze(&out, ctx, heap));
    REQUIRE(out.size == 1 && out.data[0] == byte);
    ebi_rt_v1_release_binary(&out);
}

#ifdef EBI_TEST_LLVM
_Static_assert(sizeof(ebi_rt_binary) == 16, "x86-64 snapshot layout");
_Static_assert(offsetof(ebi_rt_binary, size) == 8, "x86-64 snapshot offset");
extern uint64_t rt_forward(uint64_t first, uint64_t other);
extern int32_t rt_result(uint64_t* out, ebi_rt_context* ctx, uint64_t owner, uint64_t other);
extern int32_t rt_packet(ebi_rt_binary* out, ebi_rt_context* ctx, const uint8_t* data,
                         uint64_t size);

static void handoff(ebi_rt_context* ctx, ebi_rt_handle first, ebi_rt_handle other) {
    ebi_rt_stats before, after;
    OK(ebi_rt_v1_stats(&before, ctx));
    REQUIRE(first != other);
    for (int i = 0; i < 10000; ++i) {
        ebi_rt_handle retained = rt_forward(first, other), result = 0;
        REQUIRE(retained == first);
        OK(rt_result(&result, ctx, other, first));
        REQUIRE(result == other);
    }
    OK(ebi_rt_v1_stats(&after, ctx));
    REQUIRE(!memcmp(&before, &after, sizeof(before)));
}

static void packet(ebi_rt_context* ctx) {
    uint8_t data[257];
    for (size_t i = 0; i < sizeof(data); ++i)
        data[i] = (uint8_t)i;
    const uint64_t lengths[] = {0, 256, 257};
    for (size_t i = 0; i < 3; ++i) {
        ebi_rt_binary out = {0};
        OK(rt_packet(&out, ctx, data, lengths[i]));
        REQUIRE(out.size == lengths[i] && (!out.size || !memcmp(data, out.data, out.size)));
        ebi_rt_v1_release_binary(&out);
    }
    const uint32_t faults[] = {EBI_RT_TEST_ALLOC, EBI_RT_TEST_WRITE, EBI_RT_TEST_WRITE,
                               EBI_RT_TEST_FREEZE};
    const int32_t expected[] = {EBI_RT_ENOMEM, EBI_RT_BOUNDS, EBI_RT_TRAP, EBI_RT_TRAP};
    for (size_t i = 0; i < 4; ++i) {
        ebi_rt_binary out = {data, 19};
        ebi_rt_stats before, after;
        OK(ebi_rt_v1_stats(&before, ctx));
        OK(ebi_rt_test_fail_next(ctx, faults[i], expected[i]));
        REQUIRE(rt_packet(&out, ctx, data, sizeof(data)) == expected[i]);
        REQUIRE(out.data == data && out.size == 19);
        OK(ebi_rt_v1_stats(&after, ctx));
        REQUIRE(!after.live_handles && !after.active_bytes && !after.charged_bytes);
        REQUIRE(after.allocations == after.releases);
        REQUIRE(after.releases - before.releases == (faults[i] != EBI_RT_TEST_ALLOC));
        REQUIRE(after.implicit_drops - before.implicit_drops == (faults[i] == EBI_RT_TEST_WRITE));
        REQUIRE(after.freezes - before.freezes == (faults[i] == EBI_RT_TEST_FREEZE));
    }
}
#endif

int main(void) {
    ebi_rt_context* ctx = NULL;
    ebi_rt_binary saved = {0};
    ebi_rt_handle a, b;
    const uint8_t bytes[] = {11, 12, 13};
    REQUIRE(ebi_rt_abi_version() == 1);
    OK(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 257, 257));
    stack_abi(ctx);
    raw_abi(ctx);
    OK(ebi_rt_v1_alloc(&a, ctx, 3));
    OK(ebi_rt_v1_alloc(&b, ctx, 3));
    OK(ebi_rt_v1_write(ctx, a, 0, bytes, sizeof(bytes)));
#ifdef EBI_TEST_LLVM
    handoff(ctx, a, b);
#endif
    OK(ebi_rt_v1_copy(ctx, a, 0, b, 0, 3));
    OK(ebi_rt_v1_read(&saved, ctx, b, 0, 3));
    OK(ebi_rt_v1_free(ctx, a));
    OK(ebi_rt_v1_drop(ctx, b));
#ifdef EBI_TEST_LLVM
    packet(ctx);
#endif
    OK(ebi_rt_v1_context_exit(ctx));
    ebi_rt_v1_context_destroy(ctx);
    REQUIRE(saved.size == 3 && !memcmp(saved.data, bytes, 3));
    ebi_rt_v1_release_binary(&saved);
    puts("PASS V1 C ABI");
    return 0;
}
