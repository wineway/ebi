#pragma once

#include "ebi/suspension.hpp"
#include "frame_audit.hpp"

#include <llvm/Support/JSON.h>

namespace ebi::aot {
struct StackChoice {
    std::string symbol, source;
    SuspensionSummary effects;
    std::string native, reason;
    std::optional<uint64_t> request, measured;
};
using StackChoices = std::vector<StackChoice>;

StackChoices specializeStacks(const RuntimeProgram& program, llvm::Module& module);
void protectProcessEntries(llvm::Module& module);
bool bindStackFrames(llvm::Module& module, const FrameSizes& frames, StackChoices& choices);
llvm::json::Array stackSelection(const StackChoices& choices);
} // namespace ebi::aot
