#pragma once

#include "ebi/runtime_ir.hpp"

#include <llvm/IR/Module.h>

namespace ebi::aot {
// For a function split at suspension points, map each checked cell operation
// to the entry or registered continuations in which it can execute.
using CellSegments = std::map<unsigned, std::set<const llvm::Function*>>;
CellSegments cellSegments(const RuntimeProgram&, const llvm::Module&);
} // namespace ebi::aot
