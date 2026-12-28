#pragma once

#include "lower.hpp"

namespace llvm {
class CallInst;
}
namespace llvm::object {
class ObjectFile;
}

namespace ebi::aot {
void auditUpdates(const RuntimeProgram& program, const llvm::Module& ir);
void auditUpdates(const RuntimeProgram& program, const RuntimeModule& source,
                  const llvm::object::ObjectFile& object, bool probe);
llvm::json::Array updateReport(const RuntimeProgram& program);
// Check proof coverage before emission and release the property-specific
// conclusions only in the controlled, independently reproduced link report.
void requireUpdateProof(const RuntimeProgram&, const RuntimeModule&, const RuntimeFunction&,
                        const std::string& name, const Loc&, const std::string& target, bool linked);
void reportLinkedUpdates(const RuntimeProgram&, llvm::json::Object& report,
                         const std::string& inputs);
} // namespace ebi::aot
