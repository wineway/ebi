#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi::rocq {
struct Document;
struct MemoryTrace;
struct StorageTrace;
enum class MemoryModel { Reserve, CellSwap, Write, Encode, CellReplace };

// One selected source operation. Write and CellReplace start with a live owner.
// For allocation models only a successful admission creates a generation.
struct MemoryPlan {
    const Function* function{};
    Loc allocation;
    unsigned valueId{}, resource{}, success{}, failure{}, dropped{};
    unsigned wordBits{};
    bool release{};
    std::shared_ptr<const MemoryTrace> trace;
    MemoryModel model{MemoryModel::Reserve};
    std::shared_ptr<const StorageTrace> storage;
    std::string name() const;
    std::string theorem() const;
    std::string scope() const;
};

MemoryPlan memoryPlan(const Program& program, const fs::path& manifest);
std::string memoryStatement(const MemoryPlan& plan);
void emitMemory(const MemoryPlan& plan, Document& doc);
void checkMemoryLowering(const MemoryPlan& plan, const RuntimeProgram& runtime);
} // namespace ebi::rocq
