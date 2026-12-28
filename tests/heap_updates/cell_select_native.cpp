#include "ebi_runtime.h"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>

using C = ebi_rt_context;
using H = ebi_rt_handle;
using Layout = ebi_rt_cell_type;
struct Sample {
    uint8_t tag;
    uint32_t count;
};
static_assert(sizeof(Sample) == 8 && offsetof(Sample, count) == 4);

namespace {
std::string events;
int observe(const char* operation, int status) {
    if (!status) {
        if (!events.empty())
            events += ' ';
        events += operation;
    }
    return status;
}
} // namespace

extern "C" {
int ebi_11_cell_select_record_1(Sample*, C*, uint8_t);
int ebi_11_cell_select_patterned_1(Sample*, C*, uint8_t);
int ebi_11_cell_select_tagged_record_1(uint32_t*, C*, uint8_t);
int ebi_11_cell_select_guarded_3(uint32_t*, C*, uint8_t, uint32_t, uint32_t);
int ebi_11_cell_select_ordered_2(uint32_t*, C*, uint32_t, uint32_t);
int ebi_11_cell_select_short_3(uint32_t*, C*, uint8_t, uint32_t, uint32_t);
int ebi_11_cell_select_guarded_after_3(uint32_t*, C*, uint32_t, uint32_t, uint32_t);
int ebi_11_cell_select_conditional_2(uint32_t*, C*, uint32_t, uint32_t);
int ebi_11_cell_select_branch_2(uint32_t*, C*, uint8_t, uint32_t);
int ebi_11_cell_select_after_case_2(uint32_t*, C*, uint8_t, uint32_t);
int ebi_11_cell_select_nested_2(uint32_t*, C*, uint8_t, uint32_t);
int ebi_11_cell_select_consume_2(uint32_t*, C*, uint8_t, uint32_t);
int ebi_11_cell_select_signed_2(int16_t*, C*, uint8_t, uint8_t);
int ebi_11_cell_select_joined_1(uint32_t*, C*, uint8_t);

decltype(ebi_rt_v1_cell_alloc) __real_ebi_rt_v1_cell_alloc;
decltype(ebi_rt_v1_cell_load) __real_ebi_rt_v1_cell_load;
decltype(ebi_rt_v1_cell_store) __real_ebi_rt_v1_cell_store;
decltype(ebi_rt_v1_cell_take) __real_ebi_rt_v1_cell_take;
decltype(ebi_rt_v1_cell_free) __real_ebi_rt_v1_cell_free;
decltype(ebi_rt_v1_drop) __real_ebi_rt_v1_drop;
int __wrap_ebi_rt_v1_cell_alloc(H* h, C* c, const Layout* t, const uint32_t* fields) {
    return observe("alloc", __real_ebi_rt_v1_cell_alloc(h, c, t, fields));
}
int __wrap_ebi_rt_v1_cell_load(uint32_t* fields, C* c, H h, const Layout* t) {
    return observe("load", __real_ebi_rt_v1_cell_load(fields, c, h, t));
}
int __wrap_ebi_rt_v1_cell_store(C* c, H h, const Layout* t, const uint32_t* fields) {
    return observe("store", __real_ebi_rt_v1_cell_store(c, h, t, fields));
}
int __wrap_ebi_rt_v1_cell_take(uint32_t* fields, C* c, H h, const Layout* t) {
    return observe("take", __real_ebi_rt_v1_cell_take(fields, c, h, t));
}
int __wrap_ebi_rt_v1_cell_free(C* c, H h, const Layout* t) {
    return observe("free", __real_ebi_rt_v1_cell_free(c, h, t));
}
int __wrap_ebi_rt_v1_drop(C* c, H h) {
    return observe("drop", __real_ebi_rt_v1_drop(c, h));
}
}

struct Probe {
    int status{};
    unsigned quota{8};
    bool failStore{};

    template <typename T, typename... Args>
    T run(const char* expected, int (*entry)(T*, C*, Args...),
          std::type_identity_t<Args>... args) const {
        C* ctx{};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 8));
#ifdef EBI_RT_TESTING
        if (failStore)
            assert(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_CELL_STORE, EBI_RT_TRAP));
#endif
        events.clear();
        T output, empty;
        std::memset(&output, 0xaa, sizeof(output));
        std::memset(&empty, 0xaa, sizeof(empty));
        assert(entry(&output, ctx, args...) == status);
        assert(!status || !std::memcmp(&output, &empty, sizeof(output)));
        assert(events == expected);
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx) && !stats.live_handles && !stats.charged_bytes &&
               stats.allocations == stats.releases && !stats.exit_reclaims);
        ebi_rt_v1_context_destroy(ctx);
        return output;
    }
};

int main() {
    Probe ok, mismatch{3};
    Probe{REASON_ENOMEM, 7}.run("", ebi_11_cell_select_record_1, true);
    auto a = ok.run("alloc load store take", ebi_11_cell_select_record_1, true);
    auto b = ok.run("alloc store take", ebi_11_cell_select_record_1, false);
    auto first = ok.run("alloc take", ebi_11_cell_select_patterned_1, true);
    auto second = ok.run("alloc take", ebi_11_cell_select_patterned_1, false);
    assert(first.tag == 3 && first.count == 43 && second.tag == 2 && second.count == 42);
    assert(ok.run("alloc take", ebi_11_cell_select_tagged_record_1, true) == 3);
    assert(ok.run("alloc take", ebi_11_cell_select_tagged_record_1, false) == 9);
    Probe badarith{1};
    badarith.run("alloc load drop", ebi_11_cell_select_guarded_3, true, 0, 19);
    auto fallback = ok.run("alloc load store take", ebi_11_cell_select_guarded_3, true, 8, 19);
    auto hit = ok.run("alloc load store store take", ebi_11_cell_select_guarded_3, false, 17, 2);
    auto ordered = ebi_11_cell_select_ordered_2;
    assert(ok.run("alloc load store take", ordered, 1, 1) == 11);
    assert(ok.run("alloc load store take", ordered, 2, 0) == 12);
    assert(ok.run("alloc load store store take", ordered, 1, 2) == 13);
    badarith.run("alloc load drop", ordered, 1, 0);
    Probe{INT32_MIN}.run("alloc load drop", ordered, 3, 1);
    auto choose = ebi_11_cell_select_short_3;
    assert(ok.run("alloc store take", choose, false, 8, 0) == 0);
    assert(ok.run("alloc load take", choose, true, 8, 2) == 8);
    assert(ok.run("alloc load store take", choose, true, 1, 2) == 2);
    badarith.run("alloc load drop", choose, true, 8, 0);
    // Both finalizers run once, in order, even when the inner one throws.
    auto after = ebi_11_cell_select_guarded_after_3;
    assert(ok.run("alloc store free", after, 8, 2, 1) == 8);
    assert(ok.run("alloc store free", after, 8, 9, 1) == 9);
    badarith.run("alloc store free", after, 8, 0, 1);
    badarith.run("alloc store free", after, 8, 2, 0);
    mismatch.run("alloc store free", after, 8, 0, 9);
    auto miss = ok.run("alloc load store take", ebi_11_cell_select_conditional_2, 9, 255);
    auto match =
        ok.run("alloc load store load store take", ebi_11_cell_select_conditional_2, 0, 255);
    assert(ok.run("alloc store take", ebi_11_cell_select_branch_2, false, 9) == 9);
    assert(ok.run("alloc load store take", ebi_11_cell_select_branch_2, true, 0) == 0);
    mismatch.run("alloc load drop", ebi_11_cell_select_branch_2, true, 42);
    mismatch.run("alloc load free", ebi_11_cell_select_after_case_2, true, 42);
    assert(ok.run("alloc store load free", ebi_11_cell_select_after_case_2, false, 41) == 41);
    assert(ok.run("alloc store take", ebi_11_cell_select_nested_2, true, 0) == 255);
    assert(ok.run("alloc store take", ebi_11_cell_select_nested_2, true, 42) == 42);
    assert(ok.run("alloc store take", ebi_11_cell_select_nested_2, false, 42) == 0);
    for (bool flag : {false, true})
        assert(ok.run("alloc take", ebi_11_cell_select_consume_2, flag, 42) == 42);
#ifdef EBI_RT_TESTING
    Probe trap{7, 8, true};
    trap.run("alloc load drop", ebi_11_cell_select_conditional_2, 0, 20);
    trap.run("alloc drop", choose, false, 8, 2);
    trap.run("alloc free", ebi_11_cell_select_after_case_2, false, 41);
#endif
    for (int n = 0; n <= 255; ++n) {
        assert(ok.run("", ebi_11_cell_select_signed_2, true, n) == -1);
        assert(ok.run("", ebi_11_cell_select_signed_2, false, n) == n);
    }
    auto neg = ok.run("", ebi_11_cell_select_signed_2, true, 255);
    auto pos = ok.run("", ebi_11_cell_select_signed_2, false, 255);
    auto left = ok.run("", ebi_11_cell_select_joined_1, true);
    auto right = ok.run("", ebi_11_cell_select_joined_1, false);
    std::printf("{%u,%u,%u,%u,%u,%u,%u,%u,%d,%d,%u,%u}\n", unsigned(a.tag), a.count,
                unsigned(b.tag), b.count, fallback, hit, miss, match, neg, pos, left, right);
}
