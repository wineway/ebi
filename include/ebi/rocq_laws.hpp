#pragma once

#include "ebi/core.hpp"

namespace ebi::rocq {
struct Document;

// Freeze the selected generic definitions and equations before emission.
// Only the equations have a property name. All declarations are transparent.
struct LawDeclaration {
    std::string name, universes, type, term;
    Loc loc;
    std::string property;
};

struct LawPlan {
    std::string instance;
    std::vector<LawDeclaration> declarations;
    bool usesTuples{};
};

std::string lawPrefix(const Alias& alias);
std::vector<LawPlan> lawPlans(const Program& program);
void emitLaws(const LawPlan& plan, Document& doc);
} // namespace ebi::rocq
