#pragma once

#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/IR/ValueHandle.h>

#include <memory>
#include <vector>

namespace llvm {
class Argument;
class Function;
class ConstantInt;
class Module;
class PassBuilder;
class MDNode;
class Instruction;
class LoadInst;
class BranchInst;
class StructType;
} // namespace llvm

namespace ebi::aot {
// Lowering knows which ABI scalars and flat, initialized argument fields
// have defined values. Keep these facts out of the IR. A replaced or erased
// argument cannot transfer its authority to a different optimized value.
class ConditionalInputs {
    struct Input {
        llvm::WeakVH owner, argument;
        unsigned position;
        bool local;
        llvm::StructType* fields;
        llvm::Argument* current() const;
    };
    std::vector<Input> inputs;
    llvm::MDNode* token{};
    struct Decision {
        llvm::WeakVH test, owner, input, field;
        // Only exact, observed copies carry these extra field constraints.
        llvm::ConstantInt* limit{};
        unsigned relation{};
        llvm::Instruction* current() const;
    };
    std::vector<Decision> decisions;

public:
    void note(llvm::Argument& argument, llvm::StructType* fields = nullptr);
    std::unique_ptr<llvm::Module> clone(const llvm::Module&, ConditionalInputs& copy) const;
    bool defined(const llvm::Value&) const;
    bool borrowed(const llvm::LoadInst&) const;
    void mark(llvm::Instruction&);
    bool empty() const { return !token; }
    void optimize(llvm::Module&, llvm::function_ref<void()> pipeline,
                  llvm::PassBuilder* builder = nullptr);
    bool selected(const llvm::BranchInst&, bool fields) const;
};

bool convertConditionalAccesses(llvm::Module&, const ConditionalInputs& inputs = {},
                                llvm::function_ref<bool(const llvm::Function&)> skip = {});
} // namespace ebi::aot
