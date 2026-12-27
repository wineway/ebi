#pragma once

#include "lower.hpp"

namespace llvm::object {
class ObjectFile;
}

namespace ebi::aot {
bool stackZeroCandidate(const RuntimeProgram& program, const RuntimeFunction& function);
void prepareStackContracts(const RuntimeProgram& program, llvm::Module& module);
void auditStackContracts(const RuntimeProgram& program, const llvm::Module& module);
void auditStackContracts(const RuntimeProgram& program, const llvm::object::ObjectFile& object);
llvm::json::Array stackContractReport(const RuntimeProgram& program);
} // namespace ebi::aot
