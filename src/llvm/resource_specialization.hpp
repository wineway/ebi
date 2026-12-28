#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi::aot {
// Shared by call planning and source-based cell auditing.
bool specializeResource(const RuntimeFunction& function);
} // namespace ebi::aot
