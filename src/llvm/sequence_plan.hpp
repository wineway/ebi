#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi::aot {
// Original calls in a checked, single-use chain. The map's data operand
// must still be evaluated once, including when its length is zero.
struct SequenceChain {
    RuntimeNode map, filter, sum;
};

std::vector<SequenceChain> sequenceChains(const RuntimeProgram& program);
} // namespace ebi::aot
