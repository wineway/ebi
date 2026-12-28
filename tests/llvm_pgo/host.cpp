#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>

extern "C" {
int32_t ebi_6_orders_quote_2(uint64_t*, uint16_t, uint16_t);
int32_t ebi_6_tariff_charge_2(uint32_t*, uint16_t, uint16_t);
int32_t ebi_6_tariff_rebate_2(uint32_t*, uint16_t, uint16_t);
}

namespace {
template <typename T>
void check(int32_t (*fn)(T*, uint16_t, uint16_t), uint16_t units, uint16_t divisor,
           int32_t expectedStatus, uint32_t expectedValue) {
    constexpr T sentinel = ~T{0};
    T out = sentinel;
    auto status = fn(&out, units, divisor);
    if (status != expectedStatus || out != (expectedStatus ? sentinel : expectedValue)) {
        std::fprintf(stderr, "units %u divisor %u returned status %d and value %llu\n",
                     unsigned(units), unsigned(divisor), status,
                     static_cast<unsigned long long>(out));
        std::exit(1);
    }
}

void exercise(uint16_t units, uint16_t divisor, bool training) {
    bool hot = units < 512;
    bool failed = !hot && !divisor;
    uint32_t price = hot ? units * 7 + 31 : failed ? 0 : (units * 13 + 101) / divisor;
    check(ebi_6_orders_quote_2, units, divisor, failed, price + 11);
    check(ebi_6_tariff_charge_2, units, divisor, failed, price);
    if (!training)
        check(ebi_6_tariff_rebate_2, units, divisor, !divisor,
              divisor ? (units * 5 + 1) / divisor : 0);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    std::string_view mode(argv[1]);
    auto start = std::chrono::steady_clock::now();
    if (mode == "train") {
        // One cold input in 256. Every operation succeeds.
        for (unsigned i = 0; i < 8192; ++i)
            exercise(i % 256 ? i % 512 : 1024, 3, true);
    } else if (mode == "evaluate") {
        // A null output takes priority over a division that would also fail.
        if (ebi_6_orders_quote_2(nullptr, 512, 0) != 2 ||
            ebi_6_tariff_charge_2(nullptr, 512, 0) != 2 ||
            ebi_6_tariff_rebate_2(nullptr, 512, 0) != 2)
            return 1;
        // Visit every u16 value once with even divisors, so no training pair
        // is reused. Exercise both sides of the guard with a zero divisor.
        for (unsigned i = 0; i < 65536; ++i)
            exercise(i, i == 511 || i == 512 ? 0 : 2 * (i % 17), false);
    } else {
        return 2;
    }
    auto elapsed = std::chrono::steady_clock::now() - start;
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    std::printf("%lld\n", static_cast<long long>(ns));
}
