#pragma once

#include "lower.hpp"

namespace ebi::aot {
struct ProfileInput;
struct TranslationUnit {
    const llvm::Module* ir;
    const ConditionalInputs* inputs;
};
using TranslationUnits = std::map<std::string, TranslationUnit>;

// Build a second set of link inputs from the original lowering. The regular
// objects can still be linked independently and retain their private copies.
llvm::json::Object emitLto(const RuntimeProgram& program, const TranslationUnits& units,
                           const fs::path& staging, bool thin, unsigned level,
                           const ProfileInput* profile, llvm::json::Array& records);
} // namespace ebi::aot
