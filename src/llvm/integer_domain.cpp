#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {
namespace {
using Interval = std::pair<mpz_class, mpz_class>;

Interval limits(unsigned width, bool sign) {
    mpz_class limit = mpz_class(1) << (width - sign);
    return {sign ? -limit : mpz_class(0), limit - 1};
}
} // namespace

IntegerStorage integerStorage(const Ty& type, const Loc& loc) {
    if (!integerDomain(type))
        fail(loc, "E_LLVM_RANGE: expected an integer domain, got " + show(type));

    // Splitting integer() around a literal must not give its positive
    // remainder an unsigned upper limit. Choose limits once for the whole
    // domain, and only if we encounter an open endpoint.
    std::optional<Interval> limits128;
    auto interval = [&](const Ty& part) -> Interval {
        auto low = lower(part), high = upper(part);
        if (low && high)
            return {std::move(*low), std::move(*high)};
        if (!limits128)
            limits128 = limits(128, !subtype(type, natural()));
        const auto& [min, max] = *limits128;
        if ((low && (*low < min || *low > max)) || (high && (*high < min || *high > max)))
            fail(loc, "E_LLVM_RANGE: dynamic bound exceeds integer ABI for " + show(part));
        return {low.value_or(min), high.value_or(max)};
    };

    std::vector<Interval> ranges;
    std::optional<Interval> carrier;
    auto add = [&](this auto&& self, const Ty& arm) -> void {
        if (arm->kind == K::Union) {
            for (const auto& part : arm->args)
                self(part);
            return;
        }
        const auto& bounds = ranges.emplace_back(interval(arm));
        auto format = numericFormat(arm);
        auto [lo, hi] = format ? interval(format) : bounds;
        if (bounds.first < lo || bounds.second > hi || bounds.first > bounds.second)
            fail(loc, "E_LLVM_RANGE: invalid integer refinement " + show(arm));
        if (!carrier)
            carrier.emplace(lo, hi);
        else {
            carrier->first = std::min(carrier->first, lo);
            carrier->second = std::max(carrier->second, hi);
        }
    };
    add(type);

    // Sort and coalesce adjacent ranges only. The checked type still keeps
    // its original arms, numeric formats and specialization identity.
    std::ranges::sort(ranges);
    Types members;
    auto [lo, hi] = ranges.front();
    for (size_t i = 1; i < ranges.size(); ++i) {
        if (ranges[i].first > hi + 1) {
            members.push_back(range(lo, hi));
            lo = ranges[i].first;
        }
        hi = std::max(hi, ranges[i].second);
    }
    members.push_back(range(lo, hi));
    auto values = members.size() == 1 ? members.front() : ty(K::Union, {}, std::move(members));
    bool sign = carrier->first < 0;
    for (unsigned width : {8, 16, 32, 64, 128}) {
        auto [min, max] = limits(width, sign);
        if (carrier->first >= min && carrier->second <= max)
            return {width, sign, std::move(values)};
    }
    fail(loc, "E_LLVM_RANGE: no bounded integer ABI for " + show(type));
}

// Structural equality omits the original format of a refined interval.
// A tail transfer or a relay reuses actual storage, including nested fields.
bool sameNativeType(const Ty& left, const Ty& right) {
    if (left == right)
        return true;
    if (!sameTypeHead(left, right) || !equal(numericFormat(left), numericFormat(right)))
        return false;
    return std::ranges::equal(left->args, right->args, sameNativeType);
}

V* Emitter::fits(const Value& value, const Ty& type, const Loc& loc) {
    if (value.kind != Value::Int || !integerDomain(type))
        reject(loc, "requires integer conversion to " + show(type));
    // Entry validation and explicit checked conversions inspect the actual
    // operand even if the target type occurs on the surrounding expression.
    return fitsStorage(value, integerStorage(type, loc), {});
}

V* Emitter::fitsStorage(const Value& value, const IntegerStorage& storage, const Ty& facts) {
    auto [min, max] = limits(value.width(), value.negative);
    auto possible = range(min, max);
    if (facts)
        possible = meet(possible, facts);
    if (subtype(possible, storage.members))
        return b.getTrue();

    // Compare before any truncation. One extra bit accommodates both a
    // negative lower bound and the high bit of an unsigned operand.
    const auto width = std::max(value.width(), storage.width) + 1;
    auto* n = extend(value, width);
    auto bound = [&](const mpz_class& x) {
        return b.getInt(llvm::APInt(width, x.get_str(), 10));
    };
    auto member = [&](const Ty& part) -> V* {
        auto lo = *lower(part), hi = *upper(part);
        if (lo == hi)
            return b.CreateICmpEQ(n, bound(lo));
        if (lo <= min)
            return hi >= max ? b.getTrue() : b.CreateICmpSLE(n, bound(hi));
        auto* valid = b.CreateICmpSGE(n, bound(lo));
        return hi >= max ? valid : b.CreateAnd(valid, b.CreateICmpSLE(n, bound(hi)));
    };
    if (simpleInt(storage.members))
        return member(storage.members);
    V* valid = nullptr;
    for (const auto& part : storage.members->args) {
        auto* next = member(part);
        valid = valid ? b.CreateOr(valid, next) : next;
    }
    return valid;
}
} // namespace ebi::aot
