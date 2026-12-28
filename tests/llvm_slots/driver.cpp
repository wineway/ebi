#include "ebi_runtime.h"

#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <utility>

using Status = uint32_t;
using Context = ebi_rt_context;

extern "C" {
Status ebi_5_slots_chain_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_5_slots_by_case_3(uint16_t*, Context*, uint8_t, uint8_t, uint8_t);
Status ebi_5_slots_by_if_3(uint16_t*, Context*, uint8_t, uint8_t, uint8_t);
Status ebi_5_slots_spin_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
Status ebi_5_slots_exchange_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
Status ebi_5_slots_sum_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
Status ebi_5_slots_nested_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_5_slots_finish_3(uint16_t*, Context*, uint8_t, uint8_t, uint8_t);
Status ebi_5_slots_fault_3(uint16_t*, Context*, uint8_t, uint8_t, uint8_t);
Status ebi_6_scalar_run_3(uint16_t*, Context*, uint32_t, uint8_t, uint8_t);
Status ebi_6_points_sum_coords_2(uint16_t*, Context*, uint8_t, uint8_t);
Status ebi_4_wide_wide_2(uint8_t*, Context*, uint8_t, uint8_t);
}

namespace {
constexpr uint16_t sentinel = 0xa55a;
constexpr uint8_t x = 17, y = 201;
constexpr size_t scalarStackBytes = 512 * 1024;

void check(bool ok, const std::string& what) {
    if (!ok)
        throw std::runtime_error(what);
}

struct Trial {
    std::string name;
    std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> ctx{nullptr,
                                                                       ebi_rt_v1_context_destroy};

    Trial(std::string label, uint64_t mode, uint64_t quota) : name(std::move(label)) {
        Context* raw = nullptr;
        check(!ebi_rt_v1_context_create(&raw, EBI_RT_ABI_V1, 0, 0), "context");
        ctx.reset(raw);
        ebi_rt_stack_config config{quota, mode, 1 << 20, 1 << 20, 0};
        check(!ebi_rt_v1_stack_configure(raw, &config), "configuration");
    }

    ebi_rt_stack_stats stats() const {
        ebi_rt_stack_stats s{};
        check(!ebi_rt_v1_stack_stats(&s, ctx.get()), name + " stats");
        return s;
    }

    void report(Status status, uint16_t result) const {
        auto s = stats();
        check(!status || result == sentinel, name + " partially published result");
        check(!s.frames && !s.used_bytes && !s.sync_depth && !s.native_bytes && !s.process_bytes &&
                  !s.work_reserved && !s.native_reserved && !s.exit_reclaims,
              name + " live storage at return");
        check(s.process_pushes == s.process_pops && s.native_pushes == s.native_pops &&
                  s.process_allocations == s.process_releases && s.sync_entries == s.sync_leaves,
              name + " unbalanced region or grant");
        ebi_rt_stats r{};
        check(!ebi_rt_v1_stats(&r, ctx.get()) && !r.live_handles && !r.allocations &&
                  !r.charged_bytes && !r.snapshots && !r.copied_bytes,
              name + " unexpected runtime resource");
        check(!ebi_rt_v1_process_enter(ctx.get()) && !ebi_rt_v1_process_leave(ctx.get()),
              name + " process still busy");
        std::cout << name << ' ' << s.mode << ' ' << status << ' ' << result << ' ' << s.quota
                  << ' ' << s.peak_bytes << ' ' << s.process_peak << ' ' << s.native_peak << ' '
                  << s.process_pushes << ' ' << s.process_pops << ' ' << s.native_pushes << ' '
                  << s.native_pops << ' ' << s.process_allocations << ' ' << s.process_releases
                  << ' ' << s.sync_entries << ' ' << s.sync_leaves << ' ' << s.sync_fallbacks << ' '
                  << s.limit_failures << '\n';
    }
};

// Observe the saved stack top and bytes in between calls on the same process.
// The second entry must run normally after an exception in an explicit after.
void recover(uint64_t mode) {
    Trial trial("recover", mode, 6);
    auto* ctx = trial.ctx.get();
    void* raw = nullptr;
    check(!ebi_rt_v1_stack_push(&raw, ctx, 2, 1, nullptr) && raw, "outer push");
    auto* data = static_cast<uint8_t*>(raw);
    data[0] = 43;
    data[1] = 237;
    auto intact = [&]() {
        auto s = trial.stats();
        check(s.frames == 1 && s.used_bytes == 2 && s.process_bytes == 2 && !s.native_bytes &&
                  !s.sync_depth && data[0] == 43 && data[1] == 237,
              "outer result overwritten");
    };
    uint16_t out = sentinel;
    check(ebi_5_slots_finish_3(&out, ctx, x, y, 0) == 1 && out == sentinel, "after failure");
    intact();
    auto status = ebi_5_slots_chain_2(&out, ctx, x, y);
    intact();
    check(!ebi_rt_v1_stack_pop(ctx, raw), "outer pop");
    trial.report(status, out);
}

// Even bare return addresses for 100,000 nested x86-64 calls exceed
// this thread stack. The Ebi data stack has a separate two-byte quota.
void scalar(uint64_t mode) {
    struct Run {
        uint64_t mode;
        std::exception_ptr error;
    } run{mode, {}};
    auto worker = [](void* data) -> void* {
        auto& task = *static_cast<Run*>(data);
        try {
            pthread_attr_t current;
            check(!pthread_getattr_np(pthread_self(), &current), "scalar thread attributes");
            size_t actual = 0;
            int read = pthread_attr_getstacksize(&current, &actual);
            pthread_attr_destroy(&current);
            check(!read && actual && actual <= scalarStackBytes, "unexpected scalar thread stack");
            for (uint32_t n : {0, 1, 10'000, 100'000, 1'000'000}) {
                Trial trial("scalar" + std::to_string(n), task.mode, 2);
                uint16_t result = sentinel;
                auto status = ebi_6_scalar_run_3(&result, trial.ctx.get(), n, x, y);
                trial.report(status, result);
            }
            Trial shortStack("scalar_limit", task.mode, 1);
            uint16_t result = sentinel;
            auto status = ebi_6_scalar_run_3(&result, shortStack.ctx.get(), 1, x, y);
            shortStack.report(status, result);
        } catch (...) {
            task.error = std::current_exception();
        }
        return nullptr;
    };
    pthread_attr_t attributes;
    check(!pthread_attr_init(&attributes), "thread attributes");
    int status = pthread_attr_setstacksize(&attributes, scalarStackBytes);
    pthread_t thread;
    if (!status)
        status = pthread_create(&thread, &attributes, worker, &run);
    pthread_attr_destroy(&attributes);
    check(!status && !pthread_join(thread, nullptr), "small-stack scalar trial");
    if (run.error)
        std::rethrow_exception(run.error);
}

void exercise(uint64_t mode) {
    auto run = [&](const std::string& name, uint64_t quota, auto entry, auto... args) {
        Trial trial(name, mode, quota);
        uint16_t result = sentinel;
        auto status = entry(&result, trial.ctx.get(), args...);
        trial.report(status, result);
    };
    run("chain", 2, ebi_5_slots_chain_2, x, y);
    run("short", 1, ebi_5_slots_chain_2, x, y);
    for (uint8_t flag : {0, 1}) {
        run("case" + std::to_string(flag), 2, ebi_5_slots_by_case_3, flag, x, y);
        run("if" + std::to_string(flag), 2, ebi_5_slots_by_if_3, flag, x, y);
    }
    run("nested", 4, ebi_5_slots_nested_2, x, y);
    run("nested_error", 4, ebi_5_slots_nested_2, 0, y);
    run("nested_limit", 3, ebi_5_slots_nested_2, x, y);
    run("finish", 4, ebi_5_slots_finish_3, x, y, 1);
    run("finish_error", 4, ebi_5_slots_finish_3, x, y, 0);
    run("finish_limit", 3, ebi_5_slots_finish_3, x, y, 1);
    run("fault", 4, ebi_5_slots_fault_3, x, y, 1);
    run("fault_error", 4, ebi_5_slots_fault_3, x, y, 0);
    run("fault_override", 3, ebi_5_slots_fault_3, x, y, 0);
    for (uint32_t n : {1, 10'000, 100'000, 1'000'000}) {
        run("spin" + std::to_string(n), 2, ebi_5_slots_spin_3, n, x, y);
        run("exchange" + std::to_string(n), 4, ebi_5_slots_exchange_3, n, x, y);
        run("mutual" + std::to_string(n), 4, ebi_5_slots_sum_3, n, x, y);
    }
    run("exchange_limit", 3, ebi_5_slots_exchange_3, 100'000, x, y);
    scalar(mode);
    recover(mode);
    run("points", 2, ebi_6_points_sum_coords_2, x, y);
    Trial wide("wide", mode, 2);
    uint8_t result = 0xa5;
    auto status = ebi_4_wide_wide_2(&result, wide.ctx.get(), x, y);
    wide.report(status, result);
}
} // namespace

int main() try {
    exercise(EBI_RT_MODE_PREEMPTIVE);
    exercise(EBI_RT_MODE_NONPREEMPTIVE);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
