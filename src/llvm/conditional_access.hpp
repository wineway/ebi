#pragma once

#include <optional>
#include <vector>

namespace llvm {
template <typename T>
class ArrayRef;
class BranchInst;
class ConstantInt;
class DominatorTree;
class Instruction;
class Value;
class WeakVH;
} // namespace llvm

namespace ebi::aot {
class ConditionalInputs;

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
    std::vector<AccessPair> pairs;
};

std::optional<ConditionalAccess>
checkConditionalAccess(llvm::BranchInst&, const llvm::DominatorTree&, const ConditionalInputs&);

void simplifyConditionalAddresses(llvm::ArrayRef<llvm::WeakVH>, const llvm::DominatorTree&,
                                  const ConditionalInputs&);
} // namespace ebi::aot
