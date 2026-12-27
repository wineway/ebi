#pragma once

#include "ebi/runtime_ir.hpp"

#include <map>
#include <set>

namespace ebi {
// A caller supplies one result slot to a function with callerSlot set.
// The node identities refer to this RuntimeProgram, before target lowering.
struct StackPlan {
    bool callerSlot{};
    std::set<const RuntimeExpr*> forwarded;
    // The physical, mode-free result domain. Buffers retain their capacity.
    Ty slotType;
};

using StackPlans = std::map<std::pair<std::string, Key>, StackPlan>;

StackPlans planStackSlots(const RuntimeProgram& program);
} // namespace ebi
