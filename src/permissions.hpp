#pragma once

#include "ebi/core.hpp"

namespace ebi {
// Select callback parameter conventions before computing an instance key.
// Infer the enclosing input conventions from that instance's checked body.
Subst callbackModes(const Node& call, const Signature& sig, const Types& concrete);
void inferPayloadModes(const Clauses& clauses, Types& inputs, const Ty& output,
                       const Types* generic = nullptr);
std::set<std::string> permissionRelations(const Function& function);
} // namespace ebi
