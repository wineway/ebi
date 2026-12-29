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
// Both views evaluate closed array lengths. Only the runtime view expands
// adjacent structural unions in value positions after instantiation.
enum class LayoutView { Declared, Runtime };
Ty layoutType(const Ty& type, LayoutView view);
Types layoutAlternatives(const Ty& subject, const Loc& use, LayoutView view = LayoutView::Declared);
Ty layoutBranch(const Ty& arm);
bool requiresIndexEvidence(const Ty& type, const Loc& use);
// Common offset and padding rules for declared layouts and the native ABI.
// The caller first establishes eligibility and resolves each field layout.
Layout productLayout(const std::vector<std::pair<std::string, Layout>>& fields,
                     bool packed = false);
Layout sumLayout(const std::vector<Layout>& arms, bool packed = false);
Layout solveLayout(const Ty& subject, const LayoutAbi& abi, const Loc& use);
Ty queryLayout(Program& program, Module& module, const Ty& syntax, const Ty& subject, bool inType);
void validateLayouts(Program& program, Module& module);
void retainLayouts(const Program& program, const Module& module, RuntimeProgram& runtime);
void validateTargetLayouts(const RuntimeProgram& program, const TargetSpec& target);
std::string dumpLayouts(const Program& program);
} // namespace ebi
