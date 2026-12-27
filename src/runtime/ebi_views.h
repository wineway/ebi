#ifndef EBI_VIEWS_H
#define EBI_VIEWS_H

#include "ebi_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* V1 managed immutable bytes. Roots, including aliases, are local to ctx.
 * Copying a root value never creates a second root. While a yield or receive
 * is pending, only the owner may inspect roots or collect. Stats remain
 * available from other threads, without pinning objects or blocking entry.
 * Other view operations return EBI_RT_NOT_OWNER without calling user code. */
typedef uint64_t ebi_rt_view_root;

typedef struct ebi_rt_view {
    const uint8_t* data;
    uint64_t size;
} ebi_rt_view;

typedef struct ebi_rt_view_info {
    uint64_t source; /* Process-local identity only. Cannot be used as a root. */
    uint64_t offset;
    uint64_t size;
    uint64_t generation;
} ebi_rt_view_info;

typedef struct ebi_rt_view_stats {
    uint64_t quota;
    uint64_t objects;
    uint64_t active_bytes;
    uint64_t roots;
    uint64_t pins;
    uint64_t collections;
    uint64_t moved_objects;
    uint64_t moved_bytes;
    uint64_t pinned_skips;
    uint64_t reclaimed_objects;
    uint64_t reclaimed_bytes;
} ebi_rt_view_stats;

/* The byte heap has its own payload quota (default UINT64_MAX) and observes
 * the context's individual allocation limit. Unrooted objects count until GC.
 * Creation copies the supplied bytes once. Even an empty view has a non-null
 * base while pinned. Output parameters are assigned only on success. */
int32_t ebi_rt_v1_view_set_quota(ebi_rt_context* ctx, uint64_t bytes);
int32_t ebi_rt_v1_view_create(ebi_rt_view_root* out, ebi_rt_context* ctx, const uint8_t* data,
                              uint64_t size);

/* Called synchronously, once, while the input is pinned. Never retain a
 * pointer obtained here. For a projection, fill out with a subrange of this
 * input, including its one-past end for an empty suffix. A nonzero callback
 * status propagates unchanged. No user callback runs under a runtime lock. */
typedef int32_t (*ebi_rt_view_callback)(ebi_rt_view* out, const uint8_t* data, uint64_t size,
                                        void* user);
/* Pass NULL for out for a read-only operation (the callback receives NULL).
 * Otherwise a successful projection installs a distinct root sharing storage. */
int32_t ebi_rt_v1_view_apply(ebi_rt_view_root* out, ebi_rt_context* ctx, ebi_rt_view_root input,
                             ebi_rt_view_callback callback, void* user);
/* Copy a pinned view into a checked manual buffer. This observes the same
 * ownership, bounds and initialization contract as ebi_rt_v1_write. */
int32_t ebi_rt_v1_view_write_to_buffer(ebi_rt_context* ctx, ebi_rt_handle buffer, uint64_t offset,
                                       ebi_rt_view_root input);
int32_t ebi_rt_v1_view_info(ebi_rt_view_info* out, ebi_rt_context* ctx, ebi_rt_view_root input);
int32_t ebi_rt_v1_view_drop(ebi_rt_context* ctx, ebi_rt_view_root input);
int32_t ebi_rt_v1_view_collect(ebi_rt_context* ctx);
int32_t ebi_rt_v1_view_stats(ebi_rt_view_stats* out, ebi_rt_context* ctx);

#ifdef __cplusplus
}
#endif
#endif
