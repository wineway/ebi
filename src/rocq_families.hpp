#pragma once

#include "rocq_vectors.hpp"

namespace ebi::rocq {
void emitFamilies(const VerificationUnit& unit, Document& doc);
bool familyDefinition(const Function& f);
void emitFamilyDefinition(const VerificationUnit& unit, const Function& f, Document& doc,
                          const VectorRenderer& renderer);
} // namespace ebi::rocq
