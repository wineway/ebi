#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string_view>

extern "C" {
std::int32_t ebi_7_collect_larger_2(std::int32_t*, std::int32_t, std::int32_t);
std::int32_t ebi_7_collect_first_error_0(std::int32_t*);
}

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    std::string_view id = argv[1];
    std::int32_t expected{}, actual{};
    auto end = id.data() + id.size();
    auto parsed = std::from_chars(id.data(), end, expected);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        return 2;
    if (ebi_7_collect_first_error_0(&actual) != 0 || actual != expected)
        return 1;

    using Range = std::numeric_limits<std::int32_t>;
    constexpr std::array<std::int32_t, 5> inputs{Range::min(), -9, 0, 4, Range::max()};
    for (auto x : inputs)
        for (auto y : inputs)
            if (ebi_7_collect_larger_2(&actual, x, y) != 0 || actual != std::max(x, y))
                return 1;
    std::puts("Passed 25 comparisons and the first-error check.");
}
