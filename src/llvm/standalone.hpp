#pragma once

#include "ebi/runtime_ir.hpp"

#include <llvm/IR/Module.h>
#include <llvm/Support/JSON.h>

namespace ebi::aot {
void validateStandaloneEntry(const RuntimeProgram& program);
llvm::json::Object prepareStandaloneEntry(const RuntimeProgram& program, llvm::Module& adapter,
                                          const llvm::json::Object& abi);
llvm::json::Object linkStandalone(const RuntimeProgram& program, const fs::path& staging,
                                  std::string_view archive, unsigned level, std::string_view inputs,
                                  std::string_view adapter, llvm::json::Object metadata);
} // namespace ebi::aot
