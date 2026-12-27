// Compare the generated entry points with scalar reductions, including the
// exact order of callback effects delivered to the real mailbox.
#include "ebi_mailbox.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

using Context = ebi_rt_context;
using Status = int32_t;
using Byte = uint8_t;
using Sum = uint32_t;
using Size = uint64_t;
using Wide = __int128_t;

extern "C" {
Status ebi_9_sequences_selected_1(Sum*, const Byte*, Size);
Status ebi_9_sequences_bounded_1(Sum*, const Byte*, Size);
Status ebi_9_sequences_single_1(Sum*, const Byte*, Size);
Status ebi_9_sequences_empty_1(Sum*, const Byte*, Size);
Status ebi_9_sequences_raised_1(Sum*, const Byte*, Size);
Status ebi_9_sequences_captures_3(Sum*, const Byte*, Size, Byte, uint16_t);
Status ebi_9_sequences_shared_1(Sum*, const Byte*, Size);
Status ebi_9_sequences_retained_2(uint16_t*, const Byte*, Size, Wide);
Status ebi_9_sequences_squared_2(uint16_t*, const Byte*, Size, Wide);
Status ebi_9_sequences_repeated_1(Sum*, Byte);
Status ebi_9_sequences_local_2(Sum*, Byte, Byte);
Status ebi_9_sequences_rounded_1(float*, const Byte*, Size);
Status ebi_9_sequences_signed_1(Wide*, const Byte*, Size);
Status ebi_9_sequences_filled_2(Byte*, Byte, Wide);
Status ebi_9_sequences_copied_2(Byte*, const Byte*, Size, Wide);
Status ebi_9_sequences_named_copy_2(Byte*, const Byte*, Size, Wide);
Status ebi_9_sequences_copy63_2(Byte*, const Byte*, Size, Wide);
Status ebi_9_sequences_copy64_2(Byte*, const Byte*, Size, Wide);

Status ebi_16_sequences_errors_ordered_1(Sum*, const Byte*, Size);
Status ebi_16_sequences_errors_empty_1(Sum*, const Byte*, Size);
Status ebi_16_sequences_errors_caught_1(Sum*, const Byte*, Size);
Status ebi_16_sequences_errors_same_1(Byte*, Byte);

Status ebi_15_sequences_trace_ordered_1(Sum*, Context*, const Byte*, Size);
Status ebi_15_sequences_trace_empty_1(Sum*, Context*, const Byte*, Size);
Status ebi_15_sequences_trace_staged_1(Sum*, Context*, const Byte*, Size);
Status ebi_15_sequences_trace_init_1(Size*, Context*, Byte);
Status ebi_15_sequences_trace_tuple_2(Byte*, Context*, Byte, Byte);
Status ebi_15_sequences_trace_reserved_1(Sum*, Context*, const Byte*, Size);
decltype(ebi_rt_v1_send_atom) __real_ebi_rt_v1_send_atom;
}

namespace {
Size calls{};
std::vector<std::string_view> messages;

void check(bool valid, const char* why) {
    if (!valid) {
        std::cerr << why << " at native call " << calls << '\n';
        std::exit(1);
    }
}

template <typename T, typename... Params, typename... Args>
void expect(Status (*entry)(T*, Params...), Status code, std::type_identity_t<T> value,
            Args... args) {
    // A caller may inspect the payload only on success. On every other exit
    // check its raw storage against the original sentinel bytes.
    struct Slot {
        Byte prefix[16];
        T result;
        Byte suffix[16];
    } slot;
    std::memset(&slot, 0xa5, sizeof(slot));
    Slot expected;
    std::memcpy(&expected, &slot, sizeof(slot));
    if (code == 0)
        expected.result = value;
    ++calls;
    const auto status = entry(&slot.result, args...);
    if (status != code)
        std::cerr << "expected " << code << " got " << status << '\n';
    check(status == code, "wrong entry status");
    check(!std::memcmp(&slot, &expected, sizeof(slot)), "wrong result slot");
}

Sum selected(Byte x) {
    const Sum square = x * x;
    return square > 9 ? square : 0;
}

void four(std::array<Byte, 4> data, Status bounds) {
    const auto original = data;
    auto ptr = data.data();
    std::array<uint16_t, 4> squares{}, kept{};
    Size n{};
    Sum sum{}, raised{};
    for (Size i = 0; i < data.size(); ++i) {
        squares[i] = data[i] * data[i];
        if (squares[i] > 9) {
            kept[n++] = squares[i];
            sum += squares[i];
        }
        if (data[i] + 1 > 3)
            raised += data[i] + 1;
    }
    expect(ebi_9_sequences_selected_1, 0, sum, ptr, 4);
    expect(ebi_9_sequences_shared_1, 0, n * 1000000 + sum + squares[0], ptr, 4);
    expect(ebi_9_sequences_raised_1, 0, raised, ptr, 4);
    for (auto [delta, cut] : {std::pair{0, 0}, {2, 3}, {127, 255}, {255, 256}, {255, 65535}}) {
        Sum captured{};
        for (auto x : original)
            if (x + delta > cut)
                captured += x + delta;
        expect(ebi_9_sequences_captures_3, 0, captured, ptr, 4, delta, cut);
    }
    constexpr Wide indices[]{-1, 0, 1, 2, 3, 4, Wide(1) << 64};
    for (auto i : indices) {
        const bool present = i >= 0 && i < n;
        const bool within = i >= 0 && i < 4;
        expect(ebi_9_sequences_retained_2, present ? 0 : bounds, present ? kept[i] : 0, ptr, 4, i);
        expect(ebi_9_sequences_squared_2, within ? 0 : bounds, within ? squares[i] : 0, ptr, 4, i);
    }
    check(original == data, "input array modified");
}

void numeric(Status bounds) {
    constexpr Byte sample[]{0, 2, 3, 4};
    expect(ebi_9_sequences_selected_1, 0, 16, sample, 4);
    expect(ebi_9_sequences_selected_1, 5, 0, sample, 3);
    expect(ebi_9_sequences_selected_1, 2, 0, nullptr, 4);
    expect(ebi_9_sequences_empty_1, 0, 0, nullptr, 0);
    for (Sum x = 0; x < 256; ++x) {
        const Byte value = x, other = 255 - x;
        expect(ebi_9_sequences_single_1, 0, selected(value), &value, 1);
        expect(ebi_9_sequences_repeated_1, 0, value > 9 ? 5 * x : 0, value);
        expect(ebi_9_sequences_local_2, 0, selected(value) + selected(other) + 16, value, other);
    }
    constexpr Byte values[]{0, 1, 2, 3, 4, 5, 127, 255};
    for (auto a : values)
        for (auto b : values)
            for (auto c : values)
                for (auto d : values)
                    four({a, b, c, d}, bounds);

    std::array<Byte, 4096> large{};
    expect(ebi_9_sequences_bounded_1, 0, 0, large.data(), large.size());
    large.fill(255);
    expect(ebi_9_sequences_bounded_1, 0, 266342400, large.data(), large.size());
    Sum total{};
    for (Size i = 0; i < large.size(); ++i) {
        large[i] = Byte(i);
        total += selected(large[i]);
    }
    expect(ebi_9_sequences_bounded_1, 0, total, large.data(), large.size());
    for (Size i = 0; i < large.size(); ++i)
        large[i] = Byte(i * 97 ^ (i >> 8));
    const auto original = large;
    constexpr Wide indices[]{-1, 0, 1, 255, 256, 2048, 4095, 4096, Wide(1) << 64};
    for (auto i : indices) {
        const bool valid = i >= 0 && i < 4096;
        const auto status = valid ? 0 : bounds;
        expect(ebi_9_sequences_filled_2, status, 151, 151, i);
        for (auto copy : {ebi_9_sequences_copied_2, ebi_9_sequences_named_copy_2})
            expect(copy, status, valid ? original[i] : 0, large.data(), large.size(), i);
    }
    constexpr Wide edges[]{-1, 0, 1, 31, 32, 62, 63, 64, Wide(1) << 64};
    for (Size length : {63, 64}) {
        const auto copy = length == 63 ? ebi_9_sequences_copy63_2 : ebi_9_sequences_copy64_2;
        for (auto i : edges) {
            const bool valid = i >= 0 && i < length;
            expect(copy, valid ? 0 : bounds, valid ? original[i] : 0, large.data(), length, i);
        }
    }
    check(large == original, "copy modified the source");
    std::cout << "numeric " << calls << ' ' << total << '\n';
}

void reductions() {
    constexpr auto high = std::numeric_limits<float>::max();
    constexpr auto tiny = std::numeric_limits<float>::denorm_min();
    constexpr auto inf = std::numeric_limits<float>::infinity();
    constexpr auto nan = std::numeric_limits<float>::quiet_NaN();
    constexpr float inputs[][3]{{16777216, 1, -16777216},
                                {16777216, -16777216, 1},
                                {16777216, 3, -16777216},
                                {tiny, tiny, -tiny},
                                {-0.f, 0.f, -0.f},
                                {high, -high, 1},
                                {high, high, -high},
                                {0, inf, 1},
                                {1, 2, nan}};
    for (const auto& input : inputs) {
        // Force a rounding point after every addition. Reassociation or
        // widening the accumulator changes the first and third examples.
        volatile float rounded = 0;
        for (auto x : input)
            rounded = rounded + x;
        alignas(8) Byte bytes[sizeof(input) + 1]{};
        std::memcpy(bytes + 1, input, sizeof(input));
        const bool valid = std::ranges::all_of(input, [](float x) { return std::isfinite(x); });
        const Status status = valid ? (std::isfinite(rounded) ? 0 : 1) : 6;
        expect(ebi_9_sequences_rounded_1, status, rounded, bytes + 1, 3);
    }
    constexpr int64_t wide[][3]{{INT64_MAX, INT64_MAX, INT64_MAX},
                                {INT64_MIN, INT64_MIN, INT64_MIN},
                                {INT64_MAX, 1, INT64_MIN},
                                {INT64_MIN, -1, INT64_MAX}};
    for (const auto& input : wide) {
        alignas(8) Byte bytes[sizeof(input) + 1]{};
        std::memcpy(bytes + 1, input, sizeof(input));
        expect(ebi_9_sequences_signed_1, 0, Wide(input[0]) + input[1] + input[2], bytes + 1, 3);
    }
    std::cout << "reductions " << calls << '\n';
}

void errors(Status map, Status filter, Status raised, Status returned) {
    constexpr Byte second[]{1, 2}, first[]{2, 3}, none[]{1, 3};
    expect(ebi_16_sequences_errors_ordered_1, map, 0, second, 2);
    expect(ebi_16_sequences_errors_ordered_1, map, 0, first, 2);
    expect(ebi_16_sequences_errors_ordered_1, filter, 0, none, 2);
    expect(ebi_16_sequences_errors_empty_1, 0, 0, nullptr, 0);
    expect(ebi_16_sequences_errors_caught_1, 0, 2, second, 2);
    expect(ebi_16_sequences_errors_caught_1, 0, 1, none, 2);
    expect(ebi_16_sequences_errors_same_1, raised, 0, 0);
    expect(ebi_16_sequences_errors_same_1, returned, 0, 1);
    expect(ebi_16_sequences_errors_same_1, 0, 255, 255);
    std::cout << "errors " << calls << '\n';
}

void effects(Status map, Status filter) {
    Context* ctx{};
    check(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 4096), "context");
    Size sent{};
    auto events = [&](std::initializer_list<std::string_view> expected) {
        check(std::ranges::equal(messages, expected), "wrong callback order");
        sent += expected.size();
        ebi_rt_mailbox_stats mailbox{};
        check(!ebi_rt_v1_mailbox_stats(&mailbox, ctx) && mailbox.sends == sent &&
                  mailbox.queued == sent && !mailbox.suspensions && !mailbox.receives,
              "wrong message count");
        for (const auto message : messages)
            std::cout << message << ' ';
        std::cout << '\n';
        messages.clear();
    };
    constexpr Byte data[]{1, 2, 7, 3}, first[]{2, 3}, none[]{1, 3};
    expect(ebi_15_sequences_trace_ordered_1, map, 0, ctx, data, 2);
    events({"mapped", "map_two", "finished"});
    expect(ebi_15_sequences_trace_ordered_1, map, 0, ctx, first, 2);
    events({"map_two", "finished"});
    expect(ebi_15_sequences_trace_ordered_1, filter, 0, ctx, none, 2);
    events({"mapped", "mapped", "filtered", "finished"});
    expect(ebi_15_sequences_trace_empty_1, 0, 0, ctx, nullptr, 0);
    events({});
    expect(ebi_15_sequences_trace_staged_1, 0, 7, ctx, data, 4);
    events({"visit", "visit", "visit", "visit", "test", "test", "test", "test"});
    expect(ebi_15_sequences_trace_init_1, 0, 0, ctx, 255);
    events({"initialized"});
    expect(ebi_15_sequences_trace_tuple_2, 0, 129, ctx, 11, 129);
    events({"first", "second"});
    ebi_rt_stats resources{};
    expect(ebi_15_sequences_trace_reserved_1, 3, 0, ctx, data, 4);
    check(!ebi_rt_v1_stats(&resources, ctx) && !resources.allocations && !resources.implicit_drops,
          "allocation failure acquired an owner");
    check(!ebi_rt_v1_set_quota(ctx, 3), "quota");
    expect(ebi_15_sequences_trace_reserved_1, 0, 12, ctx, data, 4);
    check(!ebi_rt_v1_stats(&resources, ctx) && resources.allocations == 1 &&
              resources.zeroed_bytes == 3 && resources.implicit_drops == 1 &&
              resources.releases == 1 && !resources.charged_bytes && !resources.live_handles,
          "wrong explicit allocation or cleanup");
    events({});
    check(!ebi_rt_v1_context_exit(ctx), "context exit");
    ebi_rt_mailbox_stats mailbox{};
    check(!ebi_rt_v1_mailbox_stats(&mailbox, ctx) && !mailbox.queued &&
              mailbox.exit_discards == sent,
          "mailbox cleanup");
    ebi_rt_v1_context_destroy(ctx);
    std::cout << "effects " << calls << ' ' << sent << '\n';
}
} // namespace

extern "C" Status __wrap_ebi_rt_v1_send_atom(Context* ctx, const char* atom) {
    const auto status = __real_ebi_rt_v1_send_atom(ctx, atom);
    if (!status)
        messages.emplace_back(atom);
    return status;
}

int main(int argc, char** argv) {
    if (argc != 8)
        return 2;
    numeric(std::stoi(argv[1]));
    reductions();
    errors(std::stoi(argv[2]), std::stoi(argv[3]), std::stoi(argv[4]), std::stoi(argv[5]));
    effects(std::stoi(argv[6]), std::stoi(argv[7]));
}
