#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>

extern "C" {
std::int32_t ebi_8_use_laws_positive_1(std::uint8_t*, std::int32_t);
std::int32_t ebi_8_use_laws_above_2(std::uint8_t*, std::int32_t, std::int32_t);
}

int main() {
    using Range = std::numeric_limits<std::int32_t>;
    constexpr std::array<std::int32_t, 5> inputs{Range::min(), -1, 0, 1, Range::max()};
    for (auto x : inputs) {
        std::uint8_t result = 2;
        if (ebi_8_use_laws_positive_1(&result, x) != 0 || result != (x > 0))
            return 1;
        for (auto threshold : inputs) {
            result = 2;
            if (ebi_8_use_laws_above_2(&result, x, threshold) != 0 || result != (x > threshold))
                return 1;
        }
    }
    std::puts("Passed 5 Option maps and 25 Result applications.");
}
