#pragma once

#include "ebi/runtime_ir.hpp"

#include <llvm/Support/JSON.h>

namespace ebi::aot {
// Check the privately rebuilt PIE before starting its dependency probe.
void inspectExecutable(const RuntimeProgram& program, std::string_view image);

// The probe lists one absolute loader path per line, excluding the image
// itself and the kernel vDSO. Reconcile all direct and transitive imports.
llvm::json::Object inspectExecutable(const RuntimeProgram& program, std::string_view image,
                                     std::string_view loaded);
} // namespace ebi::aot
