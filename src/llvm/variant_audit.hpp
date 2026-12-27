#pragma once

#include "ebi/core.hpp"

namespace llvm {
class BasicBlock;
class Value;
} // namespace llvm

namespace ebi::aot {
// A tagged call writes its caller-owned slot on the success edge only.
// Capture the expected edges separately from the emitted branch and loads.
struct ResultRead {
    Loc loc;
    llvm::Value* slot;
    llvm::Value* status;
    llvm::BasicBlock* before;
    llvm::BasicBlock* success;
    llvm::BasicBlock* join;
    bool fields{};
};

void auditResultRead(const ResultRead& site);
} // namespace ebi::aot
