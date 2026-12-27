#pragma once

#include "ebi/rocq.hpp"

#include <functional>

namespace ebi::rocq {
// Reuse the pure emitter's arithmetic, call arguments and site evidence.
using TupleRenderer = std::function<std::string(const Node&)>;
bool tupleComparison(const Function& f);
void emitTupleComparison(const VerificationUnit& unit, const Function& f, Document& doc,
                         const TupleRenderer& render);
} // namespace ebi::rocq
