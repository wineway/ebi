#ifndef EBI_PROCESSES_H
#define EBI_PROCESSES_H

#include "ebi_mailbox.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EBI_PROCESS_DEFAULT_LIMIT UINT64_C(1024)
#define EBI_PROCESS_MAX_LIMIT UINT64_C(65536)
#define EBI_PROCESS_MAX_CAPTURE UINT64_C(4096)

typedef int32_t (*ebi_process_entry)(void* out, ebi_rt_context* root);

typedef struct ebi_process_config {
    uint64_t quota;
    ebi_rt_stack_config stack;
    uint64_t cancel_after;  /* Saved root suspensions, zero disables cancellation. */
    uint64_t max_processes; /* Live processes including the root, in [1, 65536]. */
} ebi_process_config;

typedef struct ebi_process_stats {
    int32_t status; /* Root Ebi status. WAITING denotes cancellation. */
    uint32_t fiber; /* Owner generation, also the high half of every group PID. */
    uint64_t spawned;
    uint64_t completed;
    uint64_t failed;
    uint64_t stopped;
    uint64_t peak;
    uint64_t sent;        /* PID sends delivered to live mailboxes. */
    uint64_t discarded;   /* PID sends to exited members of this group. */
    uint64_t turns;       /* Initial calls and actual resumptions, excluding polls. */
    uint64_t empty_polls; /* Receive checks with no match or timeout. */
    uint64_t idle_rounds; /* Full local passes with no runnable process. */
    uint64_t child_allocations;
    uint64_t child_releases;
    uint64_t child_exit_reclaims;
    uint64_t child_cell_exit_reclaims;
    uint64_t child_stack_exit_reclaims;
    uint64_t child_mailbox_cancellations;
    uint64_t child_mailbox_exit_discards;
    uint64_t child_suspensions;
    uint64_t child_resumes;
    uint64_t child_view_collections;
    uint64_t child_view_reclaimed_objects;
    uint64_t child_frame_pushes;
    uint64_t child_frame_pops;
    uint64_t child_frame_exit_reclaims;
    uint64_t child_frame_peak_bytes; /* Largest individual child peak. */
} ebi_process_stats;

/* The caller owns a fresh root and configures its resource quota at creation.
 * The driver configures the stack and managed heap for every process. The
 * public root entry manages its own process interval. Each invocation runs one
 * system fiber on the creating worker. Every process stays on that fiber for
 * life. The driver closes all claimed contexts before returning, on all paths.
 * EBI_RT_OK publishes stats and, only for root status zero, width bytes to out.
 * The caller must destroy the root on the same worker after the run. */
int32_t ebi_process_v1_run(void* out, uint32_t width, ebi_rt_context* root, ebi_process_entry start,
                           const ebi_process_config* config, ebi_process_stats* stats);

/* Only the currently running process can issue these calls. A child receives
 * a private 16-byte-aligned copy of state. Its internal start runs inside the
 * child's initial process interval, after the spawning process gives up its turn.
 * PIDs are opaque. A successful send to an exited group member is discarded. */
int32_t ebi_rt_v1_self_pid(uint64_t* out, ebi_rt_context* sender);
int32_t ebi_rt_v1_spawn(uint64_t* out, ebi_rt_context* sender, const void* state, uint64_t bytes,
                        ebi_rt_start_fn start);
int32_t ebi_rt_v1_send_pid(ebi_rt_context* sender, uint64_t pid, const char* atom);

#ifdef __cplusplus
}
#endif
#endif
