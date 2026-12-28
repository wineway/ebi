// Compare the original input, mapped length, retained prefix and reduction
// for the same varying lengths with and without native sequence fusion.
#include "ebi_runtime.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <type_traits>

using Byte = uint8_t;
using Count = uint16_t;
using Size = uint64_t;
using Sum = uint32_t;
using Status = int32_t;
using Wide = __int128_t;
using Data = const Byte*;

extern "C" {
Status ebi_17_sequences_dynamic_selected_2(Sum*, Data, Size, Count);
Status ebi_17_sequences_dynamic_reversed_2(Sum*, Count, Data, Size);
Status ebi_17_sequences_dynamic_shared_2(Sum*, Data, Size, Count);
Status ebi_17_sequences_dynamic_retained_3(Count*, Data, Size, Count, Wide);
Status ebi_17_sequences_dynamic_squared_3(Count*, Data, Size, Count, Wide);
Status ebi_17_sequences_dynamic_captured_3(Sum*, Data, Size, Count, Count);
Status ebi_17_sequences_dynamic_ordered_2(Sum*, Data, Size, Count);
Status ebi_17_sequences_dynamic_signed_2(int32_t*, Data, Size, Byte);
Status ebi_17_sequences_dynamic_rounded_2(float*, const float*, Size, Count);
Status ebi_17_sequences_dynamic_separate_4(Sum*, Data, Size, Byte, Data, Size, Count);
Status ebi_17_sequences_dynamic_aligned_3(Sum*, Data, Size, Byte, Data, Size);
Status ebi_17_sequences_dynamic_exchange_5(Sum*, Byte, Data, Size, Byte, Data, Size, Byte);
Status ebi_17_sequences_dynamic_branch_5(Sum*, Byte, Data, Size, Data, Size, Count, Byte);
Status ebi_17_sequences_dynamic_budget_3(Sum*, Count, const Count*, Size, Data, Size);
Status ebi_14_sequence_quota_reserved_2(Sum*, ebi_rt_context*, Data, Size, Count);
Status ebi_14_sequence_quota_ordered_2(Sum*, ebi_rt_context*, Data, Size, Count);
}

namespace {
size_t calls{};

template <typename T, typename... Params, typename... Args>
void expect(Status (*entry)(T*, Params...), Status status, std::type_identity_t<T> result,
            Args... args) {
    // Check the slot and adjacent bytes, including all non-success statuses.
    struct Slot {
        Byte prefix[16];
        T value;
        Byte suffix[16];
    } actual, expected;
    std::memset(&actual, 0xa5, sizeof(actual));
    std::memcpy(&expected, &actual, sizeof(actual));
    if (!status)
        expected.value = result;
    ++calls;
    auto code = entry(&actual.value, args...);
    if (code != status || std::memcmp(&actual, &expected, sizeof(actual))) {
        std::cerr << "dynamic call " << calls << " expected status " << status << " got " << code;
        if (!status && !code)
            std::cerr << " expected slot " << expected.value << " got " << actual.value;
        std::cerr << '\n';
        std::exit(1);
    }
}

void checkLengths(Status bounds) {
    constexpr Byte sample[]{0, 2, 3, 4};
    expect(ebi_17_sequences_dynamic_selected_2, 0, 0, nullptr, 0, 0);
    expect(ebi_17_sequences_dynamic_reversed_2, 0, 0, 0, nullptr, 0);
    expect(ebi_17_sequences_dynamic_selected_2, 0, 16, sample, 4, 4);
    expect(ebi_17_sequences_dynamic_reversed_2, 0, 16, 4, sample, 4);
    std::array<Byte, 4096> data{};
    data.fill(255);
    expect(ebi_17_sequences_dynamic_selected_2, 0, 266342400, data.data(), 4096, 4096);
    expect(ebi_17_sequences_dynamic_reversed_2, 0, 266342400, 4096, data.data(), 4096);
    for (Size i = 0; i < data.size(); ++i)
        data[i] = i % 3 == 0 ? Byte(i % 4) : Byte(i * 73 + (i >> 8));
    const auto original = data;
    std::array<Count, 4096> kept{};
    Size retained{};
    int32_t negative{};
    Sum sum{}, high{};
    for (Size n = 0; n <= data.size(); ++n) {
        if (n) {
            const int x = original[n - 1];
            const Sum square = x * x;
            if (square > 9) {
                kept[retained++] = square;
                sum += square;
            }
            if (square > 4096)
                high += square;
            if (x < 128)
                negative += x - 128;
        }
        const auto* ptr = data.data();
        expect(ebi_17_sequences_dynamic_selected_2, 0, sum, ptr, n, n);
        if (n <= 255)
            expect(ebi_17_sequences_dynamic_signed_2, 0, negative, ptr, n, n);
        if (n > 32 && n % 127 && n < 4095)
            continue;
        expect(ebi_17_sequences_dynamic_reversed_2, 0, sum, n, ptr, n);
        expect(ebi_17_sequences_dynamic_shared_2, 0, sum + n + retained, ptr, n, n);
        expect(ebi_17_sequences_dynamic_captured_3, 0, high, ptr, n, n, 4096);
        expect(ebi_17_sequences_dynamic_separate_4, 0, sum, ptr, n, 4, sample, 4, n);
        const Wide indices[]{-1,          0,       Wide(retained) - 1, Wide(retained),
                             Wide(n) - 1, Wide(n), Wide(1) << 64};
        for (auto i : indices) {
            const bool present = i >= 0 && i < retained;
            const bool within = i >= 0 && i < n;
            expect(ebi_17_sequences_dynamic_retained_3, present ? 0 : bounds, present ? kept[i] : 0,
                   ptr, n, n, i);
            expect(ebi_17_sequences_dynamic_squared_3, within ? 0 : bounds,
                   within ? original[i] * original[i] : 0, ptr, n, n, i);
        }
    }
    if (data != original)
        std::exit(1);
}

void frames() {
    constexpr Count left[]{0, 8, 9, 65535};
    constexpr Byte right[]{0, 2, 3, 4};
    expect(ebi_17_sequences_dynamic_budget_3, 0, 0, 0, nullptr, 0, nullptr, 0);
    expect(ebi_17_sequences_dynamic_budget_3, 0, 65571, 4, left, 4, right, 4);
    expect(ebi_17_sequences_dynamic_budget_3, 5, 0, 4, left, 4, right, 3);
    std::array<Count, 4096> a{};
    std::array<Byte, 4096> b{};
    a.fill(65535);
    b.fill(255);
    expect(ebi_17_sequences_dynamic_budget_3, 0, 534777856, 4096, a.data(), 4096, b.data(), 4096);
}

void validate(Status map, Status filter) {
    constexpr Byte sample[]{0, 2, 3, 4}, last[]{255};
    // Only the first element is visible on the second call.
    expect(ebi_17_sequences_dynamic_ordered_2, 0, 0, nullptr, 0, 0);
    expect(ebi_17_sequences_dynamic_ordered_2, filter, 0, sample, 1, 1);
    expect(ebi_17_sequences_dynamic_ordered_2, map, 0, sample, 2, 2);
    expect(ebi_17_sequences_dynamic_ordered_2, 2, 0, sample, 2, 1);
    expect(ebi_17_sequences_dynamic_selected_2, 2, 0, sample, 4, 3);
    expect(ebi_17_sequences_dynamic_reversed_2, 5, 0, 3, sample, 4);
    expect(ebi_17_sequences_dynamic_selected_2, 2, 0, nullptr, 1, 1);
    expect(ebi_17_sequences_dynamic_selected_2, 2, 0, reinterpret_cast<Data>(UINTPTR_MAX), 1, 1);
    expect(ebi_17_sequences_dynamic_selected_2, 2, 0, sample, UINT64_MAX, 0);
    expect(ebi_17_sequences_dynamic_selected_2, 2, 0, sample, 4097, 4097);
    expect(ebi_17_sequences_dynamic_reversed_2, 2, 0, 4097, sample, 4097);
    expect(ebi_17_sequences_dynamic_separate_4, 5, 0, sample, 4, 2, sample, 3, 4);
    expect(ebi_17_sequences_dynamic_aligned_3, 0, 16, sample, 4, 4, sample, 4);
    expect(ebi_17_sequences_dynamic_aligned_3, 2, 0, nullptr, 0, 0, nullptr, 0);
    expect(ebi_17_sequences_dynamic_aligned_3, 5, 0, sample, 4, 4, sample, 3);
    expect(ebi_17_sequences_dynamic_exchange_5, 0, 16, 4, sample, 4, 1, last, 1, 0);
    expect(ebi_17_sequences_dynamic_exchange_5, 0, 65025, 4, sample, 4, 1, last, 1, 1);
    expect(ebi_17_sequences_dynamic_exchange_5, 0, 0, 4, sample, 4, 0, nullptr, 0, 1);
    expect(ebi_17_sequences_dynamic_exchange_5, 5, 0, 4, sample, 4, 0, last, 1, 1);
    expect(ebi_17_sequences_dynamic_branch_5, 0, 65025, 1, last, 1, sample, 4, 4, 1);
    expect(ebi_17_sequences_dynamic_branch_5, 0, 16, 1, last, 1, sample, 4, 4, 0);
    expect(ebi_17_sequences_dynamic_branch_5, 0, 0, 0, nullptr, 0, sample, 4, 4, 1);
    expect(ebi_17_sequences_dynamic_branch_5, 0, 0, 1, last, 1, nullptr, 0, 0, 0);
    expect(ebi_17_sequences_dynamic_branch_5, 5, 0, 0, last, 1, sample, 4, 4, 0);
    expect(ebi_17_sequences_dynamic_branch_5, 2, 0, 1, last, 1, sample, 4, 3, 1);
}

void quota(Status map, Status filter) {
    ebi_rt_context* ctx{};
    if (ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 4096))
        std::exit(1);
    auto verify = [&](Size drops, Size frees) {
        ebi_rt_stats stats{};
        const auto total = drops + frees;
        if (ebi_rt_v1_stats(&stats, ctx) || stats.allocations != total ||
            stats.zeroed_bytes != 3 * total || stats.releases != total ||
            stats.implicit_drops != drops || stats.explicit_frees != frees || stats.charged_bytes ||
            stats.live_handles) {
            std::cerr << "unexpected reservation or release at call " << calls << '\n';
            std::exit(1);
        }
    };
    constexpr Byte sample[]{0, 2, 3, 4};
    expect(ebi_14_sequence_quota_reserved_2, 3, 0, ctx, nullptr, 0, 0);
    expect(ebi_14_sequence_quota_ordered_2, 3, 0, ctx, sample, 4, 4);
    verify(0, 0);
    if (ebi_rt_v1_set_quota(ctx, 3))
        std::exit(1);
    expect(ebi_14_sequence_quota_reserved_2, 2, 0, ctx, sample, 4, 3);
    verify(0, 0);
    expect(ebi_14_sequence_quota_reserved_2, 0, 0, ctx, nullptr, 0, 0);
    verify(1, 0);
    expect(ebi_14_sequence_quota_reserved_2, 0, 16, ctx, sample, 4, 4);
    verify(2, 0);
    expect(ebi_14_sequence_quota_ordered_2, 0, 0, ctx, nullptr, 0, 0);
    verify(2, 1);
    expect(ebi_14_sequence_quota_ordered_2, filter, 0, ctx, sample, 1, 1);
    verify(2, 2);
    expect(ebi_14_sequence_quota_ordered_2, map, 0, ctx, sample, 4, 4);
    verify(2, 3);
    if (ebi_rt_v1_context_exit(ctx))
        std::exit(1);
    ebi_rt_v1_context_destroy(ctx);
}

void floats() {
    constexpr float rounded[]{16777216, 1, -16777216, 1, std::numeric_limits<float>::infinity()};
    constexpr auto max = std::numeric_limits<float>::max();
    constexpr float overflow[]{max, max, -max};
    expect(ebi_17_sequences_dynamic_rounded_2, 0, 0.f, rounded, 3, 3);
    expect(ebi_17_sequences_dynamic_rounded_2, 0, 1.f, rounded, 4, 4);
    expect(ebi_17_sequences_dynamic_rounded_2, 6, 0.f, rounded, 5, 5);
    expect(ebi_17_sequences_dynamic_rounded_2, 2, 0.f, rounded, 5, 4);
    expect(ebi_17_sequences_dynamic_rounded_2, 1, 0.f, overflow, 3, 3);
    std::array<float, 4096> data{};
    data.fill(1.f);
    expect(ebi_17_sequences_dynamic_rounded_2, 0, 4096.f, data.data(), 4096, 4096);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 6)
        return 1;
    checkLengths(std::stoi(argv[1]));
    frames();
    validate(std::stoi(argv[2]), std::stoi(argv[3]));
    quota(std::stoi(argv[4]), std::stoi(argv[5]));
    floats();
    std::cout << "dynamic " << calls << '\n';
}
