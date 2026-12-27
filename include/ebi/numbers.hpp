#pragma once

#include "ebi/types.hpp"

namespace ebi {
// Mathematical result on normal return. A possible arithmetic exception
// remains on the operation, even for a singleton result or an empty interval.
Ty integerResult(std::string_view op, const Ty& lhs, const Ty& rhs = {});
Ty floatLiteral(std::string& text, const Loc& loc, const Ty& hint);
bool machineName(std::string_view name);
bool machineFloat(const Ty& type);
} // namespace ebi
