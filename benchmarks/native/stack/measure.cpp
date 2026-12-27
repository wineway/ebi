// Time the public Ebi ABI. Both storage policies call the same linked code.
#include "ebi_mailbox.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

using Context = ebi_rt_context;
using Clock = std::chrono::steady_clock;
using Ns = std::chrono::nanoseconds;

extern "C" uint32_t ebi_6_points_sum_coords_2(uint16_t*, Context*, uint8_t, uint8_t);
extern "C" uint32_t ebi_4_wide_wide_2(uint8_t*, Context*, uint8_t, uint8_t);
extern "C" int32_t ebi_6_worker_wait_sum_2(uint16_t*, Context*, uint8_t, uint8_t);

struct Input {
    uint8_t x, y;
};
static_assert(sizeof(Input) == 2);

template <class T>
struct Answer {
    T value = static_cast<T>(0xffff);
    uint32_t status = UINT32_MAX;
};

// Keep the entry result distinct from the continuation's output. No stack
// or mailbox statistics are queried between the two clock reads.
[[gnu::always_inline]] inline uint32_t roundTrip(uint16_t* out, Context* ctx, uint8_t x,
                                                 uint8_t y) {
    uint16_t first = UINT16_MAX;
    if (ebi_6_worker_wait_sum_2(&first, ctx, x, y) != EBI_RESUME_WAITING || first != UINT16_MAX ||
        ebi_rt_v1_send_atom(ctx, "ready") != EBI_RT_OK)
        return UINT32_MAX;
    return ebi_rt_v1_resume(out, ctx);
}

// Stable driver symbols allow the linked-code check to find the direct
// calls and the two clock reads independently of C++ name mangling.
template <auto Entry, class T>
[[gnu::always_inline]] inline int64_t timed(Context* ctx, const Input* in, Answer<T>* out,
                                            size_t count) {
    const auto start = Clock::now();
    for (size_t i = 0; i < count; ++i)
        out[i].status = Entry(&out[i].value, ctx, in[i].x, in[i].y);
    return std::chrono::duration_cast<Ns>(Clock::now() - start).count();
}

extern "C" [[gnu::noinline]] int64_t time_points(Context* ctx, const Input* in,
                                                 Answer<uint16_t>* out, size_t count) {
    return timed<ebi_6_points_sum_coords_2>(ctx, in, out, count);
}
extern "C" [[gnu::noinline]] int64_t time_wide(Context* ctx, const Input* in, Answer<uint8_t>* out,
                                               size_t count) {
    return timed<ebi_4_wide_wide_2>(ctx, in, out, count);
}
extern "C" [[gnu::noinline]] int64_t time_worker(Context* ctx, const Input* in,
                                                 Answer<uint16_t>* out, size_t count) {
    return timed<roundTrip>(ctx, in, out, count);
}

namespace {
struct Request {
    int64_t delay, service;
};

template <auto Entry, class T>
int64_t requests(Context* ctx, const Input* in, Answer<T>* out, std::vector<Request>& trace,
                 Ns period) {
    // An open schedule keeps the next arrival independent of prior completions.
    const auto origin = Clock::now();
    auto end = origin;
    for (size_t i = 0; i < trace.size(); ++i) {
        const auto due = origin + period * int64_t(i);
        std::this_thread::sleep_until(due);
        const auto start = Clock::now();
        out[i].status = Entry(&out[i].value, ctx, in[i].x, in[i].y);
        end = Clock::now();
        trace[i] = {std::chrono::duration_cast<Ns>(start - due).count(),
                    std::chrono::duration_cast<Ns>(end - start).count()};
    }
    return std::chrono::duration_cast<Ns>(end - origin).count();
}

void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}

struct Batch {
    std::vector<Input> inputs;
    size_t requestCount;
    Ns period;
    unsigned order;
};

enum Phase { warm, throughput, latency };
enum class Policy { process, native, preemptive };

auto context(const ebi_rt_stack_config& config) {
    Context* ctx{};
    require(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0), "create context");
    std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)> owner(ctx,
                                                                         ebi_rt_v1_context_destroy);
    require(!ebi_rt_v1_stack_configure(ctx, &config), "configure context");
    return owner;
}

struct Snapshot {
    ebi_rt_stack_stats stack{};
    ebi_rt_mailbox_stats mail{};
    ebi_rt_frame_stats frame{};

    explicit Snapshot(Context* ctx) {
        require(!ebi_rt_v1_stack_stats(&stack, ctx) && !ebi_rt_v1_mailbox_stats(&mail, ctx) &&
                    !ebi_rt_v1_frame_stats(&frame, ctx),
                "read counters");
    }

    void write() const {
        const auto& s = stack;
        const auto& m = mail;
        std::cout << '[' << s.quota << ',' << s.mode << ',' << s.native_limit << ','
                  << s.work_budget << ',' << s.reserve << ',' << s.peak_bytes << ','
                  << s.process_peak << ',' << s.native_peak << ',' << s.process_pushes << ','
                  << s.process_pops << ',' << s.native_pushes << ',' << s.native_pops << ','
                  << s.process_allocations << ',' << s.process_releases << ',' << s.sync_entries
                  << ',' << s.sync_leaves << ',' << s.sync_fallbacks << ',' << s.last_fallback
                  << ',' << s.last_native_request << ',' << s.last_work_request << ','
                  << s.last_headroom << ',' << s.used_bytes << ',' << s.frames << ','
                  << s.sync_depth << ',' << s.process_bytes << ',' << s.native_bytes << ','
                  << s.work_reserved << ',' << s.native_reserved << ',' << s.limit_failures << ','
                  << s.exit_reclaims << ',' << m.queued << ',' << m.pending << ',' << m.saved_bytes
                  << ',' << m.sends << ',' << m.receives << ',' << m.timeouts << ','
                  << m.suspensions << ',' << m.resumes << ',' << m.cancellations << ','
                  << m.exit_discards << ',' << frame.frames << ',' << frame.used_bytes << ','
                  << frame.peak_bytes << ',' << frame.pushes << ',' << frame.pops << ','
                  << frame.grows << ',' << frame.allocations << ',' << frame.exit_reclaims << ']';
    }
};

// Run once per policy on a separate context before timing this input batch.
// Observe the retained caller slot before send, after send and after resume.
std::vector<Snapshot> inspectWait(const ebi_rt_stack_config& config, Input in, bool native) {
    auto owner = context(config);
    auto* ctx = owner.get();
    std::vector<Snapshot> snapshots;
    uint16_t first = UINT16_MAX, result = UINT16_MAX;
    require(ebi_6_worker_wait_sum_2(&first, ctx, in.x, in.y) == EBI_RESUME_WAITING &&
                first == UINT16_MAX,
            "wait_sum did not suspend");
    for (unsigned sent : {0, 1}) {
        if (sent)
            require(!ebi_rt_v1_send_atom(ctx, "ready"), "send ready");
        const auto& [s, m, f] = snapshots.emplace_back(ctx);
        require(s.frames == 1 && s.used_bytes == 2 && s.process_bytes == 2 &&
                    s.process_pushes == (native ? 1u : 2u) &&
                    s.process_pops + 1 == s.process_pushes && s.native_pushes == native &&
                    s.native_pops == native && !s.native_bytes && !s.sync_depth &&
                    !s.native_reserved && !s.work_reserved && s.sync_entries == native &&
                    s.sync_leaves == native && s.sync_fallbacks == !native && m.suspensions == 1 &&
                    m.pending == 1 && !m.saved_bytes && m.sends == sent && m.queued == sent &&
                    !m.resumes && !m.receives && f.frames == 1 && f.used_bytes &&
                    f.used_bytes == f.peak_bytes && f.pushes == 1 && !f.pops,
                "invalid parked result slot or mailbox");
    }
    require(!ebi_rt_v1_resume(&result, ctx) && result == 2 * (in.x + in.y) && first == UINT16_MAX,
            "incorrect resumed result");
    snapshots.emplace_back(ctx);
    return snapshots;
}

template <auto Entry, class T>
void sample(const Batch& batch, bool worker, const char* name, Policy policy, Phase phase,
            int64_t (*run)(Context*, const Input*, Answer<T>*, size_t)) {
    constexpr uint64_t allowance = 1 << 20;
    const bool waiting = std::string_view(name) == "worker";
    const bool native = policy == Policy::native;
    const bool preemptive = policy == Policy::preemptive;
    const ebi_rt_stack_config config{
        waiting ? 4u : 2u, preemptive ? EBI_RT_MODE_PREEMPTIVE : EBI_RT_MODE_NONPREEMPTIVE,
        policy == Policy::process ? 0 : allowance, allowance, EBI_RT_STACK_MIN_RESERVE};
    std::vector<Snapshot> snapshots;
    if (waiting && phase == warm)
        snapshots = inspectWait(config, batch.inputs.front(), native);
    auto owner = context(config);
    auto* ctx = owner.get();
    const size_t count = phase == latency ? batch.requestCount : batch.inputs.size();
    std::vector<Answer<T>> answers(count);
    std::vector<Request> trace(phase == latency ? count : 0);
    const auto cpu = sched_getcpu();
    const auto* inputs = batch.inputs.data();
    const auto ns = phase == latency
                        ? requests<Entry>(ctx, inputs, answers.data(), trace, batch.period)
                        : run(ctx, inputs, answers.data(), count);
    require(cpu >= 0 && cpu == sched_getcpu() && ns > 0, "CPU or clock changed");

    uint64_t sum = 0, errors = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto [x, y] = inputs[i];
        int expected = waiting ? 2 * (x + y) : std::is_same_v<T, uint16_t> ? x + y : (y - x > 64);
        errors += answers[i].status != 0 || answers[i].value != expected;
        sum += answers[i].value;
    }
    Snapshot final(ctx);
    const auto& [s, m, f] = final;
    require(s.quota == config.quota && s.mode == config.mode &&
                s.native_limit == config.native_limit && s.work_budget == config.work_budget &&
                s.reserve == config.reserve,
            "configuration changed");
    require(s.peak_bytes == config.quota && !s.frames && !s.used_bytes && !s.process_bytes &&
                !s.native_bytes && !s.sync_depth && !s.work_reserved && !s.native_reserved &&
                !s.limit_failures && !s.exit_reclaims && s.sync_entries == s.sync_leaves &&
                s.process_pushes == s.process_pops && s.native_pushes == s.native_pops &&
                s.process_allocations == s.process_releases,
            "stack quota or recovery");
    const auto waits = waiting ? count : 0;
    require(!f.frames && !f.used_bytes && !f.exit_reclaims && f.pushes == waits &&
                f.pops == waits && f.grows == waiting && f.allocations == waiting &&
                bool(f.peak_bytes) == waiting,
            "resident frame recovery or segment reuse");
    const auto calls = count + waits;
    const auto fallback = native       ? EBI_RT_FALLBACK_NONE
                          : preemptive ? EBI_RT_FALLBACK_PREEMPTIVE
                                       : EBI_RT_FALLBACK_LIMIT;
    require(s.native_pushes == (native ? calls : 0) && s.sync_entries == s.native_pushes &&
                s.native_peak == (native ? 2u : 0u) && s.sync_fallbacks == (native ? 0 : calls) &&
                s.process_pushes == waits + s.sync_fallbacks && s.last_fallback == fallback &&
                s.process_peak == (native ? (waiting ? 2u : 0u) : config.quota) &&
                bool(s.process_allocations) == bool(s.process_pushes),
            "unexpected storage or dispatch");
    require(m.sends == waits && m.receives == waits && m.suspensions == waits &&
                m.resumes == waits && !m.queued && !m.pending && !m.saved_bytes && !m.timeouts &&
                !m.cancellations && !m.exit_discards,
            "mailbox not drained");

    std::cout << (worker ? "pthread" : "main") << ' ' << name << ' '
              << (preemptive ? "preemptive"
                  : native   ? "native"
                             : "process")
              << ' ' << phase << ' ' << cpu << ' ' << count << ' ' << ns << ' ' << sum << ' '
              << errors << ' ';
    final.write();
    std::cout << " [";
    for (size_t i = 0; i < snapshots.size(); ++i) {
        if (i)
            std::cout << ',';
        snapshots[i].write();
    }
    std::cout << "] [";
    for (size_t i = 0; i < trace.size(); ++i)
        std::cout << (i ? ",[" : "[") << trace[i].delay << ',' << trace[i].service << ','
                  << answers[i].status << ']';
    std::cout << "]\n";
    require(!errors, "wrong Ebi result");
}

void profiles(const Batch& batch, bool worker) {
    require((getpid() != gettid()) == worker, "wrong thread");
    const unsigned bits = batch.order >> (worker ? 2 : 0);
    const bool pointsFirst = bits & 1, wideFirst = bits & 2;
    const bool waitFirst = batch.order & (worker ? 64 : 32);
    auto select = [](bool native) {
        return native ? Policy::native : Policy::process;
    };
    for (auto phase : {warm, throughput, latency}) {
        for (auto native : {pointsFirst, !pointsFirst})
            sample<ebi_6_points_sum_coords_2>(batch, worker, "points", select(native), phase,
                                              time_points);
        for (auto native : {wideFirst, !wideFirst})
            sample<ebi_4_wide_wide_2>(batch, worker, "wide", select(native), phase, time_wide);
        for (auto native : {waitFirst, !waitFirst})
            sample<roundTrip>(batch, worker, "worker", select(native), phase, time_worker);
        // This scheduler mode is a separate control, excluded from paired ratios.
        sample<ebi_6_points_sum_coords_2>(batch, worker, "points", Policy::preemptive, phase,
                                          time_points);
        sample<ebi_4_wide_wide_2>(batch, worker, "wide", Policy::preemptive, phase, time_wide);
        sample<roundTrip>(batch, worker, "worker", Policy::preemptive, phase, time_worker);
    }
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 5, "expected input file, requests, period and order");
    std::ifstream file(argv[1], std::ios::binary | std::ios::ate);
    const std::streamoff bytes = file.tellg();
    require(bytes > 0 && bytes % sizeof(Input) == 0, "invalid input");
    Batch batch{std::vector<Input>(size_t(bytes) / sizeof(Input)), std::stoull(argv[2]),
                Ns(std::stoll(argv[3])), unsigned(std::stoul(argv[4]))};
    file.seekg(0);
    file.read(reinterpret_cast<char*>(batch.inputs.data()), bytes);
    require(file && batch.requestCount && batch.requestCount <= batch.inputs.size() &&
                batch.period.count() > 0,
            "bad batch");
    // Keep libc's single-thread fast paths from changing in the middle of a pair.
    std::thread([] {}).join();
    const bool workerFirst = batch.order & 16;
    for (bool worker : {workerFirst, !workerFirst}) {
        if (!worker) {
            profiles(batch, false);
            continue;
        }
        std::exception_ptr failure;
        std::thread([&] {
            try {
                profiles(batch, true);
            } catch (...) {
                failure = std::current_exception();
            }
        }).join();
        if (failure)
            std::rethrow_exception(failure);
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
