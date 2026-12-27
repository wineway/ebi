// Drive the unmodified Ebi objects against the production runtime. Addresses
// in the diagnostics are historical observations and are never dereferenced.
#include "ebi_runtime.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using Context = ebi_rt_context;
using Status = uint32_t;
using Stats = ebi_rt_stack_stats;

extern "C" {
Status ebi_6_points_sum_coords_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_6_points_main_0(uint16_t*, Context*);
Status ebi_4_wide_wide_2(uint8_t*, Context*, uint8_t, uint8_t);
Status ebi_11_stack_cases_narrow_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_11_stack_cases_nested_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_11_stack_cases_fault_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_11_stack_cases_loop_3(uint8_t*, Context*, uint32_t, uint8_t, uint8_t);
}

namespace {
// Ebi entry statuses differ from the runtime's internal result codes.
constexpr Status success = 0, badarith = 1, badarg = 2, notOwner = 8, closed = 9, systemLimit = 12;
constexpr uint16_t sentinel = 0xa55a;
constexpr uint8_t byteSentinel = 0xa5;
constexpr uint64_t ample = 1 << 20;

void require(bool ok, const std::string& message) {
    if (!ok)
        throw std::runtime_error(message);
}

struct ThreadStack {
    uintptr_t start{};
    size_t bytes{};

    ThreadStack() {
        pthread_attr_t attributes;
        require(!pthread_getattr_np(pthread_self(), &attributes), "pthread_getattr_np");
        void* base = nullptr;
        int result = pthread_attr_getstack(&attributes, &base, &bytes);
        pthread_attr_destroy(&attributes);
        require(!result && base && bytes >= 2, "pthread_attr_getstack");
        start = reinterpret_cast<uintptr_t>(base);
    }

    bool contains(uint64_t address) const {
        return address >= start && address - start <= bytes - 2;
    }
};

struct Policy {
    const char* name;
    uint64_t mode;
    uint64_t fallback;
    uint64_t limit = ample;
    uint64_t work = ample;
    uint64_t reserve = 0;
};

constexpr uint64_t synchronous = EBI_RT_MODE_NONPREEMPTIVE;
constexpr Policy native{"native", synchronous, EBI_RT_FALLBACK_NONE};
constexpr Policy preemptive{"preemptive", EBI_RT_MODE_PREEMPTIVE, EBI_RT_FALLBACK_PREEMPTIVE};
constexpr Policy unknown{"unknown", EBI_RT_MODE_UNKNOWN, EBI_RT_FALLBACK_UNKNOWN};
constexpr Policy baseline{"baseline", synchronous, EBI_RT_FALLBACK_LIMIT, 0};

// Each trial has fresh counters. Give the independent buffer allocator zero
// quota, including when the data stack has space.
struct Trial {
    std::string label;
    Policy policy;
    uint64_t quota;
    std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> owner{nullptr,
                                                                         ebi_rt_v1_context_destroy};

    Trial(std::string name, Policy p, uint64_t bytes)
        : label(std::move(name) + "." + p.name), policy(p), quota(bytes) {
        Context* context = nullptr;
        require(ebi_rt_v1_context_create(&context, EBI_RT_ABI_V1, 0, 0) == EBI_RT_OK, "create");
        owner.reset(context);
        const ebi_rt_stack_config config{quota, p.mode, p.limit, p.work, p.reserve};
        require(ebi_rt_v1_stack_configure(context, &config) == EBI_RT_OK, label + " configure");
    }
    operator Context*() const { return owner.get(); }

    Stats check(uint64_t pushes, uint64_t peak, uint64_t failures = 0, bool bounded = true) const {
        static const ThreadStack thread;
        Stats s{};
        require(ebi_rt_v1_stack_stats(&s, *this) == EBI_RT_OK, label + " counters");
        require(s.quota == quota && s.mode == policy.mode && s.native_limit == policy.limit &&
                    s.work_budget == policy.work,
                label + " configuration");
        require(!s.frames && !s.used_bytes && !s.process_bytes && !s.native_bytes &&
                    !s.sync_depth && !s.native_reserved && !s.work_reserved && !s.exit_reclaims,
                label + " stack or interval leaked before context exit");
        require(s.native_pops == s.native_pushes && s.process_pops == s.process_pushes &&
                    s.sync_leaves == s.sync_entries && s.process_allocations == s.process_releases,
                label + " unbalanced cleanup");
        require(s.peak_bytes == peak && s.limit_failures == failures, label + " logical quota");
        const bool onNative = bounded && policy.fallback == EBI_RT_FALLBACK_NONE;
        require(s.native_pushes == (onNative ? pushes : 0) &&
                    s.process_pushes == (onNative ? 0 : pushes) &&
                    s.native_peak == (onNative ? peak : 0) &&
                    s.process_peak == (onNative ? 0 : peak),
                label + " wrong storage or repeated operation");
        require(bool(s.process_allocations) == bool(s.process_pushes),
                label + " unexpected dedicated stack allocation");
        require(bool(s.last_native_address) == bool(s.native_pushes) &&
                    bool(s.last_process_address) == bool(s.process_pushes),
                label + " missing or unexpected address");
        if (s.native_pushes)
            require(thread.contains(s.last_native_address), label + " outside pthread stack");
        if (s.process_pushes)
            require(!thread.contains(s.last_process_address),
                    label + " process slot on pthread stack");
        if (!bounded)
            require(!s.sync_entries, label + " unbounded interval granted");
        else if (pushes) {
            require(s.last_fallback == policy.fallback, label + " selection reason");
            if (onNative)
                require(s.sync_entries && !s.sync_fallbacks, label + " missing native grant");
            else
                require(!s.sync_entries && s.sync_fallbacks, label + " missing fallback");
        }
        ebi_rt_stats resources{};
        require(ebi_rt_v1_stats(&resources, *this) == EBI_RT_OK && !resources.allocations &&
                    !resources.charged_bytes && !resources.live_handles && !resources.snapshots &&
                    !resources.copied_bytes,
                label + " unexpected buffer use");
        require(!ebi_rt_v1_process_enter(*this) && !ebi_rt_v1_process_leave(*this),
                label + " process still held on return");
        return s;
    }

    void record(Status status, uint64_t value, const Stats& s) const {
        std::cout << label << ' ' << status << ' ' << value << ' ' << s.quota << ' ' << s.mode
                  << ' ' << s.native_limit << ' ' << s.work_budget << ' ' << s.reserve << ' '
                  << s.peak_bytes << ' ' << s.process_peak << ' ' << s.native_peak << ' '
                  << s.process_pushes << ' ' << s.process_pops << ' ' << s.native_pushes << ' '
                  << s.native_pops << ' ' << s.process_allocations << ' ' << s.process_releases
                  << ' ' << s.sync_entries << ' ' << s.sync_leaves << ' ' << s.sync_fallbacks << ' '
                  << s.last_fallback << ' ' << s.last_native_request << ' ' << s.last_work_request
                  << ' ' << s.last_headroom << ' ' << s.limit_failures << ' ' << s.used_bytes << ' '
                  << s.frames << ' ' << s.sync_depth << ' ' << s.exit_reclaims << '\n';
    }
    Stats report(Status status, uint64_t value, uint64_t pushes, uint64_t peak,
                 uint64_t failures = 0, bool bounded = true) const {
        const auto s = check(pushes, peak, failures, bounded);
        record(status, value, s);
        return s;
    }
};

void exhaustive(Policy policy) {
    Trial points("pairs", policy, 2), intervals("intervals", policy, 2);
    uint64_t total = 0, count = 0;
    for (int x = 0; x <= 255; ++x) {
        for (int y = 0; y <= 255; ++y) {
            uint16_t sum = sentinel;
            uint8_t wide = byteSentinel;
            if (ebi_6_points_sum_coords_2(&sum, points, x, y) != success || sum != x + y ||
                ebi_4_wide_wide_2(&wide, intervals, x, y) != success || wide != (y - x > 64))
                throw std::runtime_error(points.label + " mismatch at " + std::to_string(x) + "," +
                                         std::to_string(y));
            total += sum;
            count += wide;
        }
    }
    points.report(success, total, 65536, 2);
    intervals.report(success, count, 65536, 2);
}

template <typename T>
void boundaries(const std::string& name, Status (*operation)(T*, Context*, uint8_t, uint8_t),
                uint8_t y, unsigned expected, uint64_t bytes, uint64_t work) {
    require(bytes && work && bytes <= ample && work <= ample, name + " invalid estimate");
    // One unit less of either estimate must select process storage before
    // constructing the pair. A huge reserve tests physical headroom separately.
    for (uint64_t quota : {2, 1}) {
        uint64_t rawSpace = 0;
        for (Policy policy : std::array{
                 Policy{"exact", synchronous, EBI_RT_FALLBACK_NONE, bytes, work},
                 Policy{"frame-short", synchronous, EBI_RT_FALLBACK_LIMIT, bytes - 1, work},
                 Policy{"work-short", synchronous, EBI_RT_FALLBACK_BUDGET, bytes, work - 1},
                 Policy{"headroom", synchronous, EBI_RT_FALLBACK_HEADROOM, bytes, work, UINT64_MAX},
                 Policy{"room-fit", synchronous, EBI_RT_FALLBACK_NONE, bytes, work},
                 Policy{"room-short", synchronous, EBI_RT_FALLBACK_HEADROOM, bytes, work}}) {
            // Replay the identical call site with an adjusted physical reserve.
            const bool room = std::string_view(policy.name).starts_with("room-");
            if (room)
                policy.reserve = rawSpace - bytes + (policy.fallback == EBI_RT_FALLBACK_HEADROOM);
            Trial trial(name + (quota == 2 ? "-fit" : "-short"), policy, quota);
            constexpr T mark = sizeof(T) == 1 ? byteSentinel : sentinel;
            T output = mark;
            Status status = operation(&output, trial, 1, y);
            const bool fits = quota == 2;
            require(status == (fits ? success : systemLimit) && output == (fits ? expected : mark),
                    trial.label + " entry result");
            auto s = trial.report(status, output, fits, fits ? 2 : 0, !fits);
            require(s.last_native_request == bytes && s.last_work_request == work &&
                        s.last_fallback == policy.fallback,
                    trial.label + " estimate mismatch");
            if (room)
                require(s.last_headroom == rawSpace - policy.reserve, trial.label + " headroom");
            else if (policy.fallback == EBI_RT_FALLBACK_NONE) {
                require(s.last_headroom > bytes, trial.label + " insufficient initial space");
                rawSpace = s.reserve + s.last_headroom;
            }
        }
    }
}

void entryChecks(Policy policy) {
    Trial main("main", policy, 2);
    uint16_t value = sentinel;
    require(ebi_6_points_main_0(&value, main) == success && value == 3, main.label);
    main.report(success, value, 1, 2);

    Trial invalid("invalid", policy, 0);
    value = sentinel;
    for (int bound : {0, 255}) {
        require(ebi_11_stack_cases_narrow_2(&value, invalid, bound, 42) == badarg &&
                    value == sentinel &&
                    ebi_11_stack_cases_narrow_2(&value, invalid, 42, bound) == badarg &&
                    value == sentinel,
                invalid.label + " input guard must precede stack reservation");
    }
    require(ebi_6_points_sum_coords_2(nullptr, invalid, 1, 2) == badarg &&
                ebi_6_points_sum_coords_2(&value, nullptr, 1, 2) == badarg && value == sentinel,
            invalid.label + " null pointer checks");
    invalid.report(badarg, value, 0, 0);

    Trial valid("narrow", policy, 2);
    require(ebi_11_stack_cases_narrow_2(&value, valid, 1, 254) == success && value == 255,
            valid.label);
    valid.report(success, value, 1, 2);
}

void unwind(Policy policy) {
    uint16_t value = sentinel;
    Trial nested("nested", policy, 4);
    require(ebi_11_stack_cases_nested_2(&value, nested, 23, 199) == success &&
                value == 23 * 256 + 199,
            nested.label + " outer result overwritten");
    nested.report(success, value, 2, 4);

    // The inner constructor divides by Y before writing to its result slot.
    // Three bytes must therefore fail on reservation, before division.
    for (uint64_t quota : {3, 4}) {
        Trial trial("fault-" + std::to_string(quota), policy, quota);
        const bool fits = quota == 4;
        value = sentinel;
        Status status = ebi_11_stack_cases_fault_2(&value, trial, 23, 0);
        require(status == (fits ? badarith : systemLimit) && value == sentinel,
                trial.label + " first failure or output slot");
        trial.report(status, value, fits ? 2 : 1, fits ? 4 : 2, !fits);

        // Continued execution on this same context must recover its full quota.
        auto retry = fits ? ebi_11_stack_cases_fault_2 : ebi_6_points_sum_coords_2;
        require(retry(&value, trial, 23, 19) == success && value == 42, trial.label + " reuse");
        trial.label += ".recovered";
        trial.report(success, value, fits ? 4 : 2, fits ? 4 : 2, !fits);
    }
}

void preserveOuter() {
    Trial trial("outer", unknown, 6);
    trial.label = "outer.mixed";
    void* slot = nullptr;
    require(!ebi_rt_v1_stack_push(&slot, trial, 2, 1, nullptr) && slot, "outer push");
    auto* outer = static_cast<uint8_t*>(slot);
    outer[0] = 0x35;
    outer[1] = 0xc8;
    // Change scheduler policy on one context while a process slot remains live.
    // Both an inner reservation failure and a constructor failure must unwind
    // exactly to this slot, including when the inner frame was native.
    uint64_t process = 1, granted = 0, limits = 0;
    Stats s{};
    for (Policy p : {unknown, preemptive, native, baseline, native}) {
        for (uint64_t quota : {5, 6}) {
            const ebi_rt_stack_config config{quota, p.mode, p.limit, p.work, p.reserve};
            require(!ebi_rt_v1_stack_configure(trial, &config), "outer configure");
            uint16_t value = sentinel;
            const auto status = ebi_11_stack_cases_fault_2(&value, trial, 23, 0);
            require(status == (quota == 5 ? systemLimit : badarith) && value == sentinel &&
                        outer[0] == 0x35 && outer[1] == 0xc8,
                    "outer damaged during unwind");
            (p.fallback == EBI_RT_FALLBACK_NONE ? granted : process) += quota == 5 ? 1 : 2;
            limits += quota == 5;
            require(!ebi_rt_v1_stack_stats(&s, trial) && s.frames == 1 && s.used_bytes == 2 &&
                        s.process_bytes == 2 && !s.native_bytes && !s.sync_depth &&
                        s.last_fallback == p.fallback && s.native_pushes == granted &&
                        s.native_pops == granted && s.process_pushes == process &&
                        s.process_pops == process - 1 && s.limit_failures == limits,
                    "outer depth or storage changed");
        }
    }
    require(!ebi_rt_v1_stack_pop(trial, slot) && !ebi_rt_v1_stack_stats(&s, trial) &&
                !s.used_bytes && !s.frames && !s.work_reserved && !s.native_reserved &&
                s.process_pushes == s.process_pops && s.process_allocations == s.process_releases &&
                s.peak_bytes == 6 && s.native_peak == 4 && s.process_peak == 6,
            "outer cleanup");
    trial.record(success, 10, s);
}

void processOwnership() {
    Trial busy("busy", native, 2);
    require(!ebi_rt_v1_process_enter(busy), "acquire process");
    uint16_t value = sentinel;
    require(ebi_6_points_sum_coords_2(&value, busy, 1, 2) == notOwner && value == sentinel,
            "public entry allowed process reentry");
    Status other{};
    std::thread([&] { other = ebi_6_points_sum_coords_2(&value, busy, 1, 2); }).join();
    require(other == notOwner && value == sentinel && !ebi_rt_v1_process_leave(busy),
            "foreign worker acquired a busy process");
    auto s = busy.report(notOwner, value, 0, 0);
    require(!s.sync_entries && !s.sync_fallbacks, "dispatch before process ownership");
    require(ebi_6_points_sum_coords_2(&value, busy, 1, 2) == success && value == 3,
            "public entry did not recover");
    busy.label += ".recovered";
    busy.report(success, value, 1, 2);

    // A cancellation may retire the process during a segment. The live slot
    // belongs to its worker until leave, while new public calls must fail.
    Trial cancel("cancel", preemptive, 2);
    void* slot = nullptr;
    require(!ebi_rt_v1_process_enter(cancel) &&
                !ebi_rt_v1_stack_push(&slot, cancel, 2, 1, nullptr) && slot,
            "active segment");
    *static_cast<uint8_t*>(slot) = byteSentinel;
    int32_t exitStatus{};
    std::thread([&] { exitStatus = ebi_rt_v1_context_exit(cancel); }).join();
    require(exitStatus == EBI_RT_NOT_OWNER && !ebi_rt_v1_stack_stats(&s, cancel) && s.frames == 1 &&
                !s.exit_reclaims && !s.sync_entries && !s.sync_fallbacks,
            "foreign worker changed process state during cancellation");
    value = sentinel;
    require(!ebi_rt_v1_context_exit(cancel) &&
                ebi_6_points_sum_coords_2(&value, cancel, 1, 2) == closed && value == sentinel &&
                !ebi_rt_v1_stack_stats(&s, cancel) && s.frames == 1 && s.used_bytes == 2 &&
                !s.exit_reclaims && !s.sync_entries && !s.sync_fallbacks &&
                *static_cast<uint8_t*>(slot) == byteSentinel,
            "premature reclamation or closed process reentry");
    require(!ebi_rt_v1_process_leave(cancel) && !ebi_rt_v1_stack_stats(&s, cancel) && !s.frames &&
                !s.used_bytes && s.exit_reclaims == 1 && s.process_pops == 1 &&
                s.process_allocations == s.process_releases,
            "segment exit did not drain stack");
    cancel.record(closed, value, s);
}

void tail(Policy policy) {
    for (uint32_t n : {1, 10000, 100000, 100001}) {
        Trial trial("loop-" + std::to_string(n), policy, 2);
        uint8_t result = byteSentinel;
        require(ebi_11_stack_cases_loop_3(&result, trial, n, 23, 199) == success &&
                    result == (n % 2 ? 199 : 23),
                trial.label);
        trial.report(success, result, n, 2, 0, false);
    }
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 5, "expected frame and work estimates for sum_coords and wide");
    std::cout << "case status result quota mode native_limit work_budget reserve peak_bytes "
                 "process_peak native_peak process_pushes process_pops native_pushes native_pops "
                 "process_allocations process_releases sync_entries sync_leaves sync_fallbacks "
                 "last_fallback last_native_request last_work_request last_headroom "
                 "limit_failures used_bytes frames sync_depth exit_reclaims\n";
    boundaries("sum", ebi_6_points_sum_coords_2, 2, 3, std::stoull(argv[1]), std::stoull(argv[2]));
    boundaries("wide", ebi_4_wide_wide_2, 66, 1, std::stoull(argv[3]), std::stoull(argv[4]));
    for (Policy policy : {native, preemptive, unknown, baseline}) {
        exhaustive(policy);
        entryChecks(policy);
        unwind(policy);
    }
    tail(native);
    tail(preemptive);
    preserveOuter();
    processOwnership();
    return 0;
} catch (const std::exception& e) {
    std::cerr << "LLVM stack: " << e.what() << '\n';
    return 1;
}
