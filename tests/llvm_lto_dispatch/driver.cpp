// Use the same baseline host for the ordinary, ThinLTO and full LTO objects.
#include <algorithm>
#include <array>
#include <bit>
#include <cpuid.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

extern "C" {
unsigned ebi_4_wide_charge_1(void*, const void*, uint64_t);
unsigned ebi_7_bounded_charge_1(void*, const void*, uint64_t);
unsigned ebi_5_proxy_sum_1(void*, const void*, uint64_t);
unsigned ebi_4_peer_cost_1(void*, uint64_t);
unsigned ebi_4_peer_round_step_3(void*, float, float, float);
__attribute__((weak)) unsigned ebi_cpu_v1_4_wide();
__attribute__((weak)) unsigned ebi_cpu_v1_7_bounded();
}

namespace {
[[noreturn]] void fail(int line, const char* expr) {
    std::fprintf(stderr, "LTO dispatch check failed at line %d (%s)\n", line, expr);
    std::exit(1);
}
#define CHECK(expr) ((expr) ? void() : fail(__LINE__, #expr))

int available() {
    unsigned a, b, c, d;
    constexpr unsigned common = bit_SSE3 | bit_SSSE3 | bit_SSE4_1 | bit_SSE4_2 | bit_POPCNT |
                                bit_XSAVE | bit_OSXSAVE | bit_AVX;
    if (!__get_cpuid(1, &a, &b, &c, &d) || (c & common) != common)
        return 0;
    const bool wide = (c & (bit_FMA | bit_F16C)) == (bit_FMA | bit_F16C);
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(b & bit_AVX2))
        return 0;
    unsigned state, high;
    __asm__ volatile("xgetbv" : "=a"(state), "=d"(high) : "c"(0));
    if ((state & 6) != 6)
        return 0;
    return wide && (b & bit_AVX512F) && (state & 0xe6) == 0xe6 ? 2 : 1;
}

uint64_t cost(uint64_t x) {
    return x / 3 + 11;
}

void wide() {
    // Exercise an unaligned slice with every vector tail. Check the original
    // sum independently through the checked import of the same reduction.
    alignas(64) std::array<uint8_t, 1 + 4 * 131> data{};
    uint64_t sum = 0;
    for (unsigned n = 0; n <= 131; ++n) {
        if (n) {
            const uint32_t x = UINT32_MAX - 65537 * n;
            std::memcpy(data.data() + 1 + 4 * (n - 1), &x, 4);
            sum += x;
        }
        const auto* slice = n ? data.data() + 1 : nullptr;
        uint64_t total = UINT64_MAX, charge = UINT64_MAX;
        CHECK(!ebi_5_proxy_sum_1(&total, slice, n) && total == sum);
        CHECK(!ebi_4_wide_charge_1(&charge, slice, n) && charge == cost(sum));
    }
    uint64_t out = 42;
    CHECK(ebi_4_wide_charge_1(nullptr, data.data(), 1) == 2);
    CHECK(ebi_4_wide_charge_1(&out, nullptr, 1) == 2 && out == 42);
    CHECK(ebi_4_wide_charge_1(&out, data.data(), uint64_t{1} << 62) == 2 && out == 42);
    CHECK(!ebi_4_peer_cost_1(&out, UINT64_MAX) && out == cost(UINT64_MAX));
}

void bounded(unsigned overflow) {
    std::array<uint8_t, 258> bytes;
    bytes.fill(255);
    for (unsigned n = 0; n <= 257; ++n) {
        uint64_t out = UINT64_MAX;
        CHECK(!ebi_7_bounded_charge_1(&out, bytes.data(), n) && out == cost(255 * n));
    }
    // The same length beyond the proof bound admits either outcome. Only a
    // successful reduction may reach the scalar import and commit the charge.
    std::array<uint64_t, 3> slots{37, 19, 41};
    const auto before = slots;
    CHECK(ebi_7_bounded_charge_1(&slots[1], bytes.data(), 258) == overflow && slots == before);
    bytes.back() = 0;
    CHECK(!ebi_7_bounded_charge_1(&slots[1], bytes.data(), 258) && slots[1] == cost(UINT16_MAX));
    slots[1] = before[1];
    CHECK(slots == before);
}

void strict() {
    // A fused multiply-add would return a nonzero result.
    float out = 42;
    CHECK(!ebi_4_peer_round_step_3(&out, 1 + 0x1p-23f, 1 - 0x1p-23f, -1));
    CHECK(std::bit_cast<uint32_t>(out) == 0);
    out = 42;
    CHECK(ebi_4_peer_round_step_3(&out, std::numeric_limits<float>::infinity(), 1, 0) == 6 &&
          out == 42);
    CHECK(ebi_4_peer_round_step_3(&out, std::numeric_limits<float>::max(), 2, 1) == 1 && out == 42);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 3);
    wide();
    bounded(std::atoi(argv[2]));
    strict();
    const int cpu = available();
    const int expected = std::min(cpu, std::atoi(argv[1]));
    auto selected = [expected](unsigned (*query)()) {
        if (!query) {
            CHECK(expected < 0);
            return -1;
        }
        const unsigned actual = query();
        CHECK(expected >= 0 && actual == static_cast<unsigned>(expected));
        return static_cast<int>(actual);
    };
    std::printf("host=%d wide=%d bounded=%d\n", cpu, selected(ebi_cpu_v1_4_wide),
                selected(ebi_cpu_v1_7_bounded));
}
