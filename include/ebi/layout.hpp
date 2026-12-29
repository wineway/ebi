#pragma once

#include "ebi/core.hpp"

namespace ebi {
// Byte offsets are solved separately for each ABI. None are stored in the
// symbolic type, which remains valid across target-specific plans.
struct LayoutAbi {
    std::string name;
    unsigned wordBits;
    unsigned maxScalarAlignment;
    unsigned maxUserAlignment;
};
struct Layout {
    mpz_class size{};
    unsigned alignment{1};
    std::vector<std::pair<std::string, mpz_class>> offsets;
};
struct RuntimeProgram;
struct TargetSpec;
LayoutAbi layoutAbi(unsigned wordBits, std::string_view name = "linux-x86_64");
Ty layoutLength(const Ty& length);
// Project closed sequence extents without rewriting the source proof terms.
Ty layoutExtents(const Ty& type);
Types layoutAlternatives(const Ty& subject, const Loc& use);
Ty layoutBranch(const Ty& arm);
Layout solveLayout(const Ty& subject, const LayoutAbi& abi, const Loc& use);
Ty queryLayout(Program& program, Module& module, const Ty& syntax, const Ty& subject, bool inType);
void validateLayouts(Program& program, Module& module);
void retainLayouts(const Program& program, const Module& module, RuntimeProgram& runtime);
void validateTargetLayouts(const RuntimeProgram& program, const TargetSpec& target);
std::string dumpLayouts(const Program& program);
} // namespace ebi
