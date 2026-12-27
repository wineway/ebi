#pragma once

#include "ebi/core.hpp"

namespace ebi {
struct Derivation {
    Token alias;
    std::vector<Token> operations;
};

// Reserve the generated names before -export and -check validation. The
// complete program resolves field aliases before generating ordinary Core.
void declareDerived(Module& module, const std::vector<Derivation>& requests);
void expandDerived(Program& program, Function& function);
} // namespace ebi
