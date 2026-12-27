// Valid input windows at either end of one readable page. An extra vector
// load or an unconditional header read crosses into a guard page.
#include <array>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

extern "C" unsigned ebi_9_bench_sum_sum_1(void*, const void*, uint64_t);
extern "C" unsigned ebi_9_bench_f32_dot_2(void*, const void*, uint64_t, const void*, uint64_t);
extern "C" unsigned ebi_11_bench_parse_parse_2(void*, const void*, uint64_t, uint64_t);

struct View {
    const void* data;
    uint64_t count;
};

int main() {
    const auto page = sysconf(_SC_PAGESIZE);
    if (page < 1024)
        return 1;
    auto* region = static_cast<uint8_t*>(
        mmap(nullptr, 3 * page, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    if (region == MAP_FAILED)
        return 2;
    auto* begin = region + page;
    auto* end = begin + page;
    if (mprotect(begin, page, PROT_READ | PROT_WRITE))
        return 3;
    for (size_t n = 0; n <= 129; ++n) {
        for (auto* data : {begin, end - 4 * n}) {
            std::memset(data, 0xff, 4 * n);
            uint64_t sum{};
            if (ebi_9_bench_sum_sum_1(&sum, data, n) || sum != uint64_t(n) * UINT32_MAX)
                return 4;
            const float one = 1.0f;
            for (size_t i = 0; i < n; ++i)
                std::memcpy(data + i * sizeof(one), &one, sizeof(one));
            float dot{};
            if (ebi_9_bench_f32_dot_2(&dot, data, n, data, n) || dot != float(n))
                return 5;
        }
        auto* header = end - n;
        if (n >= 2) {
            header[0] = 0;
            header[1] = uint8_t(n - 2);
        }
        View result{nullptr, 999};
        auto status = ebi_11_bench_parse_parse_2(&result, header, n, 255);
        if (n < 2) {
            if (status < 16 || result.data || result.count != 999)
                return 6;
        } else if (status || result.data != header + 2 || result.count != n - 2) {
            return 7;
        }
    }
    return munmap(region, 3 * page) ? 8 : 0;
}
