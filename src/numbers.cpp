#include "ebi/numbers.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>

namespace ebi {
namespace {
using Bound = std::optional<mpz_class>;

Bound negate(const Bound& x) {
    if (!x)
        return {};
    return -*x;
}

Bound add(const Bound& x, const Bound& y) {
    if (!x || !y)
        return {};
    return *x + *y;
}

// Unbounded endpoints stay symbolic. No arithmetic here uses the destination
// type's machine width or the host's signed integer range.
struct Interval {
    Bound lo, hi;

    bool positive() const { return !hi || *hi > 0; }
    bool negative() const { return !lo || *lo < 0; }
    bool zero() const { return (!lo || *lo <= 0) && (!hi || *hi >= 0); }
    Interval negated() const { return {negate(hi), negate(lo)}; }
    Ty type() const { return range(lo, hi); }
};

Interval bounds(const Ty& input) {
    auto t = base(input);
    if (t->kind == K::Difference)
        return bounds(t->args[0]);
    if (t->kind != K::Union)
        return {lower(t), upper(t)};
    auto result = bounds(t->args.front());
    for (size_t i = 1; i < t->args.size(); ++i) {
        auto b = bounds(t->args[i]);
        if (!b.lo || (result.lo && *b.lo < *result.lo))
            result.lo = b.lo;
        if (!b.hi || (result.hi && *b.hi > *result.hi))
            result.hi = b.hi;
    }
    return result;
}

Ty multiply(const Interval& a, const Interval& b) {
    Bound lo, hi;
    if (a.zero() || b.zero())
        lo = hi = 0;
    for (const auto& x : {a.lo, a.hi})
        for (const auto& y : {b.lo, b.hi}) {
            if (!x || !y)
                continue;
            mpz_class product = *x * *y;
            if (!lo || product < *lo)
                lo = product;
            if (!hi || product > *hi)
                hi = product;
        }
    if ((!a.lo && b.positive()) || (!a.hi && b.negative()) || (!b.lo && a.positive()) ||
        (!b.hi && a.negative()))
        lo.reset();
    if ((!a.lo && b.negative()) || (!a.hi && b.positive()) || (!b.lo && a.negative()) ||
        (!b.hi && a.positive()))
        hi.reset();
    return range(lo, hi);
}

// Split around zero and flip both signs on the negative divisor branch.
// GMP integer division, like Erlang div, truncates towards zero.
Ty positiveDivision(const Interval& a, const Interval& b) {
    const mpz_class minimum = b.lo && *b.lo > 0 ? *b.lo : mpz_class(1);
    auto endpoint = [&](const Bound& x, bool low) -> Bound {
        if (!x)
            return {};
        if (low ? *x < 0 : *x > 0)
            return *x / minimum;
        if (!b.hi)
            return 0;
        return *x / *b.hi;
    };
    return range(endpoint(a.lo, true), endpoint(a.hi, false));
}

Ty remainder(const Interval& a, const Interval& b) {
    if (!b.positive() && !b.negative())
        return ty(K::Bottom);
    if (a.lo && b.lo && a.lo == a.hi && b.lo == b.hi)
        return integer(*a.lo % *b.lo);
    if (!b.lo || !b.hi)
        return range(a.negative() ? a.lo : Bound(0), a.positive() ? a.hi : Bound(0));
    mpz_class magnitude = std::max(abs(*b.lo), abs(*b.hi));
    if (a.lo && a.hi && b.lo == b.hi && *a.lo / *b.lo == *a.hi / *b.lo)
        return range(*a.lo % *b.lo, *a.hi % *b.lo);
    Interval result{1 - magnitude, magnitude - 1};
    if (a.lo && *a.lo > *result.lo)
        result.lo = a.negative() ? *a.lo : mpz_class(0);
    if (a.hi && *a.hi < *result.hi)
        result.hi = a.positive() ? *a.hi : mpz_class(0);
    return result.type();
}

Ty bitwise(std::string_view op, const Interval& a, const Interval& b) {
    if ((op == "bsl" || op == "bsr") && b.lo && b.lo == b.hi && abs(*b.lo) <= 4096) {
        const long count = (op == "bsl" ? 1 : -1) * b.lo->get_si();
        auto shift = [&](Bound x) {
            if (x) {
                if (count >= 0)
                    *x <<= count;
                else
                    *x >>= -count;
            }
            return x;
        };
        return range(shift(a.lo), shift(a.hi));
    }
    if (a.lo && b.lo && a.lo == a.hi && b.lo == b.hi) {
        if (op == "band")
            return integer(*a.lo & *b.lo);
        if (op == "bor")
            return integer(*a.lo | *b.lo);
        if (op == "bxor")
            return integer(*a.lo ^ *b.lo);
    }
    if (op == "band" && (!a.negative() || !b.negative())) {
        Bound hi;
        if (!a.negative())
            hi = a.hi;
        if (!b.negative() && b.hi && (!hi || *hi > *b.hi))
            hi = b.hi;
        return range(0, hi);
    }
    if ((op == "bor" || op == "bxor") && !a.negative() && !b.negative()) {
        if (!a.hi || !b.hi)
            return natural();
        const auto& high = std::max(*a.hi, *b.hi);
        const auto bits = mpz_sizeinbase(high.get_mpz_t(), 2);
        return range(0, (mpz_class(1) << bits) - 1);
    }
    return range({}, {});
}
} // namespace

Ty integerResult(std::string_view op, const Ty& lhs, const Ty& rhs) {
    if (lhs->kind == K::Bottom || (rhs && rhs->kind == K::Bottom))
        return ty(K::Bottom);
    auto a = bounds(lhs);
    if (!rhs) {
        if (op == "-")
            return a.negated().type();
        if (op == "bnot")
            return range(add(negate(a.hi), -1), add(negate(a.lo), -1));
        if (op == "abs") {
            if (!a.negative())
                return lhs;
            if (!a.positive())
                return a.negated().type();
            if (!a.lo || !a.hi)
                return natural();
            return range(0, std::max(mpz_class(-*a.lo), *a.hi));
        }
        return lhs;
    }
    auto b = bounds(rhs);
    if (op == "+")
        return range(add(a.lo, b.lo), add(a.hi, b.hi));
    if (op == "-")
        return range(add(a.lo, negate(b.hi)), add(a.hi, negate(b.lo)));
    if (op == "*")
        return multiply(a, b);
    if (op == "div") {
        Types results;
        if (b.positive())
            results.push_back(positiveDivision(a, b));
        if (b.negative())
            results.push_back(positiveDivision(a.negated(), b.negated()));
        return unionOf(results);
    }
    if (op == "rem")
        return remainder(a, b);
    if (op == "min" || op == "max") {
        // min has a known upper bound if either input does; max is dual.
        if (op == "max") {
            a = a.negated();
            b = b.negated();
        }
        Interval result;
        if (a.lo && b.lo)
            result.lo = std::min(*a.lo, *b.lo);
        if (a.hi && b.hi)
            result.hi = std::min(*a.hi, *b.hi);
        else
            result.hi = a.hi ? a.hi : b.hi;
        return op == "min" ? result.type() : result.negated().type();
    }
    return bitwise(op, a, b);
}

Ty floatLiteral(std::string& text, const Loc& loc, const Ty& hint) {
    if (!hint || hint->kind != K::Float || hint->module != "ebi")
        return ty(K::Float);
    if (hint->name == "f32") {
        // Round the decimal spelling directly, never through binary64. Native code
        // and the equality model both consume the resulting exact value.
        const auto rounded = std::strtof(text.c_str(), nullptr);
        if (!std::isfinite(rounded))
            fail(loc, "E_NUMERIC_RANGE: non-finite f32 literal");
        char buf[32];
        const auto [end, error] = std::to_chars(buf, buf + sizeof(buf), double(rounded));
        if (error != std::errc{})
            fail(loc, "cannot encode f32 literal");
        text.assign(buf, end);
    }
    return hint;
}

bool machineName(std::string_view name) {
    static constexpr std::array formats{"i8",  "i16", "i32", "i64",  "i128",  "isize", "u8",
                                        "u16", "u32", "u64", "u128", "usize", "f32",   "f64"};
    return std::ranges::contains(formats, name);
}

bool machineFloat(const Ty& t) {
    return t && ((t->kind == K::Float && t->module == "ebi") ||
                 (t->kind == K::Union && std::ranges::any_of(t->args, machineFloat)));
}
} // namespace ebi
