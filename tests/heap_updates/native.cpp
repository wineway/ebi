// Link the actual LLVM output. All operation counts come from the shared
// process runtime, including cleanup executed on exception and mismatch.
#include "ebi_runtime.h"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>

using Context = ebi_rt_context;
struct Pair {
    uint32_t before, after;
};
struct Bytes {
    uint8_t before, after;
};
struct Sample {
    uint8_t tag;
    uint32_t count;
};
static_assert(sizeof(Sample) == 8 && offsetof(Sample, count) == 4);

extern "C" {
int ebi_6_client_main_0(Pair*, Context*);
int ebi_13_typed_counter_swap_2(Pair*, Context*, uint32_t, uint32_t);
int ebi_13_typed_counter_main_0(Pair*, Context*);
int ebi_10_typed_move_swap_2(Pair*, Context*, uint32_t, uint32_t);
int ebi_12_typed_sample_change_2(Sample*, Context*, const Sample*, uint32_t);
int ebi_12_typed_native_byte_2(Bytes*, Context*, uint8_t, uint8_t);
int ebi_12_typed_native_release_1(uint32_t*, Context*, uint32_t);
int ebi_12_typed_native_implicit_1(uint32_t*, Context*, uint32_t);
int ebi_12_typed_native_ignored_1(uint32_t*, Context*, uint32_t);
int ebi_12_typed_native_mixed_1(uint32_t*, Context*, uint32_t);
int ebi_12_typed_native_fail_2(uint32_t*, Context*, uint32_t, uint32_t);
int ebi_12_typed_native_prepare_2(uint32_t*, Context*, uint32_t, uint32_t);
int ebi_12_typed_native_guarded_2(uint32_t*, Context*, uint32_t, uint32_t);
int ebi_12_typed_native_finish_2(uint32_t*, Context*, uint32_t, uint32_t);
int ebi_12_typed_native_encode_1(ebi_rt_binary*, Context*, const uint8_t*, uint64_t);
int ebi_12_typed_native_versions_0(ebi_rt_binary*, Context*);
}
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

namespace {
constexpr std::array swaps{ebi_13_typed_counter_swap_2, ebi_10_typed_move_swap_2};
struct Process {
    Context* ctx{};
    Process(unsigned budget, unsigned limit = 8) {
        CHECK(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, budget, limit));
    }
    ~Process() {
        clean();
        ebi_rt_v1_context_destroy(ctx);
    }
    void clean() const {
        ebi_rt_stats s{};
        CHECK(!ebi_rt_v1_stats(&s, ctx));
        CHECK(!s.charged_bytes && !s.live_handles && !s.active_blocks);
        CHECK(!s.active_bytes && s.allocations == s.releases);
        CHECK(!s.exit_reclaims);
    }
    ebi_rt_cell_stats counts() const {
        ebi_rt_cell_stats s{};
        CHECK(!ebi_rt_v1_cell_stats(&s, ctx));
        return s;
    }
};

void limits(unsigned budget, unsigned cap) {
    Process p(budget, cap);
    auto status = [&](unsigned size) {
        return size > cap ? REASON_SYSTEM_LIMIT : size > budget ? REASON_ENOMEM : 0;
    };
    for (auto swap : swaps) {
        Pair out{3, 4};
        auto s = p.counts();
        CHECK(swap(&out, p.ctx, 41, 42) == status(4));
        auto result = p.counts();
        unsigned success = !status(4);
        CHECK(out.before == (success ? 41u : 3u) && out.after == (success ? 42u : 4u));
        CHECK(result.allocations == s.allocations + success && result.takes == s.takes + success);
        CHECK(result.stores == s.stores + success && result.loads == s.loads + success);
        CHECK(result.drops == s.drops && result.frees == s.frees);
        p.clean();
    }
    Pair main{0, 0};
    CHECK(ebi_13_typed_counter_main_0(&main, p.ctx) == status(4));
    CHECK(status(4) ? main.before == 0 && main.after == 0 : main.before == 41 && main.after == 42);
    p.clean();
    // The producer is recovered from a separately published .ebii archive.
    Pair result{7, 8};
    auto counts = p.counts();
    CHECK((ebi_6_client_main_0(&result, p.ctx) == 0) == !status(4));
    CHECK(result.before == (status(4) ? 7u : 41u) && result.after == (status(4) ? 8u : 42u));
    CHECK(p.counts().takes == counts.takes + !status(4));
    p.clean();
    Sample input{1, 41}, record{8, 9};
    CHECK(ebi_12_typed_sample_change_2(&record, p.ctx, &input, 42) == status(8));
    CHECK(input.count == 41 && input.tag == 1);
    CHECK(record.tag == (status(8) ? 8 : 1) && record.count == (status(8) ? 9u : 42u));
    p.clean();
    uint32_t value = 77;
    auto mixed = status(4) ? status(4) : budget < 5 ? REASON_ENOMEM : 0;
    CHECK(ebi_12_typed_native_mixed_1(&value, p.ctx, 23) == mixed);
    CHECK(value == (mixed ? 77u : 23u));
    p.clean();
    ebi_rt_binary output{};
    uint8_t data[]{42, 43};
    CHECK(ebi_12_typed_native_encode_1(&output, p.ctx, data, 2) ==
          (status(1) ? status(1) : REASON_BOUNDS));
    CHECK(!output.data && !output.size);
    p.clean();
    CHECK(ebi_12_typed_native_encode_1(&output, p.ctx, data, 1) == status(1));
    if (status(1))
        CHECK(!output.data && !output.size);
    else
        CHECK(output.size == 1 && output.data[0] == 42);
    ebi_rt_v1_release_binary(&output);
}

void values() {
    Process p(8);
    for (unsigned i = 0; i <= 255; ++i) {
        Bytes b{};
        CHECK(!ebi_12_typed_native_byte_2(&b, p.ctx, i, 255 - i));
        CHECK(b.before == i && b.after == 255 - i);
        p.clean();
    }
    for (auto swap : swaps) {
        Pair out{};
        CHECK(!swap(&out, p.ctx, 0, UINT32_MAX));
        CHECK(!out.before && out.after == UINT32_MAX);
        CHECK(!swap(&out, p.ctx, UINT32_MAX, 0));
        CHECK(out.before == UINT32_MAX && !out.after);
        p.clean();
    }
    uint32_t out{};
    CHECK(!ebi_12_typed_native_implicit_1(&out, p.ctx, 43) && out == 43);
    CHECK(!ebi_12_typed_native_ignored_1(&out, p.ctx, 44) && out == 44);
    CHECK(!ebi_12_typed_native_release_1(&out, p.ctx, 45) && out == 45);
    CHECK(ebi_12_typed_native_fail_2(&out, p.ctx, 0, 0) == 1 && out == 45);
    CHECK(p.counts().frees == 1 && p.counts().drops == 3);
    p.clean();
    ebi_rt_binary bin{};
    CHECK(!ebi_12_typed_native_versions_0(&bin, p.ctx));
    CHECK(bin.size == 1 && bin.data[0] == 42);
    ebi_rt_v1_release_binary(&bin);
}

void cleanup() {
    for (uint32_t n : {0u, 1u, 2u}) {
        // N=0 fails while preparing the second argument. N=2 reaches
        // checked/2 and fails there. Only N=1 transfers the result.
        Process p(4);
        uint32_t out = 99;
        CHECK(ebi_12_typed_native_prepare_2(&out, p.ctx, 41, n) == (n == 1 ? 0 : 1));
        CHECK(out == (n == 1 ? 41u : 99u));
        auto s = p.counts();
        CHECK(s.allocations == 1 && s.drops == unsigned(n != 1) && s.takes == unsigned(n == 1));
        p.clean();
    }
    for (uint32_t n : {0u, 1u}) {
        Process p(4);
        uint32_t out = 99;
        CHECK(ebi_12_typed_native_guarded_2(&out, p.ctx, 41, n) == (n ? 0 : 1));
        CHECK(out == (n ? 41u : 99u));
        auto s = p.counts();
        CHECK(s.allocations == 1 && s.loads == 1 && s.frees == 1 && !s.drops);
        p.clean();

        out = 99;
        CHECK(ebi_12_typed_native_finish_2(&out, p.ctx, 42, n) == (n ? 0 : 1));
        CHECK(out == (n ? 42u : 99u));
        s = p.counts();
        CHECK(s.allocations == 2 && s.frees == 1 && s.takes == 1 && !s.drops);
        p.clean();
    }
}

#ifdef EBI_RT_TESTING
void failures() {
    {
        Process p(4);
        uint32_t out = 99;
        CHECK(!ebi_rt_test_fail_next(p.ctx, EBI_RT_TEST_CELL_LOAD, EBI_RT_TRAP));
        CHECK(ebi_12_typed_native_guarded_2(&out, p.ctx, 41, 1) == 7 && out == 99);
        auto s = p.counts();
        CHECK(s.allocations == 1 && s.frees == 1 && !s.drops);
    }
    for (auto swap : swaps) {
        for (unsigned fault :
             {EBI_RT_TEST_ALLOC, EBI_RT_TEST_CELL_INIT, EBI_RT_TEST_PUBLISH, EBI_RT_TEST_CELL_STORE,
              EBI_RT_TEST_CELL_LOAD, EBI_RT_TEST_CELL_TAKE}) {
            Process p(4);
            bool init = fault == EBI_RT_TEST_ALLOC || fault == EBI_RT_TEST_CELL_INIT ||
                        fault == EBI_RT_TEST_PUBLISH;
            CHECK(!ebi_rt_test_fail_next(p.ctx, fault, init ? EBI_RT_ENOMEM : EBI_RT_TRAP));
            Pair out{11, 12};
            CHECK(swap(&out, p.ctx, 41, 42) == (init ? REASON_ENOMEM : 7));
            CHECK(out.before == 11 && out.after == 12);
            auto s = p.counts();
            CHECK(s.allocations == unsigned(!init) && (s.drops + s.takes) == s.allocations);
            CHECK(s.takes == unsigned(fault == EBI_RT_TEST_CELL_TAKE));
        }
    }
    Process p(1);
    uint8_t data = 42;
    ebi_rt_binary bin{};
    CHECK(!ebi_rt_test_fail_next(p.ctx, EBI_RT_TEST_FREEZE, EBI_RT_TRAP));
    CHECK(ebi_12_typed_native_encode_1(&bin, p.ctx, &data, 1) == 7);
    CHECK(!bin.size && !bin.data);
}
#endif
} // namespace

int main() {
    for (unsigned q : {0, 1, 3, 4, 5, 7, 8})
        limits(q, 8);
    limits(0, 3);
    limits(4, 3);
    limits(8, 7);
    values();
    cleanup();
#ifdef EBI_RT_TESTING
    failures();
#endif
    std::puts("ok");
}
