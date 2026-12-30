// Linux user-space event groups enclose only the steady-state loop
// and its two clock reads. Instrumented builds are never timed for ratios.
#pragma once

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <linux/perf_event.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace local_probe {
using U64 = std::uint64_t;
struct Hardware {
    U64 nr, enabled, running;
    std::array<U64, 4> values;
};
static_assert(sizeof(Hardware) == 7 * sizeof(U64));
struct Row {
    Hardware counts;
    int first_cpu, last_cpu;
};
[[noreturn]] inline void fail(const char* operation) {
    std::fprintf(stderr, "PROBE_FAILURE operation=%s errno=%d %s\n", operation, errno,
                 std::strerror(errno));
    std::_Exit(90);
}

struct Group {
    std::array<int, 4> fd{};
    std::vector<Row> rows;
    int first_cpu = -1;
    U64 enabled = 0, running = 0;
    Group() {
        if (geteuid() == 0)
            fail("unprivileged-run-required");
        constexpr std::array<U64, 4> config{PERF_COUNT_HW_CPU_CYCLES, PERF_COUNT_HW_INSTRUCTIONS,
                                            PERF_COUNT_HW_BRANCH_INSTRUCTIONS,
                                            PERF_COUNT_HW_BRANCH_MISSES};
        for (std::size_t k = 0; k < config.size(); ++k) {
            perf_event_attr attr{};
            attr.size = sizeof(attr);
            attr.type = PERF_TYPE_HARDWARE;
            attr.config = config[k];
            attr.disabled = k == 0;
            attr.pinned = k == 0;
            attr.exclude_kernel = 1;
            attr.exclude_hv = 1;
            attr.exclude_guest = 1;
            attr.read_format =
                PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
            fd[k] = static_cast<int>(::syscall(SYS_perf_event_open, &attr, 0, -1,
                                               k == 0 ? -1 : fd[0], PERF_FLAG_FD_CLOEXEC));
            if (fd[k] < 0)
                fail("open");
        }
        rows.reserve(128);
    }
    void control(unsigned long operation) {
        if (::ioctl(fd[0], operation, PERF_IOC_FLAG_GROUP) != 0)
            fail("ioctl");
    }
    [[gnu::noinline]] void begin() {
        if (first_cpu != -1)
            fail("nested");
        first_cpu = ::sched_getcpu();
        if (first_cpu < 0)
            fail("getcpu");
        control(PERF_EVENT_IOC_RESET);
        control(PERF_EVENT_IOC_ENABLE);
        asm volatile("" ::: "memory");
    }
    [[gnu::noinline]] void end() {
        asm volatile("" ::: "memory");
        control(PERF_EVENT_IOC_DISABLE);
        Row row{};
        row.first_cpu = first_cpu;
        row.last_cpu = ::sched_getcpu();
        if (row.first_cpu < 0 || row.first_cpu != row.last_cpu)
            fail("migration");
        auto& h = row.counts;
        if (::read(fd[0], &h, sizeof(h)) != static_cast<ssize_t>(sizeof(h)) || h.nr != 4)
            fail("group-read");
        auto before_enabled = enabled, before_running = running;
        enabled = h.enabled;
        running = h.running;
        if (enabled <= before_enabled || running <= before_running)
            fail("clock");
        h.enabled -= before_enabled;
        h.running -= before_running;
        if (h.running > h.enabled)
            fail("bad-ratio");
        rows.push_back(row);
        first_cpu = -1;
    }
    ~Group() {
        if (first_cpu != -1)
            fail("unpaired");
        for (int i : fd)
            ::close(i);
        for (const auto& row : rows) {
            const auto& h = row.counts;
            std::fprintf(stderr, "PERF %d %d %lu %lu %lu %lu %lu %lu\n", row.first_cpu,
                         row.last_cpu, h.enabled, h.running, h.values[0], h.values[1], h.values[2],
                         h.values[3]);
        }
    }
};
inline Group& group() {
    static Group g;
    return g;
}
} // namespace local_probe
[[gnu::noinline]] inline void begin_perf() {
    local_probe::group().begin();
}
[[gnu::noinline]] inline void end_perf() {
    local_probe::group().end();
}
