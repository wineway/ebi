#pragma once

#include "rocq_vectors.hpp"

namespace ebi::rocq {
bool payloadDefinition(const Function& f);
bool payloadConsumer(const Function& f);
bool payloadExpression(const Node& term);
std::string payloadApplication(const VerificationUnit& unit, const Node& call, Document& doc);
void emitPayloadDefinition(const VerificationUnit& unit, const Function& f, Document& doc,
                           const VectorRenderer& renderer);
} // namespace ebi::rocq
