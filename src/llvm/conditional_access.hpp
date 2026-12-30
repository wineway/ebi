#pragma once

#include <llvm/IR/ValueHandle.h>

#include <optional>
#include <vector>

namespace llvm {
template <typename T>
class ArrayRef;
class BasicBlock;
class BranchInst;
class ConstantInt;
class DominatorTree;
class Instruction;
class LoadInst;
class PHINode;
class Type;
class Value;
} // namespace llvm

namespace ebi::aot {
class ConditionalInputs;

// Bind a possible later promotion to a checked field and its one store.
class FieldSource {
    llvm::WeakVH slot;
    std::optional<unsigned> index;
    std::optional<unsigned> member(llvm::Value*, llvm::Type*) const;

public:
    explicit FieldSource(llvm::Value* = nullptr);
    llvm::PHINode* stored(llvm::LoadInst&, const llvm::DominatorTree&) const;
};

// Jump threading can distribute an existing PHI across two predecessors.
// Keep the original edge, value and terminator identities until the pass
// returns. A WeakVH never follows a replacement to a different decision.
class FieldPartition {
    struct Entry {
        llvm::WeakVH block, terminator, condition, value;
        unsigned edge;
    };
    llvm::WeakVH original;
    std::vector<Entry> prior;
    static bool edges(llvm::PHINode&, const llvm::DominatorTree&, std::vector<Entry>&);

public:
    bool capture(llvm::PHINode&, const llvm::DominatorTree&);
    bool matches(llvm::PHINode&, const llvm::DominatorTree&) const;
};

// Witnesses refer to the current LLVM function and are consumed immediately.
// A prior selected address can serve both arms. Otherwise select the original
// constant index on a common base, or select two already available pointers.
struct AccessPair {
    llvm::Instruction* yes{};
    llvm::Instruction* no{};
    llvm::Value* selected{};
    llvm::Value* base{};
    llvm::ConstantInt* yesIndex{};
    llvm::ConstantInt* noIndex{};
};

struct ConditionalAccess {
    llvm::BranchInst* branch{};
    llvm::BasicBlock* join{};
    std::vector<AccessPair> pairs;
};

std::optional<ConditionalAccess>
checkConditionalAccess(llvm::BranchInst&, const llvm::DominatorTree&, const ConditionalInputs&);

void simplifyConditionalAddresses(llvm::ArrayRef<llvm::WeakVH>, const llvm::DominatorTree&,
                                  const ConditionalInputs&);
} // namespace ebi::aot
