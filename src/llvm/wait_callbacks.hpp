#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi::aot {
// Keep the checked program immutable. Only native planning sees private
// instances that expose a callback's wait edges to the continuation pass.
std::optional<RuntimeProgram> specializeWaitingCallbacks(const RuntimeProgram& program);
} // namespace ebi::aot
