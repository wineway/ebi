#pragma once

#include "ebi/core.hpp"

namespace ebi {
// Variadic tuple signatures keep their source arity. Only statically
// selected instances are lowered to ordinary clauses and checked calls.
bool isTupleTemplate(const Function& function);
void validateTupleDeclaration(const Function& function);
// The intrinsic has an empty continuation and a one-field elimination
// rule. Concrete specializations and the universal model use both rules.
Node tupleAllSuccess(const Loc& loc, Node values);
Node tupleAllCase(const Loc& loc, Node field, Node value, Node error, Node continuation);
// An owning ap instance carries the constructor's already collected fields
// as explicit arguments. Use the usual instance cache and checker for it.
struct TupleStep {
    Node call;
    Signature signature;
    Subst arguments;
};
std::vector<TupleStep> prepareTupleExpansion(Program& program, Function& function);
} // namespace ebi
