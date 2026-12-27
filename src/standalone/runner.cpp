#include "ebi_processes.h"
#ifdef EBI_ENABLE_GC
#include "ebi_views.h"
#endif

#include <limits.h>
#include <link.h>
#include <sys/auxv.h>

#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

extern "C" {
int32_t ebi_boot_main(void*, ebi_rt_context*);
uint32_t ebi_boot_format();
const char* ebi_boot_label(int32_t status);
}

namespace {
enum Exit { Success = 0, Exception = 1, Cancelled = 2, Usage = 64, Failure = 70 };

struct Options {
    uint64_t quota = UINT64_MAX;
    uint64_t stack = EBI_RT_STACK_DEFAULT_QUOTA;
    uint64_t cancelAfter = 0;
    uint64_t processes = EBI_PROCESS_DEFAULT_LIMIT;
    bool cooperative = true;
    bool stats = false;
};

bool arguments(Options& options, int argc, char** argv) {
    bool quota{}, stack{}, scheduler{}, processes{};
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        auto number = [&](std::string_view prefix, uint64_t& value) {
            if (!arg.starts_with(prefix))
                return false;
            const auto* end = arg.data() + arg.size();
            auto result = std::from_chars(arg.data() + prefix.size(), end, value);
            return result.ec == std::errc{} && result.ptr == end;
        };
        if (arg == "--ebi-stats" && !options.stats)
            options.stats = true;
        else if (!quota && number("--ebi-quota=", options.quota))
            quota = true;
        else if (!stack && number("--ebi-stack=", options.stack))
            stack = true;
        else if (!processes && number("--ebi-processes=", options.processes) && options.processes &&
                 options.processes <= EBI_PROCESS_MAX_LIMIT)
            processes = true;
        else if (!options.cancelAfter && number("--ebi-cancel-after=", options.cancelAfter) &&
                 options.cancelAfter)
            continue;
        else if (!scheduler &&
                 (arg == "--ebi-scheduler=cooperative" || arg == "--ebi-scheduler=conservative")) {
            scheduler = true;
            options.cooperative = arg == "--ebi-scheduler=cooperative";
        } else
            return false;
    }
    return true;
}

// The dependency probe never calls the entry adapter, even for its format.
int dependency(dl_phdr_info* info, size_t, void*) {
    const char* name = info->dlpi_name;
    if (!name || !*name || info->dlpi_addr == getauxval(AT_SYSINFO_EHDR))
        return 0;
    char path[PATH_MAX];
    if (*name != '/')
        name = realpath(name, path);
    if (!name || std::strpbrk(name, "\r\n") || std::puts(name) < 0)
        return Failure;
    return 0;
}

struct alignas(16) Slot {
    unsigned char bytes[16];
};

uint32_t resultWidth(uint32_t format) {
    if (format == 0x300)
        return 1;
    if (format == 0x400 || format == (0x200 | 32))
        return 4;
    if (format == (0x200 | 64))
        return 8;
    const auto bits = format & 0xff;
    return format < 0x200 && bits % 8 == 0 ? bits / 8 : 0;
}

bool integer(const Slot& result, unsigned bits, bool sign) {
    if (bits != 8 && bits != 16 && bits != 32 && bits != 64 && bits != 128)
        return false;
    // The target is little-endian. Read exactly the delivered width and
    // take the magnitude in unsigned arithmetic, even for the minimum i128.
    __uint128_t value{};
    std::memcpy(&value, result.bytes, bits / 8);
    const bool negative = sign && (value >> (bits - 1));
    if (negative) {
        value = -value;
        if (bits < 128)
            value &= (__uint128_t{1} << bits) - 1;
    }
    char digits[41];
    auto* start = digits + sizeof(digits);
    *--start = '\0';
    do {
        *--start = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value);
    if (negative)
        *--start = '-';
    return std::puts(start) >= 0;
}

template <class T>
bool floating(const Slot& result) {
    T value;
    std::memcpy(&value, result.bytes, sizeof(value));
    if (!std::isfinite(value))
        return false;
    char text[64];
    auto end = std::to_chars(text, text + sizeof(text) - 1, value);
    if (end.ec != std::errc{})
        return false;
    *end.ptr = '\0';
    return std::puts(text) >= 0;
}

bool print(const Slot& result, uint32_t format) {
    switch (format) {
    case 0x200 | 32:
        return floating<float>(result);
    case 0x200 | 64:
        return floating<double>(result);
    case 0x300:
        return result.bytes[0] <= 1 && std::puts(result.bytes[0] ? "true" : "false") >= 0;
    case 0x400: {
        auto* label = ebi_boot_label(0);
        return label && !std::strpbrk(label, "\r\n") && std::puts(label) >= 0;
    }
    default:
        return format < 0x200 && integer(result, format & 0xff, format & 0x100);
    }
}

Exit execute(ebi_rt_context* ctx, const Options& options, Slot& output, uint32_t format,
             ebi_process_stats& group) {
    const ebi_rt_stack_config stack{
        options.stack, options.cooperative ? EBI_RT_MODE_NONPREEMPTIVE : EBI_RT_MODE_UNKNOWN,
        1 << 20, 1 << 20, EBI_RT_STACK_MIN_RESERVE};
    const ebi_process_config config{options.quota, stack, options.cancelAfter, options.processes};
    if (ebi_process_v1_run(&output, resultWidth(format), ctx, ebi_boot_main, &config, &group))
        return Failure;
    if (group.status == EBI_RESUME_WAITING)
        return Cancelled;
    return group.status ? Exception : Success;
}

struct Stats {
    ebi_process_stats group{};
    ebi_rt_stats memory{};
    ebi_rt_cell_stats cells{};
    ebi_rt_stack_stats stack{};
    ebi_rt_frame_stats frame{};
    ebi_rt_mailbox_stats mailbox{};
#ifdef EBI_ENABLE_GC
    ebi_rt_view_stats views{};
#endif

    bool finish(ebi_rt_context* ctx) {
        if (ebi_rt_v1_context_exit(ctx) || ebi_rt_v1_stats(&memory, ctx) ||
            ebi_rt_v1_cell_stats(&cells, ctx) || ebi_rt_v1_stack_stats(&stack, ctx) ||
            ebi_rt_v1_frame_stats(&frame, ctx) || ebi_rt_v1_mailbox_stats(&mailbox, ctx))
            return false;
#ifdef EBI_ENABLE_GC
        if (ebi_rt_v1_view_stats(&views, ctx) || views.objects || views.active_bytes ||
            views.roots || views.pins)
            return false;
#endif
        return !memory.charged_bytes && !memory.live_handles && !memory.active_bytes &&
               !memory.active_blocks && !stack.used_bytes && !stack.frames && !stack.sync_depth &&
               !stack.native_reserved && !stack.work_reserved && !mailbox.pending &&
               !mailbox.saved_bytes && !mailbox.queued && !frame.frames && !frame.used_bytes &&
               frame.pushes == frame.pops;
    }

    void report(const Options& options, Exit code) const {
        std::fprintf(stderr, "{\"status\":%" PRId32 ",\"exit_code\":%d,\"scheduler\":\"%s\"",
                     group.status, int(code), options.cooperative ? "cooperative" : "conservative");
        // Use the ABI field names, omitting historical native addresses.
        auto field = [](const char* key, uint64_t value) {
            std::fprintf(stderr, ",\"%s\":%" PRIu64, key, value);
        };
        std::fprintf(stderr, ",\"group_status\":%" PRId32, group.status);
        field("group_fiber", group.fiber);
        field("group_empty_polls", group.empty_polls);
        field("group_idle_rounds", group.idle_rounds);
        field("group_max_processes", options.processes);
        field("group_spawned", group.spawned);
        field("group_completed", group.completed);
        field("group_failed", group.failed);
        field("group_stopped", group.stopped);
        field("group_peak", group.peak);
        field("group_sent", group.sent);
        field("group_discarded", group.discarded);
        field("group_turns", group.turns);
        field("group_child_allocations", group.child_allocations);
        field("group_child_releases", group.child_releases);
        field("group_child_exit_reclaims", group.child_exit_reclaims);
        field("group_child_cell_exit_reclaims", group.child_cell_exit_reclaims);
        field("group_child_stack_exit_reclaims", group.child_stack_exit_reclaims);
        field("group_child_frame_pushes", group.child_frame_pushes);
        field("group_child_frame_pops", group.child_frame_pops);
        field("group_child_frame_exit_reclaims", group.child_frame_exit_reclaims);
        field("group_child_frame_peak_bytes", group.child_frame_peak_bytes);
        field("group_child_mailbox_cancellations", group.child_mailbox_cancellations);
        field("group_child_mailbox_exit_discards", group.child_mailbox_exit_discards);
        field("group_child_suspensions", group.child_suspensions);
        field("group_child_resumes", group.child_resumes);
        field("group_child_view_collections", group.child_view_collections);
        field("group_child_view_reclaimed_objects", group.child_view_reclaimed_objects);
        field("quota", memory.quota);
        field("charged_bytes", memory.charged_bytes);
        field("live_handles", memory.live_handles);
        field("active_bytes", memory.active_bytes);
        field("active_blocks", memory.active_blocks);
        field("allocations", memory.allocations);
        field("releases", memory.releases);
        field("zeroed_bytes", memory.zeroed_bytes);
        field("copied_bytes", memory.copied_bytes);
        field("chunks", memory.chunks);
        field("snapshots", memory.snapshots);
        field("explicit_frees", memory.explicit_frees);
        field("implicit_drops", memory.implicit_drops);
        field("freezes", memory.freezes);
        field("arena_closes", memory.arena_closes);
        field("exit_reclaims", memory.exit_reclaims);
        field("cell_allocations", cells.allocations);
        field("cell_loads", cells.loads);
        field("cell_stores", cells.stores);
        field("cell_takes", cells.takes);
        field("cell_frees", cells.frees);
        field("cell_drops", cells.drops);
        field("cell_exit_reclaims", cells.exit_reclaims);
        field("stack_quota", stack.quota);
        field("stack_used_bytes", stack.used_bytes);
        field("stack_peak_bytes", stack.peak_bytes);
        field("stack_process_bytes", stack.process_bytes);
        field("stack_process_peak", stack.process_peak);
        field("stack_native_bytes", stack.native_bytes);
        field("stack_native_peak", stack.native_peak);
        field("stack_process_pushes", stack.process_pushes);
        field("stack_process_pops", stack.process_pops);
        field("stack_native_pushes", stack.native_pushes);
        field("stack_native_pops", stack.native_pops);
        field("stack_process_allocations", stack.process_allocations);
        field("stack_process_releases", stack.process_releases);
        field("stack_sync_entries", stack.sync_entries);
        field("stack_sync_fallbacks", stack.sync_fallbacks);
        field("stack_sync_depth", stack.sync_depth);
        field("stack_frames", stack.frames);
        field("stack_last_native_request", stack.last_native_request);
        field("stack_last_work_request", stack.last_work_request);
        field("stack_last_fallback", stack.last_fallback);
        field("stack_last_headroom", stack.last_headroom);
        field("stack_native_reserved", stack.native_reserved);
        field("stack_work_reserved", stack.work_reserved);
        field("stack_mode", stack.mode);
        field("stack_native_limit", stack.native_limit);
        field("stack_work_budget", stack.work_budget);
        field("stack_reserve", stack.reserve);
        field("stack_sync_leaves", stack.sync_leaves);
        field("stack_limit_failures", stack.limit_failures);
        field("stack_exit_reclaims", stack.exit_reclaims);
        field("frame_frames", frame.frames);
        field("frame_used_bytes", frame.used_bytes);
        field("frame_peak_bytes", frame.peak_bytes);
        field("frame_pushes", frame.pushes);
        field("frame_pops", frame.pops);
        field("frame_grows", frame.grows);
        field("frame_allocations", frame.allocations);
        field("frame_exit_reclaims", frame.exit_reclaims);
        field("mailbox_queued", mailbox.queued);
        field("mailbox_pending", mailbox.pending);
        field("mailbox_saved_bytes", mailbox.saved_bytes);
        field("mailbox_sends", mailbox.sends);
        field("mailbox_receives", mailbox.receives);
        field("mailbox_timeouts", mailbox.timeouts);
        field("mailbox_suspensions", mailbox.suspensions);
        field("mailbox_resumes", mailbox.resumes);
        field("mailbox_cancellations", mailbox.cancellations);
        field("mailbox_exit_discards", mailbox.exit_discards);
#ifdef EBI_ENABLE_GC
        field("view_quota", views.quota);
        field("view_objects", views.objects);
        field("view_active_bytes", views.active_bytes);
        field("view_roots", views.roots);
        field("view_pins", views.pins);
        field("view_collections", views.collections);
        field("view_moved_objects", views.moved_objects);
        field("view_moved_bytes", views.moved_bytes);
        field("view_pinned_skips", views.pinned_skips);
        field("view_reclaimed_objects", views.reclaimed_objects);
        field("view_reclaimed_bytes", views.reclaimed_bytes);
        std::fputs(",\"gc\":true}\n", stderr);
#else
        std::fputs(",\"gc\":false}\n", stderr);
#endif
    }
};
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--ebi-dependencies")
        return dl_iterate_phdr(dependency, nullptr) || std::fflush(stdout) ? Failure : Success;

    Options options;
    if (!arguments(options, argc, argv)) {
        std::fputs("Invalid or repeated Ebi launcher option\n", stderr);
        return Usage;
    }
    ebi_rt_context* ctx{};
    if (ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, options.quota, options.quota)) {
        std::fputs("Ebi launcher could not create a process\n", stderr);
        return Failure;
    }
    Slot output;
    Stats stats;
    const auto format = ebi_boot_format();
    auto code = execute(ctx, options, output, format, stats.group);
    const auto status = stats.group.status;
    const bool finished = stats.finish(ctx);
    ebi_rt_v1_context_destroy(ctx);
    if (!finished || (code == Success && (!print(output, format) || std::fflush(stdout))))
        code = Failure;
    if (code == Exception) {
        auto* label = ebi_boot_label(status);
        if (!label || std::strpbrk(label, "\r\n"))
            label = "unknown";
        std::fprintf(stderr, "Ebi exception status=%" PRId32 " label=%s\n", status, label);
    } else if (code == Cancelled)
        std::fprintf(stderr, "Ebi cancelled status=%" PRId32 "\n", status);
    else if (code == Failure)
        std::fputs("Ebi launcher failed\n", stderr);
    if (options.stats && finished)
        stats.report(options, code);
    return code;
}
