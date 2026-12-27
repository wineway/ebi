#include "ebi_mailbox.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(ebi_rt_mailbox_stats) == 80, "mailbox ABI changed");
// The linker redirects the two C++ allocation calls in this test only.
// Bit 1 covers new[] for state, bit 2 covers new for a list node.
extern int fail_new;
typedef struct {
    void* slot;
    unsigned char data[21];
} frame;
static frame source;
static unsigned starts, completions;
static int32_t ready(void* out, ebi_rt_context* ctx, const void* state, uint32_t index) {
    (void)ctx;
    assert(index == 0 && state && !((uintptr_t)state % 16) && state != &source);
    assert(!memcmp(&source, state, sizeof(source)));
    memcpy(out, "done", 4);
    return 0;
}
static int32_t child(void* out, ebi_rt_context* ctx, const void* state) {
    assert(out == source.slot && state && state != &source &&
           !memcmp(&source, state, sizeof(source)));
    ++starts;
    assert(ebi_rt_v1_yield(ctx, state, sizeof(source), ready) == EBI_RT_WAITING);
    fail_new = 3;
    return EBI_RESUME_WAITING;
}
static int32_t finish(void* out, ebi_rt_context* ctx, const void* raw, void* child_out,
                      int32_t status) {
    ++completions;
    if (status == EBI_RESUME_SYSTEM_LIMIT) {
        assert(!child_out && raw == &source);
    } else {
        assert(!status && child_out == source.slot && raw != &source);
        assert(!memcmp(raw, &source, sizeof(source)) && !memcmp(child_out, "done", 4));
        memcpy(out, child_out, 4);
    }
    assert(!ebi_rt_v1_stack_pop(ctx, source.slot));
    return status;
}
int main(void) {
    ebi_rt_context* ctx = NULL;
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 1));
    memset(source.data, 0xA3, sizeof(source.data));
    for (int which = 1; which <= 3; ++which) {
        char out[4] = "xxx";
        assert(!ebi_rt_v1_process_enter(ctx));
        assert(!ebi_rt_v1_stack_push(&source.slot, ctx, 4, 1, NULL));
        fail_new = which == 3 ? 0 : which;
        int32_t status =
            ebi_rt_v1_invoke(out, ctx, source.slot, &source, sizeof(source), child, finish);
        assert(!memcmp(out, "xxx", 4));
        assert(!ebi_rt_v1_process_leave(ctx));
        if (which != 3) {
            assert(!fail_new && !starts && completions == (unsigned)which &&
                   status == EBI_RESUME_SYSTEM_LIMIT);
        } else {
            uint32_t kind = 0;
            assert(!ebi_rt_v1_pending_kind(&kind, ctx) && kind == EBI_RT_PENDING_YIELD);
            assert(starts == 1 && completions == 2 && status == EBI_RESUME_WAITING &&
                   fail_new == 3);
            char fresh[4] = "...";
            assert(!ebi_rt_v1_resume(fresh, ctx));
            assert(fail_new == 3 && completions == 3 && !memcmp(fresh, "done", 4) &&
                   !memcmp(out, "xxx", 4));
            fail_new = 0;
        }
    }
    ebi_rt_stack_stats s = {0};
    assert(!ebi_rt_v1_stack_stats(&s, ctx) && s.frames == 0 && s.process_pushes == s.process_pops);
    ebi_rt_v1_context_destroy(ctx);
    puts("PASS state and frame failures, allocation-free attachment and resume");
}
