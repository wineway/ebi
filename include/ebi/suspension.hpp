#pragma once

#include "ebi/runtime_ir.hpp"
#include <cstdint>

namespace ebi {
// Summarizes runtime operations after erasure. A target must still check
// its own helpers, slow paths, safepoints, scheduling and space guarantees.
struct SuspensionSummary {
    bool noSuspend{};
    std::optional<uint64_t> work;
    std::string reason;
    Loc location;
};
using SuspensionMap = std::map<std::pair<std::string, Key>, SuspensionSummary>;

// Opt in only for a target which verifies these instructions and their
// exceptional paths. Neither fact covers slices or an unknown element format.
struct SuspensionFacts {
    bool stackArrayTupleStores{};
    bool fixedArrayLoads{};

    // A target may account for a fixed construction or a direct error
    // status only at the exact operation it checked in this instance.
    using Sites = std::map<const RuntimeFunction*, std::set<const RuntimeExpr*>>;
    Sites fixedRecords, fixedTuples, directErrors;
};

SuspensionMap analyzeSuspension(const RuntimeProgram& program);
SuspensionMap analyzeSuspension(const RuntimeProgram& program, const SuspensionFacts& facts);
} // namespace ebi
