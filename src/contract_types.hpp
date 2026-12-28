#pragma once

#include "ebi/types.hpp"

namespace ebi {
// Interface equality compares these strings. Preserve distinctions that a
// short diagnostic may omit, including map presence and literal atom syntax.
std::string contractType(const Ty& type);
std::string contractTypes(const Types& types);
std::string contractAtom(const std::string& value);
std::string expectedAndActual(const Ty& expected, const Ty& actual);
} // namespace ebi
