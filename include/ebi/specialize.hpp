#pragma once

#include "ebi/core.hpp"

namespace ebi {
inline constexpr unsigned AutomaticInstanceLimit = 32;
inline constexpr unsigned InstanceLimit = 256;
inline constexpr unsigned InstanceDepth = 64;
inline constexpr unsigned RecursiveShapeLimit = 8192;
bool exceedsRecursiveShape(const Subst& types);

// A direct, shared integer-vector extent. The caller still has to check
// both arguments and prove the ordinary signature's length obligations.
std::optional<std::string> lengthParameter(const Signature& signature);
const Function* lengthTemplate(const Program& program, const Function& function);

// Keep requests separate from automatic choices. Every explicit request
// must produce a checked definition or a source-located diagnostic.
void validateSpecializations(Program& program);
std::string dumpSpecialization(const Program& program, const Function& function);
} // namespace ebi
