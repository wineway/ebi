#ifndef EBI_RUNTIME_H
#define EBI_RUNTIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* V1 resource ABI. Pointers are trusted native arguments. A handle is an
 * opaque value, never an address. Result slots change only on success. */
#define EBI_RT_ABI_V1 1u
typedef struct ebi_rt_context ebi_rt_context;
typedef uint64_t ebi_rt_handle;

enum ebi_rt_status {
    EBI_RT_OK = 0,
    EBI_RT_ENOMEM = 1,
    EBI_RT_SYSTEM_LIMIT = 2,
    EBI_RT_BOUNDS = 3,
    EBI_RT_BADARG = 4,
    EBI_RT_NOT_OWNER = 5,
    EBI_RT_CLOSED = 6,
    EBI_RT_TRAP = 7,
    EBI_RT_ABI_MISMATCH = 8,
    EBI_RT_WAITING = 9
};

/* Owned immutable snapshot. Release exactly once, even after process exit. */
typedef struct ebi_rt_binary {
    const uint8_t* data;
    uint64_t size;
} ebi_rt_binary;

typedef struct ebi_rt_stats {
    uint64_t quota;
    uint64_t charged_bytes;
    uint64_t live_handles;
    uint64_t active_bytes;
    uint64_t active_blocks;
    uint64_t allocations;
    uint64_t releases;
    uint64_t zeroed_bytes;
    uint64_t copied_bytes;
    uint64_t chunks;
    uint64_t snapshots;
    uint64_t explicit_frees;
    uint64_t implicit_drops;
    uint64_t freezes;
    uint64_t arena_closes;
    uint64_t exit_reclaims;
} ebi_rt_stats;

uint32_t ebi_rt_abi_version(void);
int32_t ebi_rt_v1_context_create(ebi_rt_context** out, uint32_t version, uint64_t quota,
                                 uint64_t max_allocation);
int32_t ebi_rt_v1_set_quota(ebi_rt_context* ctx, uint64_t quota);
int32_t ebi_rt_v1_stats(ebi_rt_stats* out, ebi_rt_context* ctx);
int32_t ebi_rt_v1_context_exit(ebi_rt_context* ctx);
/* Exit and destroy on the creating worker. Join native users before
 * destruction. Exit itself may overlap a pinned operation and is idempotent. */
void ebi_rt_v1_context_destroy(ebi_rt_context* ctx);

/* V1 data stack. Its logical quota is independent of the buffer quota.
 * An unknown scheduler never grants a native interval. */
#define EBI_RT_STACK_DEFAULT_QUOTA UINT64_C(1048576)
#define EBI_RT_STACK_MIN_RESERVE UINT64_C(65536)
enum ebi_rt_stack_mode {
    EBI_RT_MODE_UNKNOWN = 0,
    EBI_RT_MODE_PREEMPTIVE = 1,
    EBI_RT_MODE_NONPREEMPTIVE = 2
};
enum ebi_rt_stack_fallback {
    EBI_RT_FALLBACK_NONE = 0,
    EBI_RT_FALLBACK_UNKNOWN,
    EBI_RT_FALLBACK_PREEMPTIVE,
    EBI_RT_FALLBACK_BUDGET,
    EBI_RT_FALLBACK_LIMIT,
    EBI_RT_FALLBACK_HEADROOM,
    EBI_RT_FALLBACK_THREAD,
    EBI_RT_FALLBACK_UNAVAILABLE,
    EBI_RT_FALLBACK_FAULT
};
typedef struct ebi_rt_stack_config {
    uint64_t quota;
    uint64_t mode;
    uint64_t native_limit; /* Concurrent native frame estimates, in bytes. */
    uint64_t work_budget;  /* Concurrent work estimates, in compiler units. */
    uint64_t reserve;      /* Physical safety margin, at least STACK_MIN_RESERVE. */
} ebi_rt_stack_config;

/* Byte counts include logical alignment padding. Addresses are historical
 * observations for trusted native diagnostics, never live references. */
typedef struct ebi_rt_stack_stats {
    uint64_t quota;
    uint64_t used_bytes;
    uint64_t peak_bytes;
    uint64_t process_bytes;
    uint64_t process_peak;
    uint64_t native_bytes;
    uint64_t native_peak;
    uint64_t process_pushes;
    uint64_t process_pops;
    uint64_t native_pushes;
    uint64_t native_pops;
    uint64_t process_allocations;
    uint64_t process_releases;
    uint64_t sync_entries;
    uint64_t sync_fallbacks;
    uint64_t sync_depth;
    uint64_t frames;
    uint64_t last_native_address;
    uint64_t last_process_address;
    uint64_t last_native_request;
    uint64_t last_work_request;
    uint64_t last_fallback;
    uint64_t last_headroom;
    uint64_t native_reserved;
    uint64_t work_reserved;
    uint64_t mode;
    uint64_t native_limit;
    uint64_t work_budget;
    uint64_t reserve;
    uint64_t sync_leaves;
    uint64_t limit_failures;
    uint64_t exit_reclaims;
} ebi_rt_stack_stats;

int32_t ebi_rt_v1_stack_configure(ebi_rt_context* ctx, const ebi_rt_stack_config* config);
int32_t ebi_rt_v1_stack_stats(ebi_rt_stack_stats* out, ebi_rt_context* ctx);
/* A group driver claims each fresh process once, on its creating worker.
 * The non-reusable context serial identifies that claim. No output on error. */
int32_t ebi_rt_v1_process_claim(uint32_t* serial, ebi_rt_context* ctx);
/* Protect a public entry or one resumed segment from concurrent execution
 * and premature retirement of its process stack. Leave before parking.
 * Leave ends the interval and preserves lifetime ownership. An active sync
 * interval must be released first. Only the creating worker may enter. */
int32_t ebi_rt_v1_process_enter(ebi_rt_context* ctx);
int32_t ebi_rt_v1_process_leave(ebi_rt_context* ctx);

/* Resident activation storage belongs to the process data stack. Its
 * physical space is separate from the logical user stack quota. A snapshot
 * is available on the owner and to observers between process intervals. */
typedef struct ebi_rt_frame_stats {
    uint64_t frames;
    uint64_t used_bytes;
    uint64_t peak_bytes;
    uint64_t pushes;
    uint64_t pops;
    uint64_t grows;
    uint64_t allocations;
    uint64_t exit_reclaims;
} ebi_rt_frame_stats;
int32_t ebi_rt_v1_frame_stats(ebi_rt_frame_stats* out, ebi_rt_context* ctx);

/* Private V1 compiler ABI. Only checked code on the active owner may
 * advance this cursor. Entries are 16-aligned and lengths include the
 * link prefix. Grow before a push that would exceed end. On pop, restore
 * frame from the link and shrink if top == base with an older frame.
 * The cursor and its links must never escape to Ebi values or messages. */
#define EBI_RT_FRAME_ALIGNMENT 16u
#define EBI_RT_FRAME_CALL_BYTES 64u
#define EBI_RT_FRAME_RESULT_BYTES 16u
typedef struct ebi_rt_frame_cursor {
    uint8_t* top;
    uint8_t* end;
    uint8_t* base;
    uint8_t* frame;
    ebi_rt_frame_stats stats;
} ebi_rt_frame_cursor;
typedef struct ebi_rt_frame_link {
    ebi_rt_frame_cursor* cursor;
    uint8_t* previous;
} ebi_rt_frame_link;
ebi_rt_frame_cursor* ebi_rt_v1_frame_cursor(ebi_rt_context* ctx);
int32_t ebi_rt_v1_frame_grow(ebi_rt_context* ctx, uint64_t bytes);
int32_t ebi_rt_v1_frame_shrink(ebi_rt_context* ctx);

/* NULL native_slot selects process storage. The checked caller supplies a
 * live, aligned native object only inside a granted interval. Pop is LIFO. */
int32_t ebi_rt_v1_stack_push(void** out, ebi_rt_context* ctx, uint64_t size, uint64_t alignment,
                             void* native_slot);
int32_t ebi_rt_v1_stack_pop(ebi_rt_context* ctx, void* slot);
/* Only OK grants an interval. Balance every grant on its original thread
 * after restoring the frame depth at entry, including exceptional exits. */
int32_t ebi_rt_v1_sync_enter(ebi_rt_context* ctx, uint64_t native_bytes, uint64_t work);
int32_t ebi_rt_v1_sync_leave(ebi_rt_context* ctx);
/* Byte operations take exact, live buffer bases, never interior addresses. */
int32_t ebi_rt_v1_stack_read(ebi_rt_binary* out, ebi_rt_context* ctx, const void* slot,
                             uint64_t offset, uint64_t size);
int32_t ebi_rt_v1_stack_write(ebi_rt_context* ctx, void* slot, uint64_t offset, const uint8_t* data,
                              uint64_t size);
int32_t ebi_rt_v1_stack_copy(ebi_rt_context* ctx, const void* source, uint64_t source_offset,
                             void* destination, uint64_t destination_offset, uint64_t size);

/* Typed cell extension. Descriptors and field vectors are trusted C inputs.
 * Identity is u8, u32, or record.<module>.<tag>.<field>... with names in
 * lowercase hexadecimal UTF-8 bytes, including each declared field. Widths
 * is a NUL-terminated sequence of '1' and '4' in declaration order. The caller
 * supplies one uint32_t per logical field. Padding never crosses this ABI. */
#define EBI_RT_CELL_V1 1u
typedef struct ebi_rt_cell_type {
    uint32_t version;
    uint32_t alignment;
    uint64_t size;
    const char* identity;
    const char* widths;
} ebi_rt_cell_type;

typedef struct ebi_rt_cell_stats {
    uint64_t allocations;
    uint64_t loads;
    uint64_t stores;
    uint64_t takes;
    uint64_t frees;
    uint64_t drops;
    uint64_t exit_reclaims;
} ebi_rt_cell_stats;

int32_t ebi_rt_v1_cell_stats(ebi_rt_cell_stats* out, ebi_rt_context* ctx);
int32_t ebi_rt_v1_cell_alloc(ebi_rt_handle* out, ebi_rt_context* ctx, const ebi_rt_cell_type* type,
                             const uint32_t* fields);
int32_t ebi_rt_v1_cell_load(uint32_t* out, ebi_rt_context* ctx, ebi_rt_handle cell,
                            const ebi_rt_cell_type* type);
int32_t ebi_rt_v1_cell_store(ebi_rt_context* ctx, ebi_rt_handle cell, const ebi_rt_cell_type* type,
                             const uint32_t* fields);
/* A failed snapshot after take accepts the owner still consumes the cell. */
int32_t ebi_rt_v1_cell_take(uint32_t* out, ebi_rt_context* ctx, ebi_rt_handle cell,
                            const ebi_rt_cell_type* type);
int32_t ebi_rt_v1_cell_free(ebi_rt_context* ctx, ebi_rt_handle cell, const ebi_rt_cell_type* type);

/* alloc and arena_alloc always return zeroed bytes. The _uninit variants
 * initially permit only empty reads. Only successful writes and copies into
 * a buffer extend its readable ranges. Reading a gap returns BADARG. */
int32_t ebi_rt_v1_alloc(ebi_rt_handle* out, ebi_rt_context* ctx, uint64_t size);
int32_t ebi_rt_v1_alloc_uninit(ebi_rt_handle* out, ebi_rt_context* ctx, uint64_t size);
/* Check the entire live buffer or arena child without transferring ownership. */
int32_t ebi_rt_v1_require_initialized(ebi_rt_context* ctx, ebi_rt_handle buffer);
/* Borrowed byte views keep the original handle and range. Neither call
 * exposes an address or allocates a snapshot. Each checks the live handle
 * again, including the exact bounds and initialization of the requested bytes. */
int32_t ebi_rt_v1_check_range(ebi_rt_context* ctx, ebi_rt_handle buffer, uint64_t offset,
                              uint64_t length);
int32_t ebi_rt_v1_load_u8(uint8_t* out, ebi_rt_context* ctx, ebi_rt_handle buffer, uint64_t offset);
int32_t ebi_rt_v1_read(ebi_rt_binary* out, ebi_rt_context* ctx, ebi_rt_handle buffer,
                       uint64_t offset, uint64_t length);
int32_t ebi_rt_v1_write(ebi_rt_context* ctx, ebi_rt_handle buffer, uint64_t offset,
                        const uint8_t* data, uint64_t length);
int32_t ebi_rt_v1_copy(ebi_rt_context* ctx, ebi_rt_handle source, uint64_t source_offset,
                       ebi_rt_handle destination, uint64_t destination_offset, uint64_t length);
int32_t ebi_rt_v1_free(ebi_rt_context* ctx, ebi_rt_handle buffer);
/* Compiler destructor for a buffer or cell. Already retired handles are ignored. */
int32_t ebi_rt_v1_drop(ebi_rt_context* ctx, ebi_rt_handle owner);
/* Once accepted, freeze consumes the buffer even if initialization is
 * incomplete (BADARG) or snapshot construction traps. */
int32_t ebi_rt_v1_freeze(ebi_rt_binary* out, ebi_rt_context* ctx, ebi_rt_handle buffer);
void ebi_rt_v1_release_binary(ebi_rt_binary* snapshot);

int32_t ebi_rt_v1_arena_open(ebi_rt_handle* out, ebi_rt_context* ctx, uint64_t capacity);
int32_t ebi_rt_v1_arena_alloc(ebi_rt_handle* out, ebi_rt_context* ctx, ebi_rt_handle arena,
                              uint64_t size);
int32_t ebi_rt_v1_arena_alloc_uninit(ebi_rt_handle* out, ebi_rt_context* ctx, ebi_rt_handle arena,
                                     uint64_t size);
int32_t ebi_rt_v1_arena_close(ebi_rt_context* ctx, ebi_rt_handle arena);

#ifdef __cplusplus
}
#endif
#endif
