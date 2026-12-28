// Time the generated entry, including its bounds checks.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef EBI_DISPATCH_CHARGE
#include <cpuid.h>
extern "C" uint32_t ebi_4_wide_charge_1(void*, const uint32_t*, uint64_t);
extern "C" uint32_t ebi_cpu_v1_4_wide();
constexpr auto entry = ebi_4_wide_charge_1;
constexpr auto query = ebi_cpu_v1_4_wide;
#else
extern "C" uint32_t ebi_9_bench_sum_sum_1(void*, const uint32_t*, uint64_t);
constexpr auto entry = ebi_9_bench_sum_sum_1;
#ifdef EBI_DISPATCH
extern "C" uint32_t ebi_cpu_v1_9_bench_sum();
constexpr auto query = ebi_cpu_v1_9_bench_sum;
#endif
#endif

namespace {
using Clock = std::chrono::steady_clock;
struct Result {
    uint64_t value{};
    uint32_t status{};
};

// The linked disassembly must contain the public entry call between the two clock reads.
extern "C" [[gnu::noinline]] int64_t run_batch(const uint32_t* input, size_t length,
                                               Result* results, size_t calls) {
    const auto start = Clock::now();
    for (size_t i = 0; i < calls; ++i)
        results[i].status = entry(&results[i].value, input, length);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

int64_t run(std::span<const uint32_t> input, std::span<Result> results, uint64_t expected) {
    std::fill(results.begin(), results.end(), Result{UINT64_MAX, UINT32_MAX});
    const auto elapsed = run_batch(input.data(), input.size(), results.data(), results.size());
    for (const auto& out : results)
        if (out.status != 0 || out.value != expected)
            throw std::runtime_error("unexpected status or result");
    if (elapsed <= 0)
        throw std::runtime_error("clock did not advance");
    return elapsed;
}

#ifdef EBI_DISPATCH_CHARGE
// Cross-check the public selector without touching its cache before the first long call.
uint32_t available() {
    unsigned a, b, c, d;
    constexpr auto required = bit_SSE3 | bit_SSSE3 | bit_SSE4_1 | bit_SSE4_2 | bit_POPCNT |
                              bit_XSAVE | bit_OSXSAVE | bit_AVX;
    if (!__get_cpuid(1, &a, &b, &c, &d) || (c & required) != required)
        return 0;
    const bool wide = (c & bit_FMA) && (c & bit_F16C);
    unsigned state, high;
    __asm__ volatile("xgetbv" : "=a"(state), "=d"(high) : "c"(0));
    if ((state & 6) != 6 || !__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(b & bit_AVX2))
        return 0;
    return wide && (b & bit_AVX512F) && (state & 0xe6) == 0xe6 ? 2 : 1;
}
#endif

void measure(size_t length, uint64_t seed, size_t elements) {
    std::mt19937_64 random(seed);
    // Start one element past the allocation to include unaligned vector loads.
    std::vector<uint32_t> storage(length + 1);
    std::span<uint32_t> input(storage.data() + 1, length);
    uint64_t sum = 0;
    uint64_t hash = 14695981039346656037ULL;
    for (auto& x : input) {
        x = static_cast<uint32_t>(random());
        sum += x;
        hash = (hash ^ x) * 1099511628211ULL;
    }

#ifdef EBI_DISPATCH_CHARGE
    const auto expected = sum / 3 + 11;
#else
    const auto expected = sum;
#endif
    const size_t calls = std::clamp<size_t>(elements / length, 4, 65536);
    std::vector<Result> outputs(calls);
    // Querying the selector can prime the cache. Leave the first short call
    // and the first call at the dispatch threshold free of prior probes.
    const auto initial = run(input, std::span(outputs).first(1), expected);
    uint32_t selected = 0;
#if defined(EBI_DISPATCH) || defined(EBI_DISPATCH_CHARGE)
    if (length >= 64) {
        selected = query();
#ifdef EBI_DISPATCH_CHARGE
        if (selected != available())
            throw std::runtime_error("selector disagrees with CPUID or XCR0");
#endif
    }
#endif
    run(input, std::span(outputs).first(std::min<size_t>(calls, 8)), expected);
    const auto steady = run(input, outputs, expected);
    std::cout << length << ' ' << calls << ' ' << (length == 31 || length == 64 ? initial : 0)
              << ' ' << steady << ' ' << selected << ' ' << sum << ' ' << hash << '\n';
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3)
        return 2;
    auto seed = std::stoull(argv[1]);
    const auto elements = std::stoull(argv[2]);
    for (size_t length : {31, 63, 64, 65, 512, 4096, 65537, 1048577})
        measure(length, seed++, elements);
}
