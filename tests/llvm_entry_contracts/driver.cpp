// A separately compiled host owns the dynamic adapter and all result slots.
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <span>
#include <string_view>

struct Order {
    uint64_t id, price;
    uint32_t quantity;
    uint16_t flags;
    uint8_t side;
};
static_assert(sizeof(Order) == 24 && alignof(Order) == 8);
static_assert(offsetof(Order, id) == 0 && offsetof(Order, price) == 8 &&
              offsetof(Order, quantity) == 16 && offsetof(Order, flags) == 20 &&
              offsetof(Order, side) == 22);

struct Quote {
    uint16_t units;
    uint32_t value;
    float ratio;
    uint8_t flag;
};
static_assert(sizeof(Quote) == 16 && alignof(Quote) == 4);
static_assert(offsetof(Quote, units) == 0 && offsetof(Quote, value) == 4 &&
              offsetof(Quote, ratio) == 8 && offsetof(Quote, flag) == 12);

extern "C" {
unsigned ebi_5_order_value_1(__uint128_t*, const Order*);
unsigned ebi_7_entries_price_1(uint64_t*, const Quote*);
unsigned ebi_7_entries_choose_3(int64_t*, uint8_t, int32_t, uint16_t);
unsigned ebi_7_entries_scale_2(float*, float, float);
unsigned ebi_7_entries_smaller_2(uint8_t*, double, double);
unsigned ebi_7_entries_flip_1(uint8_t*, uint8_t);
unsigned ebi_7_entries_ordinary_1(uint64_t*, uint64_t);
}

namespace {
[[noreturn]] void fail(int line, const char* expr) {
    std::fprintf(stderr, "Entry contract check failed at line %d (%s)\n", line, expr);
    std::exit(1);
}
#define CHECK(expr) ((expr) ? void() : fail(__LINE__, #expr))

constexpr unsigned badarith = 1, badarg = 2, nonfinite = 6;
constexpr unsigned widths[] = {64, 64, 32, 16, 8};

// Keep one signed bit beyond every field until all five ranges are checked.
bool wrapped(__uint128_t& out, std::string_view tag, std::span<const __int128_t> args) {
    if (tag != "order" || args.size() != std::size(widths))
        return false;
    for (size_t i = 0; i < args.size(); ++i)
        if (args[i] < 0 || args[i] >= (__int128_t{1} << widths[i]))
            return false;
    const Order row{uint64_t(args[0]), uint64_t(args[1]), uint32_t(args[2]), uint16_t(args[3]),
                    uint8_t(args[4])};
    return !ebi_5_order_value_1(&out, &row);
}

void orders() {
    __uint128_t out = 37;
    const std::array<__int128_t, 5> fields{7, 125, 4, 0, 1};
    CHECK(!wrapped(out, "other", fields));
    CHECK(!wrapped(out, "order", std::span(fields).first(4)));
    CHECK(!wrapped(out, "order", std::array<__int128_t, 6>{}));
    CHECK(out == 37);
    for (size_t i = 0; i < fields.size(); ++i) {
        auto invalid = fields;
        invalid[i] = -1;
        CHECK(!wrapped(out, "order", invalid) && out == 37);
        invalid[i] = __int128_t{1} << widths[i];
        CHECK(!wrapped(out, "order", invalid) && out == 37);
    }
    CHECK(wrapped(out, "order", fields) && out == 500);
    CHECK(wrapped(out, "order", std::array<__int128_t, 5>{}) && !out);
    const std::array<__int128_t, 5> top{UINT64_MAX, UINT64_MAX, UINT32_MAX, UINT16_MAX, UINT8_MAX};
    const auto product = __uint128_t{UINT64_MAX} * UINT32_MAX;
    CHECK(wrapped(out, "order", top) && out == product);
    const Order fixed{7, UINT64_MAX, UINT32_MAX, 2, 1};
    out = 37;
    CHECK(ebi_5_order_value_1(nullptr, &fixed) == badarg);
    CHECK(ebi_5_order_value_1(&out, nullptr) == badarg && out == 37);
    CHECK(!ebi_5_order_value_1(&out, &fixed) && out == product);

    Quote quote{UINT16_MAX, UINT32_MAX, 0.5f, 1};
    uint64_t result{};
    CHECK(!ebi_7_entries_price_1(&result, &quote) && result == uint64_t{UINT16_MAX} * UINT32_MAX);
    result = 11;
    for (uint8_t invalid : {0, 2, 255}) {
        quote.flag = invalid;
        CHECK(ebi_7_entries_price_1(&result, &quote) == badarg && result == 11);
    }
    quote.flag = 1;
    quote.ratio = std::numeric_limits<float>::infinity();
    CHECK(ebi_7_entries_price_1(&result, &quote) == nonfinite && result == 11);
}

void scalars() {
    int64_t integer{};
    for (int32_t a : {INT32_MIN, -1, 0, INT32_MAX}) {
        CHECK(!ebi_7_entries_choose_3(&integer, 1, a, UINT16_MAX));
        CHECK(integer == int64_t{a} + UINT16_MAX);
        CHECK(!ebi_7_entries_choose_3(&integer, 0, a, UINT16_MAX));
        CHECK(integer == int64_t{a} - UINT16_MAX);
    }
    integer = -37;
    CHECK(ebi_7_entries_choose_3(&integer, 2, 1, 2) == badarg && integer == -37);
    uint8_t truth = 7;
    CHECK(ebi_7_entries_flip_1(&truth, 255) == badarg && truth == 7);
    CHECK(!ebi_7_entries_flip_1(&truth, 1) && truth == 0);
    CHECK(!ebi_7_entries_flip_1(&truth, 0) && truth == 1);
    CHECK(!ebi_7_entries_smaller_2(&truth, -1.0, 0.0) && truth == 1);
    CHECK(!ebi_7_entries_smaller_2(&truth, 1.0, 1.0) && truth == 0);
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    CHECK(ebi_7_entries_smaller_2(&truth, nan, 1.0) == nonfinite && truth == 0);
    float value = 4;
    using Float = std::numeric_limits<float>;
    CHECK(ebi_7_entries_scale_2(&value, Float::max(), 2) == badarith && value == 4);
    CHECK(ebi_7_entries_scale_2(&value, 1, Float::infinity()) == nonfinite && value == 4);
    CHECK(!ebi_7_entries_scale_2(&value, -0.f, 1) && std::bit_cast<uint32_t>(value) == 0x80000000);
    CHECK(!ebi_7_entries_scale_2(&value, 1.25f, 4) && value == 5);
    uint64_t ordinary{};
    CHECK(!ebi_7_entries_ordinary_1(&ordinary, UINT64_MAX) && ordinary == UINT64_MAX);
}
} // namespace

int main() {
    orders();
    scalars();
}
