// VM05-07. Invoke the emitted objects directly. Link wrappers log calls from
// Ebi and delegate every operation to the production runtime.
#include "ebi_mailbox.h"
#ifndef EBI_VM_BASELINE
#include "../llvm_frames.hpp"
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <source_location>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using Context = ebi_rt_context;
using Handle = ebi_rt_handle;
using Binary = ebi_rt_binary;
using Pair = std::array<uint32_t, 2>;
using Triple = std::array<uint32_t, 3>;

extern "C" {
int32_t ebi_11_edge_result_source_3(int32_t*, uint8_t, int32_t, uint8_t);
int32_t ebi_11_edge_result_plain_3(int32_t*, uint8_t, int32_t, uint8_t);
int32_t ebi_11_edge_result_ordinary_4(int32_t*, uint8_t, int32_t, uint8_t, int32_t);
int32_t ebi_11_edge_result_conditional_3(uint8_t*, uint8_t, int32_t, uint8_t);
int32_t ebi_11_edge_result_by_case_3(uint8_t*, uint8_t, int32_t, uint8_t);
int32_t ebi_11_edge_result_last_3(int32_t*, uint8_t, int32_t, uint8_t);
int32_t ebi_11_edge_result_bound_4(int32_t*, uint8_t, int32_t, uint8_t, int32_t);
int32_t ebi_11_edge_result_bound_case_4(int32_t*, uint8_t, int32_t, uint8_t, int32_t);
int32_t ebi_11_edge_result_partial_3(int32_t*, uint8_t, int32_t, uint8_t);
int32_t ebi_11_edge_result_partial_case_3(int32_t*, uint8_t, int32_t, uint8_t);
int32_t ebi_11_edge_result_repeated_2(Pair*, uint32_t, uint32_t);
int32_t ebi_11_edge_result_repeated_case_2(Pair*, uint32_t, uint32_t);
int32_t ebi_11_edge_result_nested_2(Triple*, uint32_t, uint32_t);
int32_t ebi_11_edge_result_nested_case_2(Triple*, uint32_t, uint32_t);
int32_t ebi_9_edge_wait_run_3(int32_t*, Context*, uint8_t, int32_t, uint8_t);
int32_t ebi_10_edge_owner_move_3(Binary*, Context*, uint32_t, uint32_t, uint8_t);
int32_t ebi_10_edge_owner_by_case_3(Binary*, Context*, uint32_t, uint32_t, uint8_t);
int32_t ebi_10_edge_owner_guarded_3(uint32_t*, Context*, uint32_t, uint8_t, uint8_t);
int32_t ebi_10_edge_owner_replaced_1(uint32_t*, Context*, uint32_t);
int32_t ebi_10_edge_owner_pending_1(Binary*, Context*, uint8_t);
int32_t ebi_10_edge_owner_inspect_1(Binary*, Context*, uint32_t);
int32_t ebi_10_edge_owner_sequence_1(uint32_t*, Context*, uint32_t);
int32_t ebi_10_edge_owner_conditional_1(uint32_t*, Context*, uint32_t);
int32_t ebi_13_edge_retained_handed_2(Binary*, Context*, uint32_t, uint8_t);
int32_t ebi_13_edge_retained_parked_2(uint8_t*, Context*, uint8_t, uint8_t);
int32_t ebi_13_edge_retained_handoff_2(uint32_t*, Context*, uint8_t, uint8_t);
}

static std::string trace;
static std::vector<Handle> handles;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "Failure at %s line %u, trace %s\n", site.file_name(), site.line(),
                     trace.c_str());
        std::exit(1);
    }
}

static auto context(uint64_t quota) {
    trace.clear();
    handles.clear();
    Context* ctx{};
    check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 8) == EBI_RT_OK);
    return std::unique_ptr<Context, decltype(&ebi_rt_v1_context_destroy)>(
        ctx, ebi_rt_v1_context_destroy);
}

// Keep track of handle identity across borrows and moves, independent of
// the context serial number. A second drop must be visible even if harmless.
static int32_t logEvent(std::string operation, Handle h, int32_t status) {
    if (!trace.empty())
        trace += ',';
    trace += operation;
    if (h) {
        auto it = std::find(handles.begin(), handles.end(), h);
        check(it != handles.end());
        trace += char('A' + (it - handles.begin()));
    }
    if (status)
        trace += "!" + std::to_string(status);
    return status;
}

extern "C" {
int32_t __real_ebi_rt_v1_alloc(Handle*, Context*, uint64_t);
int32_t __real_ebi_rt_v1_read(Binary*, Context*, Handle, uint64_t, uint64_t);
int32_t __real_ebi_rt_v1_write(Context*, Handle, uint64_t, const uint8_t*, uint64_t);
int32_t __real_ebi_rt_v1_free(Context*, Handle);
int32_t __real_ebi_rt_v1_drop(Context*, Handle);
int32_t __real_ebi_rt_v1_freeze(Binary*, Context*, Handle);
void __real_ebi_rt_v1_release_binary(Binary*);

int32_t __wrap_ebi_rt_v1_alloc(Handle* out, Context* ctx, uint64_t bytes) {
    auto status = __real_ebi_rt_v1_alloc(out, ctx, bytes);
    if (!status)
        handles.push_back(*out);
    return logEvent("alloc" + std::to_string(bytes), status ? 0 : *out, status);
}
int32_t __wrap_ebi_rt_v1_read(Binary* out, Context* ctx, Handle h, uint64_t offset, uint64_t n) {
    check(n == 2);
    return logEvent("read@" + std::to_string(offset), h,
                    __real_ebi_rt_v1_read(out, ctx, h, offset, n));
}
int32_t __wrap_ebi_rt_v1_write(Context* ctx, Handle h, uint64_t offset, const uint8_t* p,
                               uint64_t n) {
    check(n == 1 && p);
    return logEvent("write" + std::to_string(*p) + "@" + std::to_string(offset), h,
                    __real_ebi_rt_v1_write(ctx, h, offset, p, n));
}
int32_t __wrap_ebi_rt_v1_free(Context* ctx, Handle h) {
    return logEvent("free", h, __real_ebi_rt_v1_free(ctx, h));
}
int32_t __wrap_ebi_rt_v1_drop(Context* ctx, Handle h) {
    return logEvent("drop", h, __real_ebi_rt_v1_drop(ctx, h));
}
int32_t __wrap_ebi_rt_v1_freeze(Binary* out, Context* ctx, Handle h) {
    return logEvent("freeze", h, __real_ebi_rt_v1_freeze(out, ctx, h));
}
void __wrap_ebi_rt_v1_release_binary(Binary* out) {
    logEvent("release", 0, 0);
    __real_ebi_rt_v1_release_binary(out);
}
}

static constexpr int32_t sentinel = 0x12345678;

template <class T, class Function, class... Args>
static void scalar(const char* name, T initial, Function f, Args... args) {
    // A boolean result has a one-byte slot even when the input was i32.
    struct {
        T value;
        std::array<uint8_t, 8> guard;
    } out{initial, {}};
    out.guard.fill(0x96);
    int32_t status = f(&out.value, args...);
    check(std::ranges::all_of(out.guard, [](auto byte) { return byte == 0x96; }));
    check(status == 0 || out.value == initial);
    std::printf("%s", name);
    (std::printf(" %d", args), ...);
    std::printf(" %d %d\n", status, int(out.value));
}

static void results(int32_t x, uint8_t flag, uint8_t divisor) {
    scalar("source", sentinel, ebi_11_edge_result_source_3, flag, x, divisor);
    scalar("plain", sentinel, ebi_11_edge_result_plain_3, flag, x, divisor);
    scalar("last", sentinel, ebi_11_edge_result_last_3, flag, x, divisor);
    scalar("conditional", uint8_t{91}, ebi_11_edge_result_conditional_3, flag, x, divisor);
    scalar("by_case", uint8_t{91}, ebi_11_edge_result_by_case_3, flag, x, divisor);
    scalar("partial", sentinel, ebi_11_edge_result_partial_3, flag, x, divisor);
    scalar("partial_case", sentinel, ebi_11_edge_result_partial_case_3, flag, x, divisor);
    for (int32_t y : {x, ~x}) {
        scalar("ordinary", sentinel, ebi_11_edge_result_ordinary_4, flag, x, divisor, y);
        scalar("bound", sentinel, ebi_11_edge_result_bound_4, flag, x, divisor, y);
        scalar("bound_case", sentinel, ebi_11_edge_result_bound_case_4, flag, x, divisor, y);
    }
}

static void patterns(uint32_t a, uint32_t b) {
    Pair p{}, q{};
    Triple r{}, s{};
    check(ebi_11_edge_result_repeated_2(&p, a, b) == 0);
    check(ebi_11_edge_result_repeated_case_2(&q, a, b) == 0 && p == q);
    check(ebi_11_edge_result_nested_2(&r, a, b) == 0);
    check(ebi_11_edge_result_nested_case_2(&s, a, b) == 0 && r == s);
    std::printf("patterns %u %u %u %u %u %u %u\n", a, b, p[0], p[1], r[0], r[1], r[2]);
}

template <class T>
static auto resume(T* out, Context* ctx, const char* atom = nullptr) {
    const auto events = trace;
#ifndef EBI_VM_BASELINE
    const auto frames = parkedFrames(ctx, atom ? 2 : 1);
#endif
    std::thread([&] {
        if (atom)
            check(ebi_rt_v1_send_atom(ctx, atom) == EBI_RT_OK);
        ebi_rt_mailbox_stats before{}, after{};
        check(ebi_rt_v1_mailbox_stats(&before, ctx) == EBI_RT_OK && before.pending == 1);
        auto denied = *out;
        check(ebi_rt_v1_resume(&denied, ctx) == EBI_RESUME_NOT_OWNER);
        check(denied == *out && trace == events);
        check(ebi_rt_v1_mailbox_stats(&after, ctx) == EBI_RT_OK && after.pending == 1);
        check(after.resumes == before.resumes && after.saved_bytes == before.saved_bytes &&
              after.queued == before.queued && after.receives == before.receives);
    }).join();
#ifndef EBI_VM_BASELINE
    check(sameFrameStats(frames, frameStats(ctx)));
#endif
    return ebi_rt_v1_resume(out, ctx);
}

static void waiting(uint8_t flag, int32_t x, uint8_t divisor, bool queued) {
    auto process = context(0);
    auto* ctx = process.get();
    if (queued)
        check(ebi_rt_v1_send_atom(ctx, "ready") == EBI_RT_OK);
    int32_t out = sentinel;
    int32_t status = ebi_9_edge_wait_run_3(&out, ctx, flag, x, divisor);
    uint64_t saved = 0;
    if (!queued) {
        int32_t resumed = sentinel;
        check(status == EBI_RESUME_WAITING && out == sentinel);
#ifndef EBI_VM_BASELINE
        auto resident = parkedFrames(ctx, 2);
        check(resident.used_bytes == resident.peak_bytes);
#endif
        check(ebi_rt_v1_resume(&resumed, ctx) == EBI_RESUME_WAITING && resumed == sentinel);
#ifndef EBI_VM_BASELINE
        check(sameFrameStats(resident, frameStats(ctx)));
#endif
        ebi_rt_mailbox_stats parked{};
        check(ebi_rt_v1_mailbox_stats(&parked, ctx) == 0 && parked.pending == 1);
        saved = parked.saved_bytes;
        status = resume(&resumed, ctx, "ready");
        check(out == sentinel);
        out = resumed;
    }
    ebi_rt_mailbox_stats done{};
    check(ebi_rt_v1_mailbox_stats(&done, ctx) == 0 && !done.pending && !done.saved_bytes &&
          done.receives == 1 && done.suspensions == !queued && done.resumes == !queued);
    std::printf("wait %d %d %d %d %d %d %llu", flag, x, divisor, int(queued), status, out,
                static_cast<unsigned long long>(saved));
#ifndef EBI_VM_BASELINE
    auto frames = releasedFrames(ctx);
    check(!saved && frames.pushes == 2);
    std::printf(" %llu", static_cast<unsigned long long>(frames.peak_bytes));
#endif
    std::putchar('\n');
}

#ifndef EBI_VM_BASELINE
static void parked(int divisor, int after) {
    auto process = context(1);
    auto* ctx = process.get();
    auto suspended = [&](int32_t status, const char* events) {
        uint32_t kind{};
        ebi_rt_stats stats{};
        check(status == EBI_RESUME_WAITING && trace == events);
        check(ebi_rt_v1_pending_kind(&kind, ctx) == 0 && kind == EBI_RT_PENDING_YIELD);
        check(ebi_rt_v1_stats(&stats, ctx) == 0 && stats.live_handles == 1 &&
              stats.charged_bytes == 1);
    };
    uint8_t original = 91, intermediate = 92, result = 93;
    suspended(ebi_13_edge_retained_parked_2(&original, ctx, divisor, after),
              "alloc1A,freeA,alloc1B");
    auto activation = parkedFrames(ctx, 1);
    suspended(resume(&intermediate, ctx), "alloc1A,freeA,alloc1B,dropB,alloc1C");
    check(sameFrameStats(activation, parkedFrames(ctx, 1)));
    auto status = resume(&result, ctx);
    check(releasedFrames(ctx).pushes == 1);
    ebi_rt_stats stats{};
    ebi_rt_mailbox_stats mail{};
    check(original == 91 && intermediate == 92);
    check(ebi_rt_v1_stats(&stats, ctx) == 0 && !stats.live_handles && !stats.charged_bytes &&
          !stats.active_blocks && stats.releases == 3 && stats.implicit_drops == 1);
    check(ebi_rt_v1_mailbox_stats(&mail, ctx) == 0 && mail.suspensions == 2 && mail.resumes == 2 &&
          !mail.pending && !mail.saved_bytes);
    std::printf("parked %d %d %d %d %s\n", divisor, after, status, int(result), trace.c_str());
}
#endif

template <class T, class Function, class... Args>
static void resource(const char* name, unsigned quota, T initial, Function f, Args... args) {
    auto process = context(quota);
    auto* ctx = process.get();
    auto out = initial;
    auto status = f(&out, ctx, args...);
    std::printf("%s %u", name, quota);
    (std::printf(" %d", args), ...);
    if constexpr (std::is_same_v<T, Binary>) {
        if (!status) {
            check(out.data && out.size == 2);
            std::printf(" %d %u,%u", status, unsigned(out.data[0]), unsigned(out.data[1]));
            // Keep host releases distinct from compiler-generated cleanup.
            __real_ebi_rt_v1_release_binary(&out);
        } else {
            check(out.data == initial.data && out.size == initial.size);
            std::printf(" %d unchanged", status);
        }
    } else {
        check(!status || out == initial);
        std::printf(" %d %u", status, out);
    }
    ebi_rt_stats stats{};
    check(ebi_rt_v1_stats(&stats, ctx) == 0 && !stats.live_handles && !stats.charged_bytes &&
          !stats.active_blocks && !stats.active_bytes && !stats.exit_reclaims);
    check(stats.allocations == handles.size() && stats.releases == handles.size() &&
          stats.implicit_drops + stats.explicit_frees + stats.freezes == handles.size());
    check(stats.snapshots ==
          stats.freezes + (status == 0 && trace.find("read@") != std::string::npos));
    std::printf(" %s %llu %llu %llu\n", trace.c_str(),
                static_cast<unsigned long long>(stats.implicit_drops),
                static_cast<unsigned long long>(stats.explicit_frees),
                static_cast<unsigned long long>(stats.freezes));
}

int main(int argc, char** argv) {
    check(argc > 1);
    for (int i = 1; i < argc; ++i) {
        int32_t x = std::stoi(argv[i]);
        for (auto selector : {0, 1, 255})
            for (auto divisor : {0, 1})
                results(x, selector, divisor);
        for (uint32_t other : {uint32_t(x), ~uint32_t(x), 0u, 4u})
            patterns(x, other);
    }
    for (auto flag : {0, 1})
        for (auto divisor : {0, 1})
            for (bool queued : {false, true})
                waiting(flag, INT32_MIN, divisor, queued);

    uint8_t guard{};
    const Binary binary{&guard, 123};
    const uint32_t word = sentinel;
    for (auto [quota, first, second, divisor] : {std::array{2, 0, 1, 1},
                                                 {2, 1, 0, 1},
                                                 {2, 0, 0, 1},
                                                 {2, 2, 0, 0},
                                                 {2, 0, 2, 1},
                                                 {2, 0, 1, 0},
                                                 {1, 0, 1, 0}}) {
        resource("move", quota, binary, ebi_10_edge_owner_move_3, first, second, divisor);
        resource("move_case", quota, binary, ebi_10_edge_owner_by_case_3, first, second, divisor);
    }
    for (auto offset : {0, 2}) {
        resource("sequence", 2, word, ebi_10_edge_owner_sequence_1, offset);
        resource("command", 2, word, ebi_10_edge_owner_conditional_1, offset);
        resource("inspect", 2, binary, ebi_10_edge_owner_inspect_1, offset);
        resource("replaced", 1, word, ebi_10_edge_owner_replaced_1, offset);
    }
    for (auto after : {0, 1}) {
        resource("pending", 3, binary, ebi_10_edge_owner_pending_1, after);
#ifndef EBI_VM_BASELINE
        for (auto offset : {0, 2})
            resource("handed", 3, binary, ebi_13_edge_retained_handed_2, offset, after);
        for (auto divisor : {0, 1}) {
            resource("handoff", 3, word, ebi_13_edge_retained_handoff_2, divisor, after);
            parked(divisor, after);
        }
#endif
        for (auto [quota, offset, divisor] :
             {std::array{3, 0, 1}, {3, 2, 0}, {3, 0, 0}, {1, 0, 0}, {0, 0, 1}})
            resource("guarded", quota, word, ebi_10_edge_owner_guarded_3, offset, divisor, after);
    }
}
