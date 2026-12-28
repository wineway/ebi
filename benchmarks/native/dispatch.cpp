// Time the generated entry, including its bounds checks, not a host sum.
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

extern "C" uint32_t ebi_9_bench_sum_sum_1(void*, const uint32_t*, uint64_t);
#ifdef EBI_DISPATCH
extern "C" uint32_t ebi_cpu_v1_9_bench_sum();
#endif

namespace {
using Clock = std::chrono::steady_clock;
struct Result {
    uint64_t value{};
    uint32_t status{};
};

int64_t run(std::span<const uint32_t> input, std::span<Result> results, uint64_t expected) {
    const auto start = Clock::now();
    for (auto& out : results)
        out.status = ebi_9_bench_sum_sum_1(&out.value, input.data(), input.size());
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    for (const auto& out : results)
        if (out.status != 0 || out.value != expected)
            throw std::runtime_error("unexpected status or sum");
    if (elapsed <= 0)
        throw std::runtime_error("clock did not advance");
    return elapsed;
}

void measure(size_t length, uint64_t seed, size_t elements) {
    std::mt19937_64 random(seed);
    // Start one element past the allocation to include unaligned vector loads.
    std::vector<uint32_t> storage(length + 1);
    std::span<uint32_t> input(storage.data() + 1, length);
    uint64_t expected = 0;
    uint64_t hash = 14695981039346656037ULL;
    for (auto& x : input) {
        x = static_cast<uint32_t>(random());
        expected += x;
        hash = (hash ^ x) * 1099511628211ULL;
    }

    const size_t calls = std::clamp<size_t>(elements / length, 4, 65536);
    std::vector<Result> outputs(calls);
    // Querying the selector can prime the cache. Leave the first short call
    // and the first call at the dispatch threshold free of prior probes.
    const auto initial = run(input, std::span(outputs).first(1), expected);
    uint32_t selected = 0;
#ifdef EBI_DISPATCH
    if (length >= 64)
        selected = ebi_cpu_v1_9_bench_sum();
#endif
    run(input, std::span(outputs).first(std::min<size_t>(calls, 8)), expected);
    const auto steady = run(input, outputs, expected);
    std::cout << length << ' ' << calls << ' ' << (length == 31 || length == 64 ? initial : 0)
              << ' ' << steady << ' ' << selected << ' ' << expected << ' ' << hash << '\n';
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
