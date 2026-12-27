#pragma once

#include "ebi_mailbox.h"

#include <cstdio>
#include <cstdlib>
#include <source_location>

// These counters describe the compiler's resident frames. The user-visible
// stack reservations and the mailbox's copied bytes have separate accounts.
inline ebi_rt_frame_stats frameStats(ebi_rt_context* ctx,
                                     std::source_location site = std::source_location::current()) {
    ebi_rt_frame_stats f{};
    if (ebi_rt_v1_frame_stats(&f, ctx) != EBI_RT_OK || f.pushes != f.pops + f.frames ||
        f.exit_reclaims > f.pops || f.used_bytes > f.peak_bytes || f.used_bytes % 16 ||
        f.peak_bytes % 16 || f.frames > f.used_bytes / 16 || (!f.frames && f.used_bytes)) {
        std::fprintf(stderr, "inconsistent resident frame counters in %s at line %u\n",
                     site.file_name(), site.line());
        std::abort();
    }
    return f;
}

inline bool sameFrameStats(const ebi_rt_frame_stats& a, const ebi_rt_frame_stats& b) {
    return a.frames == b.frames && a.used_bytes == b.used_bytes && a.peak_bytes == b.peak_bytes &&
           a.pushes == b.pushes && a.pops == b.pops && a.grows == b.grows &&
           a.allocations == b.allocations && a.exit_reclaims == b.exit_reclaims;
}

inline ebi_rt_frame_stats checkResidentFrames(ebi_rt_context* ctx, uint64_t depth,
                                              uint64_t reclaimed, std::source_location site) {
    auto f = frameStats(ctx, site);
    ebi_rt_mailbox_stats m{};
    if (ebi_rt_v1_mailbox_stats(&m, ctx) != EBI_RT_OK || m.saved_bytes ||
        m.pending != (depth != 0) || f.frames != depth || f.exit_reclaims != reclaimed) {
        std::fprintf(stderr,
                     "resident frames in %s at line %u, depth %llu, reclaimed %llu, copied %llu\n",
                     site.file_name(), site.line(), static_cast<unsigned long long>(f.frames),
                     static_cast<unsigned long long>(f.exit_reclaims),
                     static_cast<unsigned long long>(m.saved_bytes));
        std::abort();
    }
    return f;
}

inline ebi_rt_frame_stats
parkedFrames(ebi_rt_context* ctx, uint64_t depth,
             std::source_location site = std::source_location::current()) {
    return checkResidentFrames(ctx, depth, 0, site);
}

inline ebi_rt_frame_stats
releasedFrames(ebi_rt_context* ctx, uint64_t reclaimed = 0,
               std::source_location site = std::source_location::current()) {
    return checkResidentFrames(ctx, 0, reclaimed, site);
}
