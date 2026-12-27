#pragma once

#include "ebi/rocq_memory.hpp"

namespace ebi::rocq {
MemoryPlan storagePlan(const Program& p, const Function& f, MemoryModel model);
std::string storageStatement(const MemoryPlan& plan);
void emitStorage(const MemoryPlan& plan, Document& doc, const std::string& name);
void checkStorageLowering(const MemoryPlan& plan, const RuntimeProgram& runtime);
bool sameMemoryFlow(const ControlFlow& before, const ControlFlow& after);
} // namespace ebi::rocq
