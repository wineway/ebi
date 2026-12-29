#pragma once

#include "ebi/rocq.hpp"

#include <ranges>

namespace ebi::rocq {
inline std::string atomSingleton(std::string_view label) {
    return "{atom : positive | atom = " + atomCode(label) + "}";
}

// Constructor order fixes the injections. Each leaf carries the actual
// atom identity, so equally sized domains are distinguishable in Rocq.
inline std::string sumCarrier(const std::vector<std::string>& alternatives) {
    std::string result;
    for (const auto& arm : std::views::reverse(alternatives))
        result = result.empty() ? arm : "(sum " + arm + " " + result + ")";
    return result;
}
} // namespace ebi::rocq
