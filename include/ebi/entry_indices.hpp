#pragma once

#include "ebi/contracts.hpp"

namespace ebi {
// A caller of an ordinary entry supplies the surviving arguments only.
// Recover erased names from those arguments before validating any uses.
struct EntryIndices {
    std::vector<std::pair<std::string, Ty>> bindings;
    Types naturals, premises;
};

EntryIndices entryIndices(const FunctionContract& contract, std::set<std::string> known);
} // namespace ebi
