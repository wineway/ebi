#include "ebi_runtime.h"
#ifdef EBI_RT_TESTING
#include "tests/ebi_runtime_test.h"
#endif

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <type_traits>

using Context = ebi_rt_context;
template <typename A, typename B = A>
struct Pair {
    A first;
    B second;
};

extern "C" {
int ebi_13_cell_payloads_pair_u8_2(Pair<uint8_t>*, Context*, uint8_t, uint8_t);
int ebi_13_cell_payloads_pair_u16_2(Pair<uint16_t>*, Context*, uint16_t, uint16_t);
int ebi_13_cell_payloads_pair_u32_2(Pair<uint32_t>*, Context*, uint32_t, uint32_t);
int ebi_13_cell_payloads_pair_u64_2(Pair<uint64_t>*, Context*, uint64_t, uint64_t);
int ebi_13_cell_payloads_pair_u128_2(Pair<__uint128_t>*, Context*, __uint128_t, __uint128_t);
int ebi_13_cell_payloads_pair_usize_2(Pair<uintptr_t>*, Context*, uintptr_t, uintptr_t);
int ebi_13_cell_payloads_pair_i8_2(Pair<int8_t>*, Context*, int8_t, int8_t);
int ebi_13_cell_payloads_pair_i16_2(Pair<int16_t>*, Context*, int16_t, int16_t);
int ebi_13_cell_payloads_pair_i32_2(Pair<int32_t>*, Context*, int32_t, int32_t);
int ebi_13_cell_payloads_pair_i64_2(Pair<int64_t>*, Context*, int64_t, int64_t);
int ebi_13_cell_payloads_pair_i128_2(Pair<__int128_t>*, Context*, __int128_t, __int128_t);
int ebi_13_cell_payloads_pair_isize_2(Pair<intptr_t>*, Context*, intptr_t, intptr_t);
int ebi_13_cell_payloads_pair_f32_2(Pair<float>*, Context*, float, float);
int ebi_13_cell_payloads_pair_f64_2(Pair<double>*, Context*, double, double);
int ebi_13_cell_payloads_via_ref_2(Pair<int64_t>*, Context*, int64_t, int64_t);
int ebi_13_cell_payloads_nested_2(Pair<uint64_t, uint32_t>*, Context*, uint64_t, uint32_t);
int ebi_13_cell_payloads_products_2(Pair<int16_t, uint64_t>*, Context*, int16_t, uint64_t);
int ebi_13_cell_payloads_arrays_2(Pair<uint32_t>*, Context*, const uint32_t*, uint64_t,
                                  const uint32_t*, uint64_t);
int ebi_13_cell_payloads_floats_2(float*, Context*, const float*, uint64_t, const float*, uint64_t);
int ebi_13_cell_payloads_wide_2(__int128_t*, Context*, const __int128_t*, uint64_t,
                                const __int128_t*, uint64_t);
int ebi_13_cell_payloads_by_length_2(uint32_t*, Context*, const uint32_t*, uint64_t,
                                     const uint32_t*, uint64_t);
int ebi_13_cell_payloads_indexed_2(uint32_t*, Context*, const uint32_t*, uint64_t, const uint32_t*,
                                   uint64_t);
int ebi_13_cell_payloads_inline_array_2(Pair<uint8_t, uint64_t>*, Context*, const uint64_t*,
                                        uint64_t, uint8_t);
int ebi_13_cell_payloads_empty_1(uint32_t*, Context*, const uint32_t*, uint64_t);
int ebi_13_cell_payloads_choice_1(Pair<uint32_t>*, Context*, const uint32_t*, uint64_t);
int ebi_13_cell_payloads_decision_2(uint8_t*, Context*, uint8_t, uint8_t);
int ebi_13_cell_payloads_optional_2(uint32_t*, Context*, uint8_t, uint32_t);
int ebi_13_cell_payloads_command_1(uint32_t*, Context*, uint8_t);
int ebi_13_cell_payloads_result_2(uint32_t*, Context*, uint8_t, uint32_t);
}

struct Call {
    uint64_t quota;
    uint64_t copied;
    int status{};
    unsigned fault{};

    template <typename T, typename... Args>
    T run(int (*entry)(T*, Context*, Args...), std::type_identity_t<Args>... args) const {
        Context* ctx{};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, quota));
#ifdef EBI_RT_TESTING
        if (fault)
            assert(!ebi_rt_test_fail_next(ctx, fault, EBI_RT_TRAP));
#endif
        T out, initial;
        std::memset(&out, 0x5a, sizeof(out));
        std::memset(&initial, 0x5a, sizeof(initial));
        auto result = entry(&out, ctx, args...);
        if (result != status)
            std::fprintf(stderr, "quota %lu, status %d, expected %d\n", quota, result, status);
        assert(result == status);
        assert(!status || !std::memcmp(&out, &initial, sizeof(out)));
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        assert(!stats.live_handles && !stats.charged_bytes && !stats.active_blocks);
        assert(stats.allocations == stats.releases && !stats.exit_reclaims);
        assert(stats.copied_bytes == copied);
        ebi_rt_v1_context_destroy(ctx);
        return out;
    }
};

template <typename T>
void numbers(int (*entry)(Pair<T>*, Context*, T, T)) {
    auto check = [&](T a, T b) {
        auto got = Call{sizeof(T), 5 * sizeof(T)}.run(entry, a, b);
        assert(!std::memcmp(&a, &got.first, sizeof(T)));
        assert(!std::memcmp(&b, &got.second, sizeof(T)));
    };
    using Range = std::numeric_limits<T>;
    check(Range::lowest(), Range::max());
    check(Range::max() / 3, Range::lowest() / 3);
    if constexpr (std::is_floating_point_v<T>) {
        check(-T{0}, Range::denorm_min());
        check(Range::denorm_min(), -T{0});
        Call{sizeof(T), 0, 6}.run(entry, Range::infinity(), 0);
        Call{sizeof(T), 0, 6}.run(entry, 0, Range::quiet_NaN());
    }
    // The caller matches {ok,C} explicitly. A failed allocation cannot
    // publish an owner or write any part of the aggregate result.
    Call{sizeof(T) - 1, 0, 3}.run(entry, 0, 1);
}

template <typename T, size_t N>
void replaceAll(int (*entry)(T*, Context*, const T*, uint64_t, const T*, uint64_t)) {
    T input[N]{1}, next[N]{2};
    auto check = [&](T last) {
        next[N - 1] = last;
        T got = Call{sizeof(input), 7 * sizeof(input)}.run(entry, input, N, next, N);
        assert(!std::memcmp(&got, &last, sizeof(T)));
        assert(input[0] == 1 && next[0] == 2);
    };
    check(std::numeric_limits<T>::lowest());
    check(std::numeric_limits<T>::max());
    if constexpr (std::is_floating_point_v<T>) {
        check(-T{0});
        check(std::numeric_limits<T>::denorm_min());
        next[0] = std::numeric_limits<T>::quiet_NaN();
        Call{sizeof(input), 0, 6}.run(entry, input, N, next, N);
        next[0] = 2;
    }
    Call{sizeof(input) - 1, 0, 3}.run(entry, input, N, next, N);
    Call{sizeof(input), 0, 5}.run(entry, input, N, next, N - 1);
}

int main() {
    numbers(ebi_13_cell_payloads_pair_u8_2);
    numbers(ebi_13_cell_payloads_pair_u16_2);
    numbers(ebi_13_cell_payloads_pair_u32_2);
    numbers(ebi_13_cell_payloads_pair_u64_2);
    numbers(ebi_13_cell_payloads_pair_u128_2);
    numbers(ebi_13_cell_payloads_pair_usize_2);
    numbers(ebi_13_cell_payloads_pair_i8_2);
    numbers(ebi_13_cell_payloads_pair_i16_2);
    numbers(ebi_13_cell_payloads_pair_i32_2);
    numbers(ebi_13_cell_payloads_pair_i64_2);
    numbers(ebi_13_cell_payloads_pair_i128_2);
    numbers(ebi_13_cell_payloads_pair_isize_2);
    numbers(ebi_13_cell_payloads_pair_f32_2);
    numbers(ebi_13_cell_payloads_pair_f64_2);
    numbers(ebi_13_cell_payloads_via_ref_2);

    auto record = Call{24, 75}.run(ebi_13_cell_payloads_nested_2, UINT64_MAX, 123);
    assert(record.first == UINT64_MAX && record.second == 99);
    Call{23, 0, 3}.run(ebi_13_cell_payloads_nested_2, 10, 20);
    auto product = Call{24, 60}.run(ebi_13_cell_payloads_products_2, INT16_MIN, UINT64_MAX);
    assert(product.first == INT16_MIN && product.second == UINT64_MAX);
    uint32_t old[] = {1, 2, UINT32_MAX}, next[] = {3, 4, 5};
    auto arrays = Call{12, 60}.run(ebi_13_cell_payloads_arrays_2, old, 3, next, 3);
    assert(arrays.first == 2 && arrays.second == 5);
    assert(old[1] == 2 && next[2] == 5);
    Call{12, 0, 5}.run(ebi_13_cell_payloads_arrays_2, old, 3, next, 2);
    replaceAll<float, 3>(ebi_13_cell_payloads_floats_2);
    replaceAll<__int128_t, 2>(ebi_13_cell_payloads_wide_2);
    auto last = Call{12, 24}.run(ebi_13_cell_payloads_by_length_2, nullptr, 0, old, 3);
    assert(last == UINT32_MAX);
    Call{12, 0, 5}.run(ebi_13_cell_payloads_by_length_2, nullptr, 0, old, 2);
    auto indexed = ebi_13_cell_payloads_indexed_2;
    auto third = Call{12, 60}.run(indexed, next, 2, old, 3);
    assert(third == UINT32_MAX);
    Call{12, 0, 5}.run(indexed, next, 1, old, 3);
    Call{12, 0, 5}.run(indexed, next, 2, old, 2);
    uint64_t wide[20]{};
    wide[19] = UINT64_MAX - 1;
    auto embedded = Call{168, 805}.run(ebi_13_cell_payloads_inline_array_2, wide, 20, 255);
    assert(embedded.first == 255 && embedded.second == wide[19]);
    auto empty = Call{0, 0}.run(ebi_13_cell_payloads_empty_1, nullptr, 0);
    assert(empty == 19);

    auto choice = Call{16, 71}.run(ebi_13_cell_payloads_choice_1, old, 3);
    assert(choice.first == UINT32_MAX && choice.second == 127);
    for (uint8_t flag : {0, 1}) {
        auto command = Call{2, flag ? 4u : 6u}.run(ebi_13_cell_payloads_command_1, flag);
        assert(command == (flag ? 1 : 2));
        auto result = Call{1, 4}.run(ebi_13_cell_payloads_decision_2, flag, !flag);
        assert(result == !flag);
        for (uint32_t x : {0u, UINT32_MAX}) {
            auto got = Call{8, flag ? 14u : 30u}.run(ebi_13_cell_payloads_optional_2, flag, x);
            assert(got == (flag ? 99 : x));
            auto reply = Call{8, flag ? 20u : 14u}.run(ebi_13_cell_payloads_result_2, flag, x);
            assert(reply == (flag ? x : 2));
        }
    }
#ifdef EBI_RT_TESTING
    Call{24, 15, 7, EBI_RT_TEST_CELL_LOAD}.run(ebi_13_cell_payloads_nested_2, 1, 2);
    Call{24, 24, 7, EBI_RT_TEST_CELL_STORE}.run(ebi_13_cell_payloads_products_2, 1, 2);
    Call{16, 57, 7, EBI_RT_TEST_CELL_TAKE}.run(ebi_13_cell_payloads_choice_1, old, 3);
#endif
    std::puts("PASS cell payloads");
}
