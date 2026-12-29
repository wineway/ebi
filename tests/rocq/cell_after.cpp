// Observe the protected computation at the C ABI, including the caller's
// output slot while the explicit finalizer is still running.
#include "ebi_runtime.h"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <cstdlib>
#include <iostream>
#include <set>
#include <source_location>
#include <string_view>

using Context = ebi_rt_context;
using Handle = ebi_rt_handle;
using Layout = ebi_rt_cell_type;
using Word = uint32_t;
using Status = int32_t;

extern "C" {
Status ebi_10_cell_after_run_2(Word*, Context*, Word, Word);
#ifdef EBI_CHECKED_PROBE
Status ebi_10_cell_after_guarded_2(Word*, Context*, Word, Word);
#endif
decltype(ebi_rt_v1_cell_alloc) __real_ebi_rt_v1_cell_alloc;
decltype(ebi_rt_v1_cell_load) __real_ebi_rt_v1_cell_load;
decltype(ebi_rt_v1_cell_free) __real_ebi_rt_v1_cell_free;
decltype(ebi_rt_v1_drop) __real_ebi_rt_v1_drop;
}

namespace {
constexpr Word untouched = 0xa5f13c9d;
constexpr Layout neighborType{EBI_RT_CELL_ABI, 1, 1, "u8", "1"};
constexpr uint8_t neighborValue = 0x8b;
enum Condition {
    Normal,
    ShortQuota,
    SmallLimit,
    Both,
    AllocFault,
    InitFault,
    PublishFault,
    LoadTrap,
    LoadMemory,
    LoadLimit
};

// Allocation errors are tagged results, so the failed match raises status 3.
// Exceptions from the load precede arithmetic, even with a zero divisor.
struct Outcome {
    Status allocation, load, status;
};

Outcome expected(Condition condition, Word divisor) {
    switch (condition) {
    case Normal:
        return {EBI_RT_OK, EBI_RT_OK, divisor ? 0 : 1};
    case ShortQuota:
    case AllocFault:
    case InitFault:
        return {EBI_RT_ENOMEM, -1, 3};
    case SmallLimit:
    case Both:
    case PublishFault:
        return {EBI_RT_SYSTEM_LIMIT, -1, 3};
    case LoadTrap:
        return {EBI_RT_OK, EBI_RT_TRAP, 7};
    case LoadMemory:
        return {EBI_RT_OK, EBI_RT_ENOMEM, 11};
    case LoadLimit:
        return {EBI_RT_OK, EBI_RT_SYSTEM_LIMIT, 12};
    }
    std::abort();
}

struct Trial {
    Context* ctx;
    Word x, divisor;
    Condition condition;
    Word result{untouched};
    Handle owner{};
    Status allocation{-1}, load{-1};
    unsigned calls{}, drops{};
    uint64_t storage{};
};
Trial trial;

void check(bool valid, const char* reason = "cell check failed",
           std::source_location at = std::source_location::current()) {
    if (!valid) {
        std::cerr << reason << " at line " << at.line() << " condition " << trial.condition << " X "
                  << trial.x << " divisor " << trial.divisor << " calls " << trial.calls << '\n';
        std::exit(1);
    }
}

ebi_rt_stats stats(Context* ctx) {
    ebi_rt_stats result{};
    check(ebi_rt_v1_stats(&result, ctx) == EBI_RT_OK);
    return result;
}

ebi_rt_cell_stats cells(Context* ctx) {
    ebi_rt_cell_stats result{};
    check(ebi_rt_v1_cell_stats(&result, ctx) == EBI_RT_OK);
    return result;
}

void enter(Context* ctx, const Layout* type, unsigned call) {
    check(ctx == trial.ctx && ++trial.calls == call, "wrong operation order");
    check(trial.result == untouched, "premature result");
    check(type && type->identity && type->shape && type->version == EBI_RT_CELL_ABI &&
          type->alignment == 4 && type->size == 4 && std::string_view(type->identity) == "u32" &&
          std::string_view(type->shape) == "4");
}

void live(Context* ctx, Handle h) {
    check(h && h == trial.owner && trial.result == untouched);
    auto now = stats(ctx);
    check(now.live_handles == 3 && now.active_blocks == 3 && now.active_bytes == 7 &&
          now.quota == 7 && now.charged_bytes == 7);
#ifdef EBI_RT_TESTING
    uint64_t id{};
    check(ebi_rt_test_storage(&id, ctx, h) == EBI_RT_OK && id);
    if (!trial.storage)
        trial.storage = id;
    check(id == trial.storage);
#endif
}
} // namespace

extern "C" Status __wrap_ebi_rt_v1_cell_alloc(Handle* out, Context* ctx, const Layout* type,
                                              const void* fields) {
    enter(ctx, type, 1);
    check(fields && *static_cast<const Word*>(fields) == trial.x, "wrong initial cell value");
    trial.allocation = __real_ebi_rt_v1_cell_alloc(out, ctx, type, fields);
    check(trial.result == untouched);
    if (!trial.allocation) {
        trial.owner = *out;
        live(ctx, *out);
    }
    return trial.allocation;
}

extern "C" Status __wrap_ebi_rt_v1_cell_load(void* out, Context* ctx, Handle h,
                                             const Layout* type) {
    enter(ctx, type, 2);
    live(ctx, h);
    trial.load = __real_ebi_rt_v1_cell_load(out, ctx, h, type);
    check(trial.result == untouched && (trial.load || *static_cast<const Word*>(out) == trial.x));
    return trial.load;
}

extern "C" Status __wrap_ebi_rt_v1_cell_free(Context* ctx, Handle h, const Layout* type) {
    enter(ctx, type, 3);
    live(ctx, h);
    auto code = __real_ebi_rt_v1_cell_free(ctx, h, type);
    check(!code && trial.result == untouched, "result changed before free completed");
    Word probe = untouched;
    check(__real_ebi_rt_v1_cell_load(&probe, ctx, h, type) == EBI_RT_CLOSED && probe == untouched);
    return code;
}

extern "C" Status __wrap_ebi_rt_v1_drop(Context* ctx, Handle h) {
    ++trial.drops;
    return __real_ebi_rt_v1_drop(ctx, h);
}

namespace {
// Both frames retain a one-byte cell and a partially initialized buffer.
// The tight frame can allocate one additional u32. The other frame has a
// per-allocation limit of three bytes even when enough quota is available.
struct Frame {
    Context* ctx{};
    Handle neighbor{}, buffer{};
    std::set<Handle> retired;

    explicit Frame(uint64_t limit) {
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 7, limit) == EBI_RT_OK);
        check(!__real_ebi_rt_v1_cell_alloc(&neighbor, ctx, &neighborType, &neighborValue));
        check(!ebi_rt_v1_alloc_uninit(&buffer, ctx, 2));
        const uint8_t first = 0xc3;
        check(!ebi_rt_v1_write(ctx, buffer, 0, &first, 1));
        inspect();
    }

    void inspect() const {
        uint8_t field{};
        check(!__real_ebi_rt_v1_cell_load(&field, ctx, neighbor, &neighborType));
        check(field == neighborValue);
        uint8_t byte{};
        check(!ebi_rt_v1_load_u8(&byte, ctx, buffer, 0) && byte == 0xc3);
        check(ebi_rt_v1_load_u8(&byte, ctx, buffer, 1) == EBI_RT_BADARG && byte == 0xc3);
    }

    ~Frame() {
        check(!__real_ebi_rt_v1_cell_free(ctx, neighbor, &neighborType));
        check(!ebi_rt_v1_free(ctx, buffer));
        check(!ebi_rt_v1_context_exit(ctx));
        const auto end = stats(ctx);
        const auto typed = cells(ctx);
        check(!end.charged_bytes && !end.active_bytes && !end.live_handles && !end.active_blocks &&
              !end.exit_reclaims && end.allocations == end.releases &&
              end.explicit_frees == retired.size() + 2);
        check(typed.allocations == retired.size() + 1 && typed.allocations == typed.frees &&
              !typed.drops && !typed.exit_reclaims);
        ebi_rt_v1_context_destroy(ctx);
    }

    void run(bool checked, Condition condition, Word x, Word divisor) {
        trial = {ctx, x, divisor, condition};
        const uint64_t quota = condition == ShortQuota || condition == Both ? 6 : 7;
        check(!ebi_rt_v1_set_quota(ctx, quota));
        const auto before = stats(ctx);
        const auto old = cells(ctx);
        const auto [allocation, load, exception] = expected(condition, divisor);
#ifdef EBI_RT_TESTING
        auto inject = [&](uint32_t point, Status failure) {
            check(!ebi_rt_test_fail_next(ctx, point, failure));
        };
        if (condition == AllocFault)
            inject(EBI_RT_TEST_ALLOC, EBI_RT_ENOMEM);
        if (condition == InitFault)
            inject(EBI_RT_TEST_CELL_INIT, EBI_RT_ENOMEM);
        if (condition == PublishFault)
            inject(EBI_RT_TEST_PUBLISH, EBI_RT_SYSTEM_LIMIT);
        if (load > 0)
            inject(EBI_RT_TEST_CELL_LOAD, load);
#endif
        auto call = ebi_10_cell_after_run_2;
#ifdef EBI_CHECKED_PROBE
        if (checked)
            call = ebi_10_cell_after_guarded_2;
#endif
        const auto status = call(&trial.result, ctx, x, divisor);
        const auto after = stats(ctx);
        const auto typed = cells(ctx);
        check(!trial.drops && !after.implicit_drops && !typed.drops, "unexpected implicit drop");

        const bool acquired = allocation == EBI_RT_OK;
        check(trial.calls == (acquired ? 3u : 1u) && trial.allocation == allocation &&
              trial.load == load);
        if (acquired)
            check(trial.owner != neighbor && trial.owner != buffer &&
                  retired.insert(trial.owner).second);
        else
            check(!trial.owner);
        check(status == exception, "wrong exception precedence");
        check(trial.result == (status ? untouched : x / divisor), "wrong pending result");

        // Failed initialization and publication can allocate transient
        // storage without ever publishing a cell or entering the finalizer.
        const bool block = acquired || condition == InitFault || condition == PublishFault;
        const auto copied = 4u * ((acquired || condition == PublishFault) + (load == EBI_RT_OK));
        check(after.quota == quota && after.charged_bytes == 3 && after.active_bytes == 3 &&
              after.live_handles == 2 && after.active_blocks == 2 && !after.exit_reclaims);
        check(after.allocations == before.allocations + block &&
              after.releases == before.releases + block &&
              after.explicit_frees == before.explicit_frees + acquired &&
              after.copied_bytes == before.copied_bytes + copied);
        check(typed.allocations == old.allocations + acquired &&
              typed.loads == old.loads + (load == EBI_RT_OK) &&
              typed.frees == old.frees + acquired && !typed.stores && !typed.takes);
        inspect();
        std::cout << checked << ' ' << condition << ' ' << x << ' ' << divisor << ' '
                  << trial.allocation << ' ' << trial.load << ' ' << status << ' ' << trial.result
                  << ' ' << trial.calls << ' ' << typed.frees - old.frees << ' '
                  << after.releases - before.releases << ' '
                  << after.copied_bytes - before.copied_bytes << ' ' << after.charged_bytes << '\n';
    }
};
} // namespace

int main() {
    Frame tight(4), limited(3);
    constexpr Word words[]{UINT32_MAX, 0, 1, 2, 3, 65537, INT32_MAX, 1u << 31, UINT32_MAX - 1};
    for (auto x : words)
        for (auto divisor : words) {
            // Retry in the same context after the injected failures.
            for (auto condition :
                 {ShortQuota, SmallLimit, Both,
#ifdef EBI_RT_TESTING
                  AllocFault, InitFault, PublishFault, LoadTrap, LoadMemory, LoadLimit,
#endif
                  Normal}) {
                auto& frame = condition == SmallLimit || condition == Both ? limited : tight;
                frame.run(false, condition, x, divisor);
#ifdef EBI_CHECKED_PROBE
                frame.run(true, condition, x, divisor);
#endif
            }
        }
}
