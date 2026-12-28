// Compile this host once for x86-64 and link it against every ceiling and the
// ordinary objects. Only the optional per-module queries differ at the ABI.
#include <algorithm>
#include <array>
#include <barrier>
#include <bit>
#include <cpuid.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

extern "C" {
unsigned ebi_9_bench_sum_sum_1(void*, const void*, uint64_t);
unsigned ebi_6_ledger_total_1(void*, const void*, uint64_t);
unsigned ebi_6_ledger_from_3(void*, const void*, uint64_t, uint64_t, uint64_t);
unsigned ebi_6_ledger_small_1(void*, const void*, uint64_t);
unsigned ebi_6_ledger_round_step_3(void*, float, float, float);
unsigned ebi_9_bench_f32_dot_2(void*, const void*, uint64_t, const void*, uint64_t);
__attribute__((weak)) unsigned ebi_cpu_v1_9_bench_sum();
__attribute__((weak)) unsigned ebi_cpu_v1_6_ledger();
}

namespace {
[[noreturn]] void fail(int line, const char* expr) {
    std::fprintf(stderr, "CPU dispatch check failed at line %d (%s)\n", line, expr);
    std::exit(1);
}
#define CHECK(expr) ((expr) ? void() : fail(__LINE__, #expr))

// Compute the execution ceiling independently of the Ebi query and its cache.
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

int selected(unsigned (*query)(), int expected) {
    if (expected < 0) {
        CHECK(!query);
        return -1;
    }
    CHECK(query);
    const unsigned actual = query();
    CHECK(actual == static_cast<unsigned>(expected));
    return static_cast<int>(actual);
}

void firstCalls(int sum, int ledger) {
    // No query or warm-up may initialize the cache before both races.
    std::array<std::jthread, 8> workers;
    std::barrier start(workers.size());
    for (unsigned i = 0; i < workers.size(); ++i)
        workers[i] = std::jthread([&, i] {
            std::array<uint32_t, 521> words;
            words.fill(UINT32_MAX - i);
            const uint64_t n = words.size() - i;
            const uint64_t answer = uint64_t(words[0]) * n;
            std::array<uint8_t, 257> bytes;
            bytes.fill(255 - i);
            uint64_t result{};
            start.arrive_and_wait();
            CHECK(!ebi_9_bench_sum_sum_1(&result, words.data(), n) && result == answer);
            start.arrive_and_wait();
            if (i % 2) {
                result = 0;
                CHECK(!ebi_6_ledger_total_1(&result, words.data(), n) && result == answer);
            } else {
                uint16_t small{};
                CHECK(!ebi_6_ledger_small_1(&small, bytes.data(), bytes.size()));
                CHECK(small == bytes.size() * bytes[0]);
            }
            selected(ebi_cpu_v1_9_bench_sum, sum);
            selected(ebi_cpu_v1_6_ledger, ledger);
        });
    for (auto& worker : workers)
        worker.join();
}

void windows() {
    const auto page = sysconf(_SC_PAGESIZE);
    CHECK(page >= 1024);
    auto region = static_cast<unsigned char*>(
        mmap(nullptr, 3 * page, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    CHECK(region != MAP_FAILED);
    auto begin = region + page;
    auto end = begin + page;
    CHECK(!mprotect(begin, page, PROT_READ | PROT_WRITE));
    uint32_t seed = 1789;
    for (auto p = begin; p != end; ++p) {
        seed = 1664525 * seed + 1013904223;
        *p = seed >> 24;
    }
    CHECK(!mprotect(begin, page, PROT_READ));
    for (auto call : {ebi_9_bench_sum_sum_1, ebi_6_ledger_total_1}) {
        // Touch either guard page on an underread or overread. Also exercise
        // byte and word offsets with every vector tail, including zero.
        for (size_t n = 0; n <= 193; ++n) {
            for (const auto* data : {begin, begin + 1, begin + 4, begin + 63, end - 4 * n}) {
                uint64_t expected = 0;
                for (size_t i = 0; i < n; ++i) {
                    uint32_t word;
                    std::memcpy(&word, data + 4 * i, 4);
                    expected += word;
                }
                uint64_t result = UINT64_MAX;
                CHECK(!call(&result, data, n) && result == expected);
            }
        }
        uint64_t out = 42;
        CHECK(call(nullptr, begin, 1) == 2);
        CHECK(call(&out, nullptr, 1) == 2 && out == 42);
        CHECK(call(&out, begin, uint64_t{1} << 61) == 2 && out == 42);
        CHECK(!call(&out, nullptr, 0) && out == 0);
    }
    CHECK(!munmap(region, 3 * page));
}

void checked(unsigned overflow) {
    // 257 * 255 fits u16 exactly. The next length must still distinguish
    // a checked success from overflow and leave the slot untouched on error.
    std::array<uint8_t, 258> bytes;
    bytes.fill(255);
    for (unsigned n = 0; n <= 257; ++n) {
        uint16_t out = 19;
        CHECK(!ebi_6_ledger_small_1(&out, bytes.data(), n) && out == 255 * n);
    }
    std::array<uint16_t, 5> slots{37, 19, 41, 43, 47};
    const auto before = slots;
    CHECK(ebi_6_ledger_small_1(&slots[1], bytes.data(), 258) == overflow && slots == before);
    bytes.back() = 0;
    CHECK(!ebi_6_ledger_small_1(&slots[1], bytes.data(), 258) && slots[1] == UINT16_MAX);
    slots[1] = before[1];
    CHECK(slots == before);

    const uint32_t words[] = {UINT32_MAX, 1, 2, 3};
    uint64_t out = 19;
    auto from = [&](uint64_t pos, uint64_t seed) {
        return ebi_6_ledger_from_3(&out, words, 4, pos, seed);
    };
    CHECK(from(0, UINT64_MAX) == overflow && out == 19);
    CHECK(from(1, UINT64_MAX - 5) == overflow && out == 19);
    CHECK(!from(1, 0) && out == 6);
    CHECK(!from(1, UINT64_MAX - 6) && out == UINT64_MAX);
    CHECK(!from(4, 42) && out == 42);
}

void floatingPoint() {
    // The separate product rounds to one. A fused computation is nonzero.
    float result = 42;
    CHECK(!ebi_6_ledger_round_step_3(&result, 1 + 0x1p-23f, 1 - 0x1p-23f, -1));
    CHECK(std::bit_cast<uint32_t>(result) == 0);
    auto dot = ebi_9_bench_f32_dot_2;
    const float shared[] = {1, 2, 3, 4, 5};
    CHECK(!dot(&result, shared, 4, shared + 1, 4) && result == 40);
    CHECK(!dot(&result, shared, 5, shared, 5) && result == 55);
    const float terms[] = {0x1p24f, 1, -0x1p24f};
    const float ones[] = {1, 1, 1};
    CHECK(!dot(&result, terms, 3, ones, 3) && std::bit_cast<uint32_t>(result) == 0);
    const float infinity = std::numeric_limits<float>::infinity();
    const float biggest = std::numeric_limits<float>::max();
    result = 42;
    CHECK(dot(&result, terms, 3, &infinity, 1) == 5 && result == 42);
    CHECK(dot(&result, terms, 1, &infinity, 1) == 6 && result == 42);
    CHECK(dot(&result, terms, 1, &biggest, 1) == 1 && result == 42);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 4);
    const int cpu = available();
    const int sum = std::min(cpu, std::atoi(argv[1]));
    const int ledger = std::min(cpu, std::atoi(argv[2]));
    firstCalls(sum, ledger);
    windows();
    checked(std::atoi(argv[3]));
    floatingPoint();
    std::printf("available=%d bench_sum=%d ledger=%d\n", cpu, selected(ebi_cpu_v1_9_bench_sum, sum),
                selected(ebi_cpu_v1_6_ledger, ledger));
}
