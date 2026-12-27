#pragma once

#include "lower.hpp"

namespace llvm::object {
class ObjectFile;
}

namespace ebi::aot {
void auditTransfers(const RuntimeProgram& program, const llvm::Module& ir);
void auditTransfers(const RuntimeProgram& program, const llvm::object::ObjectFile& object);
llvm::json::Array transferReport(const RuntimeProgram& program);
} // namespace ebi::aot
