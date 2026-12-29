#pragma once

#include "ebi/contracts.hpp"
#include "ebi/runtime_ir.hpp"

namespace ebi::aot {
// Shared by call planning and source-based cell auditing.
bool inlineCallbackBody(const RuntimeFunction& function);
struct ArgumentPaths {
    std::vector<Path> callbacks;
    std::vector<Path> handles;
};
using SpecializedInputs = std::vector<ArgumentPaths>;
std::optional<RuntimeClauses> specializedRows(const RuntimeNode& call, const RuntimeClauses& rows,
                                              const SpecializedInputs& inputs, bool literalState);
bool specializeResource(const RuntimeFunction& function);
bool supportsPublishedOwners(const RuntimeFunction& function);
bool specializeOperation(const RuntimeFunction& function, bool normalize, bool allowInline);
} // namespace ebi::aot
