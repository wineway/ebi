#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi::rocq {
struct Document;
struct MemoryTrace;
struct StorageTrace;
enum class MemoryModel {
    Reserve,
    CellSwap,
    Write,
    Encode,
    CellReplace,
    WriteAt,
    ReadAt,
    WriteMut,
    CellAfter,
    SlicePut
};

constexpr int memoryArity(MemoryModel model) {
    if (model == MemoryModel::SlicePut)
        return 5;
    if (model == MemoryModel::WriteAt || model == MemoryModel::ReadAt ||
        model == MemoryModel::WriteMut)
        return 3;
    return model == MemoryModel::Reserve || model == MemoryModel::Encode ? 1 : 2;
}

constexpr bool writesInput(MemoryModel model) {
    return model == MemoryModel::Write || model == MemoryModel::WriteAt ||
           model == MemoryModel::WriteMut || model == MemoryModel::SlicePut ||
           model == MemoryModel::CellReplace;
}

// One selected source operation. Input updates start with a live owner.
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
MemoryPlan memoryPlan(const Program& program, const fs::path& manifest, std::string_view request);
// Validate a retained canonical line without importing or trusting its source.
// The result identifies the module and fully qualified function.
std::pair<std::string, std::string> memorySubject(const fs::path& file, std::string_view row);
std::string memoryStatement(const MemoryPlan& plan);
// An unnumbered theorem is the original single-selection declaration.
std::string memoryDeclaration(const MemoryPlans& plans, size_t index);
void emitMemory(const MemoryPlan& plan, Document& doc, std::string name = {});
void checkMemoryLowering(const MemoryPlan& plan, const RuntimeProgram& runtime);
} // namespace ebi::rocq
