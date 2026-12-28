#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi::aot {
// Shared by call planning and source-based cell auditing.
bool inlineCallbackBody(const RuntimeFunction& function);
std::optional<RuntimeClauses> callbackRows(const RuntimeNode& call, const RuntimeFunction& function);
bool specializeResource(const RuntimeFunction& function);
bool supportsPublishedOwners(const RuntimeFunction& function);
bool specializeOperation(const RuntimeFunction& function, bool normalize);
} // namespace ebi::aot
