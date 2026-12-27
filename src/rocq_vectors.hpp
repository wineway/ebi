#pragma once

#include "ebi/rocq.hpp"

namespace ebi::rocq {
bool vectorPair(const Ty& type);
bool vectorDefinition(const Function& function);
bool needsVectors(const VerificationUnit& unit);
std::string vectorApplication(const Function& function, const std::vector<std::string>& operands);

// Reuse the pure emitter's source-index and proposition renderers. Generated
// list witnesses may introduce names but cannot rewrite the source formula.
using VectorLocals = std::map<std::string, std::string>;
struct VectorRenderer {
    std::function<std::string(const Ty&, const VectorLocals&, const Loc&)> index;
    std::function<std::string(const Relation&, const VectorLocals&, const Loc&)> relation;
    // Closed expressions still carry the original arithmetic and proof sites.
    std::function<std::string(const Node&)> expression;
};
void emitVectorDefinition(const VerificationUnit& unit, const Function& f, Document& doc,
                          const VectorRenderer& renderer);
} // namespace ebi::rocq
