#ifndef EBI_MAILBOX_H
#define EBI_MAILBOX_H

#include "ebi_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Controlled AOT entry status codes. Resume returns the continuation's
 * Ebi status, not the ebi_rt_status used by receive/send and stats. */
enum ebi_rt_resume_status {
    EBI_RESUME_BADARG = 2,
    EBI_RESUME_TRAP = 7,
    EBI_RESUME_NOT_OWNER = 8,
    EBI_RESUME_CLOSED = 9,
    EBI_RESUME_SYSTEM_LIMIT = 12,
    EBI_RESUME_WAITING = 13
};

enum ebi_rt_pending_kind {
    EBI_RT_PENDING_NONE = 0,
    EBI_RT_PENDING_RECEIVE = 1,
    EBI_RT_PENDING_YIELD = 2
};

typedef int32_t (*ebi_rt_resume_fn)(void* out, ebi_rt_context* ctx, const void* state,
                                    uint32_t index);
typedef int32_t (*ebi_rt_start_fn)(void* child_out, ebi_rt_context* ctx, const void* state);
typedef int32_t (*ebi_rt_complete_fn)(void* out, ebi_rt_context* ctx, const void* state,
                                      void* child_out, int32_t child_status);

typedef struct ebi_rt_mailbox_stats {
    uint64_t queued;
    uint64_t pending;
    uint64_t saved_bytes; /* Copied host payloads only, including waiting callers. */
    uint64_t sends;
    uint64_t receives;
    uint64_t timeouts;
    uint64_t suspensions;
    uint64_t resumes;
    uint64_t cancellations;
    uint64_t exit_discards;
} ebi_rt_mailbox_stats;

/* The host may send a NUL-terminated literal atom from any thread. */
int32_t ebi_rt_v1_send_atom(ebi_rt_context* ctx, const char* atom);
int32_t ebi_rt_v1_mailbox_stats(ebi_rt_mailbox_stats* out, ebi_rt_context* ctx);
int32_t ebi_rt_v1_pending_kind(uint32_t* out, ebi_rt_context* ctx);

/* Requires the current process worker. OK writes the zero-based clause
 * index or count for a timeout. UINT64_MAX milliseconds means infinity.
 * WAITING copies the state and atom table. The module containing resume
 * must remain loaded until callback completion or process exit. */
int32_t ebi_rt_v1_receive(uint32_t* index, ebi_rt_context* ctx, const char* const* atoms,
                          uint32_t count, uint64_t timeout_ms, const void* state, uint64_t bytes,
                          ebi_rt_resume_fn resume);

/* Always suspend the current process, including in nonpreemptive mode.
 * Resume needs no message and selects index zero. Returns EBI_RT_WAITING
 * once the state has been copied, or a runtime error without suspending. */
int32_t ebi_rt_v1_yield(ebi_rt_context* ctx, const void* state, uint64_t bytes,
                        ebi_rt_resume_fn resume);

/* Call a potentially suspending child inside the current process interval.
 * A non-null slot is a stable process-stack result. Otherwise child_out is
 * a 16-byte, 16-aligned scalar slot. Only the state bytes are copied.
 * Reservation failure skips start and calls complete with the original
 * state, NULL child_out and EBI_RESUME_SYSTEM_LIMIT. Both callbacks and
 * invoke return Ebi status codes. No caller output pointer is saved. */
int32_t ebi_rt_v1_invoke(void* out, ebi_rt_context* ctx, void* slot, const void* state,
                         uint64_t bytes, ebi_rt_start_fn start, ebi_rt_complete_fn complete);

/* Resident variants of receive, yield and invoke. Supply the owning
 * process's current top frame and its full size including the 16-byte
 * prefix. Registration validates the frame even for an immediate receive.
 * The callbacks receive that same frame address. The runtime never copies
 * or allocates storage for the payload. The immutable atom table and its
 * strings must stay loaded with the callback until selection or exit.
 * For invoke, reserve EBI_RT_FRAME_CALL_BYTES at the end of the writable
 * frame. The trailer includes the scalar destination in its final 16 bytes.
 * Reuse it only after complete begins. Keep the frame live while waiting
 * and across child execution. Restore it as the top frame before completing
 * the child.
 * The caller or its continuation releases the frame after its last use. */
int32_t ebi_rt_v1_receive_frame(uint32_t* index, ebi_rt_context* ctx, const char* const* atoms,
                                uint32_t count, uint64_t timeout_ms, const void* frame,
                                uint64_t bytes, ebi_rt_resume_fn resume);
int32_t ebi_rt_v1_yield_frame(ebi_rt_context* ctx, const void* frame, uint64_t bytes,
                              ebi_rt_resume_fn resume);
int32_t ebi_rt_v1_invoke_frame(void* out, ebi_rt_context* ctx, void* slot, void* frame,
                               uint64_t bytes, ebi_rt_start_fn start, ebi_rt_complete_fn complete);

/* The creator supplies a fresh output destination. A resumed callback runs
 * on the owning fiber inside a new process interval. A foreign worker gets
 * EBI_RESUME_NOT_OWNER without changing the output or pending state. Never
 * retain the output pointer. A copied payload expires on callback return.
 * A resident frame may be registered again before it is released. Both
 * forms of callback state are aligned to 16 bytes. */
int32_t ebi_rt_v1_resume(void* out, ebi_rt_context* ctx);

#ifdef __cplusplus
}
#endif
#endif
