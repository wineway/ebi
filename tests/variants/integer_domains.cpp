#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <limits>

using Signed = __int128;
using Unsigned = unsigned __int128;
struct Mixed {
    Unsigned payload;
    uint8_t tag;
};
struct Option {
    uint8_t tag;
    Signed payload;
};
static_assert(sizeof(Mixed) == 32 && sizeof(Option) == 32);

extern "C" int ebi_15_integer_domains_unbounded_1(Signed*, Signed);
extern "C" int ebi_15_integer_domains_nonnegative_1(Unsigned*, Unsigned);
extern "C" int ebi_15_integer_domains_nonzero_1(Signed*, Signed);
extern "C" int ebi_15_integer_domains_reverse_open_1(Signed*, Signed);
extern "C" int ebi_15_integer_domains_open_mixed_1(Mixed*, uint8_t, Unsigned);
extern "C" int ebi_15_integer_domains_open_option_1(Option*, const Option*);
extern "C" int ebi_15_integer_domains_wide_signed_1(Signed*, Signed);
extern "C" int ebi_15_integer_domains_wide_unsigned_1(Unsigned*, Unsigned);

// Pass a real 128-bit scalar instead of relying on the FFI's treatment of
// pairs of words. Check both extremes and the holes next to zero and 2^64.
extern "C" void check_wide(int bad_argument) {
    constexpr auto smin = std::numeric_limits<Signed>::min();
    constexpr auto smax = std::numeric_limits<Signed>::max();
    constexpr auto umax = std::numeric_limits<Unsigned>::max();
    constexpr Unsigned high = Unsigned{1} << 64;
    for (Signed n : {smin, smin + 1, Signed{-2}, Signed{-1}, Signed{0}, Signed{1}, Signed{2},
                     Signed{10}, Signed{11}, Signed{12}, smax - 1, smax}) {
        Signed out = 99;
        bool valid = n <= -2 || n >= 2;
        assert(ebi_15_integer_domains_wide_signed_1(&out, n) == (valid ? 0 : bad_argument));
        assert(out == (valid ? n : 99));
        assert(ebi_15_integer_domains_unbounded_1(&out, n) == 0);
        assert(out == (n == 11 ? -1 : n));

        const int expected = n == 0 ? bad_argument : 0;
        for (auto fn : {ebi_15_integer_domains_nonzero_1, ebi_15_integer_domains_reverse_open_1}) {
            out = 99;
            assert(fn(&out, n) == expected);
            assert(out == (n == 0 ? 99 : n));
        }
        Mixed number{99, 3};
        assert(ebi_15_integer_domains_open_mixed_1(&number, 0, Unsigned(n)) == expected);
        assert(number.payload == (n == 0 ? 99 : Unsigned(n)) && number.tag == (n == 0 ? 3 : 0));
        Option some{1, n}, result{3, 99};
        assert(ebi_15_integer_domains_open_option_1(&result, &some) == expected);
        assert(result.payload == (n == 0 ? 99 : n) && result.tag == (n == 0 ? 3 : 1));
    }

    // An inactive integer field has no nonzero obligation.
    Mixed zero{99, 3};
    assert(ebi_15_integer_domains_open_mixed_1(&zero, 1, 0) == 0);
    assert(zero.tag == 1 && zero.payload == 0);
    Option none{0, 0}, result{3, 99};
    assert(ebi_15_integer_domains_open_option_1(&result, &none) == 0);
    assert(result.tag == 0 && result.payload == 0);

    for (Unsigned n : {Unsigned{0}, Unsigned{1}, Unsigned{2}, Unsigned{11}, high - 1, high,
                       Unsigned{1} << 127, umax - 1, umax}) {
        Unsigned out = 99;
        bool valid = n == 1 || n >= high;
        assert(ebi_15_integer_domains_wide_unsigned_1(&out, n) == (valid ? 0 : bad_argument));
        assert(out == (valid ? n : 99));
        assert(ebi_15_integer_domains_nonnegative_1(&out, n) == 0);
        assert(out == (n == 11 ? 22 : n));
    }
}
