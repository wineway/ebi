#ifndef EBI_RUNTIME_TEST_H
#define EBI_RUNTIME_TEST_H

#include "ebi_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Available only when linking ebi_runtime_faults. */
enum ebi_rt_test_point {
    EBI_RT_TEST_ALLOC = 1,
    EBI_RT_TEST_READ,
    EBI_RT_TEST_WRITE,
    EBI_RT_TEST_COPY,
    EBI_RT_TEST_FREEZE,
    EBI_RT_TEST_PUBLISH,
    EBI_RT_TEST_ARENA_ALLOC,
    EBI_RT_TEST_STACK_PUSH,
    EBI_RT_TEST_SYNC_ENTER,
    EBI_RT_TEST_CELL_INIT,
    EBI_RT_TEST_CELL_LOAD,
    EBI_RT_TEST_CELL_STORE,
    EBI_RT_TEST_CELL_TAKE,
    EBI_RT_TEST_INIT_BITS,
    EBI_RT_TEST_FRAME_GROW
};

/* Per-context backing allocation ordinal, independent of the handle table. */
int32_t ebi_rt_test_storage(uint64_t* allocation, ebi_rt_context* ctx, ebi_rt_handle h);
int32_t ebi_rt_test_fail_next(ebi_rt_context* ctx, uint32_t point, int32_t status);
/* One-shot synchronization after pinning and before accessing stable bytes.
 * Hooks must not throw or reenter a byte operation. */
typedef void (*ebi_rt_test_hook)(void* user);
int32_t ebi_rt_test_before_bytes(ebi_rt_context* ctx, uint32_t point, ebi_rt_test_hook hook,
                                 void* user);

#ifdef __cplusplus
}
#endif
#endif
