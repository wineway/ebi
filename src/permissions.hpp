#pragma once

#include "ebi/core.hpp"

namespace ebi {
// Select callback parameter conventions before computing an instance key.
// Return the original type at each inferred position so a recursive
// caller can revisit it. Null entries are fixed by the declaration.
Subst callbackModes(const Node& call, const Signature& sig, const Types& concrete);
Types inferPayloadModes(const Clauses& clauses, Types& inputs, const Ty& output,
                        const Types* generic = nullptr);
void propagatePayloadModes(std::map<Function*, Types>& parameters);
std::set<std::string> permissionRelations(const Function& function);
} // namespace ebi
