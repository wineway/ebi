#pragma once

#include "ebi/arrays.hpp"

namespace ebi::aot {
inline constexpr uint64_t maxSequenceScratch = 32 * 1024;

// Original calls in a checked, single-use chain. The map's data operand
// must still be evaluated once, including when its length is zero.
struct SequenceChain {
    RuntimeNode map, filter, sum;
};

// Staging and fusion share the same checked upper bound after erasure.
std::optional<SequenceBound> nativeSequenceBound(const Ty& length, const RuntimeFunction& fn,
                                                 unsigned wordBits);
std::vector<SequenceChain> sequenceChains(const RuntimeProgram& program);
} // namespace ebi::aot
