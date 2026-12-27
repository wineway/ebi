#pragma once

#include <llvm/IR/PassManager.h>
#include <llvm/Support/JSON.h>

namespace ebi::aot {
llvm::json::Array fuseVariants(llvm::Module& module, llvm::FunctionAnalysisManager& analyses);
} // namespace ebi::aot
