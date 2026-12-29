// Check inferred integer intervals independently of parsing and LLVM code generation.
#include "ebi/numbers.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace ebi;

struct Sample {
    Ty type;
    int first;
    int last;
};

void exact(const Ty& actual, const Ty& expected) {
    if (!subtype(actual, expected) || !subtype(expected, actual))
        throw std::runtime_error("expected " + show(expected) + ", inferred " + show(actual));
}

void extremes() {
    for (const auto& domain : {range({}, {}), natural(), range({}, -1)}) {
        if (contains(domain, K::Value) || dependent(domain))
            throw std::runtime_error("free index in closed integer domain " + show(domain));
    }
    for (int width : {8, 16, 32, 64, 128}) {
        mpz_class limit = mpz_class(1) << (width - 1);
        auto signedValues = range(-limit, limit - 1);
        auto unsignedValues = range(0, limit * 2 - 1);
        exact(integerResult("-", signedValues), range(1 - limit, limit));
        exact(integerResult("div", signedValues, integer(-1)), range(1 - limit, limit));
        exact(integerResult("rem", signedValues, integer(-1)), integer(0));
        exact(integerResult("div", integer(-limit), integer(-1)), integer(limit));
        exact(integerResult("div", unsignedValues, integer(-1)), range(1 - 2 * limit, 0));
        exact(integerResult("rem", unsignedValues, integer(-limit)), range(0, limit - 1));
        exact(integerResult("abs", signedValues), range(0, limit));
        exact(integerResult("+", unsignedValues, unsignedValues), range(0, limit * 4 - 2));
        exact(integerResult("-", unsignedValues, unsignedValues),
              range(1 - limit * 2, limit * 2 - 1));
        exact(integerResult("*", unsignedValues, range({}, {})), range({}, {}));
        exact(integerResult("*", range({}, {}), integer(0)), integer(0));
        exact(integerResult("bsr", signedValues, integer(width)), range(-1, 0));
        exact(integerResult("bsl", signedValues, integer(-width)), range(-1, 0));
    }
    exact(
        integerResult("*", range(0, (mpz_class(1) << 64) - 1), range(0, (mpz_class(1) << 32) - 1)),
        range(0, mpz_class("79228162495817593515539431425")));
    // Known results independent of host widths and the native storage limit.
    const mpz_class divisor = (mpz_class(1) << 1023) + 1;
    const mpz_class quotient = (mpz_class(1) << 1024) - 1;
    const mpz_class dividend = divisor * quotient + 23;
    for (int x : {-1, 1}) {
        for (int y : {-1, 1}) {
            auto a = integer(x * dividend), b = integer(y * divisor);
            exact(integerResult("div", a, b), integer(x * y * quotient));
            exact(integerResult("rem", a, b), integer(x * 23));
            exact(integerResult("div", b, a), integer(0));
            exact(integerResult("rem", b, a), b);
        }
    }
    exact(integerResult("div", range(-10, 10), integer(0)), ty(K::Bottom));
    exact(integerResult("rem", range({}, {}), integer(0)), ty(K::Bottom));
    exact(integerResult("div", range(1, 7), range(0, {})), range(0, 7));
    exact(integerResult("rem", range(-7, -5), integer(-4)), range(-3, -1));
    exact(integerResult("min", range(0, {}), integer(255)), range(0, 255));
}

size_t memberships() {
    // All finite intervals whose endpoints are in [-4,4]. Also sample beyond
    // the endpoints of the half-bounded and fully unbounded intervals.
    std::vector<Sample> samples;
    for (int lo = -4; lo <= 4; ++lo) {
        for (int hi = lo; hi <= 4; ++hi)
            samples.push_back({range(lo, hi), lo, hi});
        samples.push_back({range(lo, {}), lo, 6});
        samples.push_back({range({}, lo), -6, lo});
    }
    samples.push_back({range({}, {}), -6, 6});

    size_t count = 0;
    auto test = [&](std::string_view op, auto eval) {
        for (const auto& a : samples) {
            for (const auto& b : samples) {
                const auto inferred = integerResult(op, a.type, b.type);
                for (int x = a.first; x <= a.last; ++x) {
                    for (int y = b.first; y <= b.last; ++y) {
                        if (y == 0 && (op == "div" || op == "rem"))
                            continue; // Only check values on normal return.
                        const int value = eval(x, y);
                        if (!subtype(integer(value), inferred)) {
                            std::cerr << show(a.type) << " " << op << " " << show(b.type)
                                      << " inferred " << show(inferred) << ", missing " << x << " "
                                      << op << " " << y << " = " << value << '\n';
                            throw std::runtime_error("unsound integer range");
                        }
                        ++count;
                    }
                }
            }
        }
    };
    test("+", [](int x, int y) { return x + y; });
    test("-", [](int x, int y) { return x - y; });
    test("*", [](int x, int y) { return x * y; });
    test("div", [](int x, int y) { return x / y; });
    test("rem", [](int x, int y) { return x % y; });
    test("band", [](int x, int y) { return x & y; });
    test("bor", [](int x, int y) { return x | y; });
    test("bxor", [](int x, int y) { return x ^ y; });
    test("min", [](int x, int y) { return std::min(x, y); });
    test("max", [](int x, int y) { return std::max(x, y); });
    return count;
}
} // namespace

int main() try {
    extremes();
    const auto checked = memberships();
    std::cout << "checked " << checked << " integer range members\n";
    return checked == 902272 ? EXIT_SUCCESS : EXIT_FAILURE;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return EXIT_FAILURE;
}
