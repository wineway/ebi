#pragma once

#include "ebi/rocq_laws.hpp"

namespace ebi {
struct RuntimeProgram;

namespace rocq {
std::string tupleLawPrefix(const Function& f);
LawPlan tupleAllPlan(const Program& p, const Module& m, const Key& key, const Loc& request);
void checkTupleAllLowering(const Program& p, const RuntimeProgram& runtime);
} // namespace rocq
} // namespace ebi
