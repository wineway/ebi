#pragma once

#include "ebi/slice_loans.hpp"

#include <algorithm>

namespace ebi::initialization {
using Bound = SliceBound;

struct Extent {
    Bound lo, hi;
    // Non-zero only for a particular evaluated, possibly unknown value.
    // Aliases retain this number, independently evaluated expressions do not.
    size_t symbol{};
    static Extent known(const Bound& n) { return {n, n}; }
    Bound exact() const { return lo == hi ? lo : Bound{}; }
    bool identified() const { return symbol || exact().has_value(); }
    bool same(const Extent& b) const {
        return (symbol && symbol == b.symbol) || (exact() && exact() == b.exact());
    }
    bool operator==(const Extent&) const = default;
};

// max(source,destination) preserves the copy operation's bounds priority.
enum class Bounds { In, Unknown, Out };

struct RangeTest {
    Extent capacity, start, count;
    Bounds outcome;
    bool operator==(const RangeTest&) const = default;
    bool matches(const Extent& cap, const Extent& at, const Extent& n) const {
        return capacity.same(cap) && start.same(at) && count.same(n);
    }
};
using Checks = std::vector<RangeTest>;

inline Bounds bounds(const Extent& capacity, const Extent& start, const Extent& count) {
    if ((start.hi && *start.hi < 0) || (count.hi && *count.hi < 0))
        return Bounds::Out;
    if (capacity.hi && start.lo.value_or(0) + count.lo.value_or(0) > *capacity.hi)
        return Bounds::Out;
    if (capacity.lo && start.lo && *start.lo >= 0 && count.lo && *count.lo >= 0 && start.hi &&
        count.hi && *start.hi + *count.hi <= *capacity.lo)
        return Bounds::In;
    return Bounds::Unknown;
}

// Keep the original operands of each committed write. A guard after a
// write may determine its start, length or the allocation's capacity.
struct Buffer {
    Extent capacity;
    Loc origin;
    bool raw;
    std::vector<std::pair<Extent, Extent>> writes;

    bool operator==(const Buffer&) const = default;
    void write(const Extent& start, const Extent& count) {
        if (raw && count.hi != 0)
            writes.emplace_back(start, count);
    }
};

// Each path has its own facts about one allocation. Coalesced half-open
// intervals keep the space proportional to the number of writes, even for
// sizes which would not fit in a host address space.
class Coverage {
    using Gaps = std::map<mpz_class, mpz_class>;
    struct Possible {
        mpz_class begin, end, maximum;
        size_t symbol{};
    };
    Extent capacity;
    Loc origin;
    Gaps gaps;
    std::vector<Possible> possible;

    static void cover(Gaps& ranges, const mpz_class& start, const mpz_class& end) {
        if (end <= start)
            return;
        auto it = ranges.lower_bound(start);
        if (it != ranges.begin() && std::prev(it)->second > start)
            --it;
        while (it != ranges.end() && it->first < end) {
            const auto [a, b] = *it;
            it = ranges.erase(it);
            if (a < start)
                ranges.emplace(a, start);
            if (b > end) {
                ranges.emplace(end, b);
                break;
            }
        }
    }

    // Measure missing bytes in the observation, limiting each uncertain
    // write both to its address envelope and to the amount it can supply.
    // Never reach a conclusion by assuming two writes were disjoint.
    void check(const Loc& site, const std::string& operation, const mpz_class& begin,
               const mpz_class& end, const mpz_class& need) const {
        if (need <= 0 || end <= begin || gaps.empty())
            return;
        Gaps missing;
        mpz_class deficit = need - (end - begin);
        auto it = gaps.lower_bound(begin);
        if (it != gaps.begin() && std::prev(it)->second > begin)
            --it;
        for (; it != gaps.end() && it->first < end; ++it) {
            auto a = std::max(begin, it->first);
            auto b = std::min(end, it->second);
            missing.emplace(a, b);
            deficit += b - a;
        }
        if (missing.empty())
            return;
        for (auto& write : possible) {
            mpz_class overlap = std::min(end, write.end) - std::max(begin, write.begin);
            if (overlap > 0) {
                deficit -= std::min(overlap, write.maximum);
                cover(missing, write.begin, write.end);
            }
        }
        if (need == end - begin && !missing.empty()) {
            auto& [a, b] = *missing.begin();
            fail(site, "E_UNINITIALIZED: " + operation + " may expose unwritten bytes [" +
                           a.get_str() + ", " + b.get_str() + ")\n" + origin.str() +
                           ": buffer allocated here");
        }
        if (deficit > 0)
            fail(site, "E_UNINITIALIZED: " + operation + " is short of at least " +
                           deficit.get_str() + " initialized byte(s) in [" + begin.get_str() +
                           ", " + end.get_str() + ")\n" + origin.str() + ": buffer allocated here");
    }

public:
    Coverage(const Extent& size, const Loc& site, bool raw) : capacity(size), origin(site) {
        if (raw && size.lo && *size.lo > 0)
            gaps.emplace(0, *size.lo);
    }

    // Called only on successful edges. An uncertain write may account
    // for bytes in this range, but it is not a proof of readability.
    void write(const Extent& start, const Extent& count) {
        if (gaps.empty() || count.hi == 0)
            return;
        auto a = start.lo.value_or(0);
        auto b = gaps.rbegin()->second;
        if (start.hi && count.hi)
            b = std::min(b, mpz_class(*start.hi + *count.hi));
        if (b <= a)
            return;
        if (start.exact() && count.exact()) {
            cover(gaps, a, b);
            return;
        }
        auto maximum = count.hi.value_or(b - a);
        if (start.symbol)
            for (auto& write : possible)
                if (write.symbol == start.symbol) {
                    // Writing the same dynamic offset more than once can
                    // only cover the length of the longest such write.
                    write.begin = std::min(a, write.begin);
                    write.end = std::max(b, write.end);
                    write.maximum = std::max(maximum, write.maximum);
                    return;
                }
        possible.push_back({a, b, maximum, start.symbol});
    }

    void observe(const Loc& site, const std::string& operation, const Extent& start,
                 const Extent& count) const {
        if (!start.lo || !count.lo || !start.hi || *count.lo <= 0 ||
            bounds(capacity, start, count) == Bounds::Out)
            return;
        // The common prefix is visible on every successful observation.
        mpz_class end = *start.lo + *count.lo;
        if (*start.hi < end)
            check(site, operation, *start.hi, end, end - *start.hi);
        if (start.lo != start.hi && bounds(capacity, start, count) == Bounds::In)
            check(site, operation, *start.lo, *start.hi + *count.lo, *count.lo);
    }

    void entire(const Loc& site, const std::string& operation) const {
        if (!gaps.empty())
            check(site, operation, 0, gaps.rbegin()->second, gaps.rbegin()->second);
    }
};

} // namespace ebi::initialization
