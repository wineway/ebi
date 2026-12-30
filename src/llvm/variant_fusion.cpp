#include "variant_fusion.hpp"

#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Scalar/JumpThreading.h>

#include <set>

namespace ebi::aot {
namespace {
using Block = llvm::BasicBlock;

struct Test {
    llvm::ICmpInst* comparison;
    llvm::Value* input;
    llvm::ConstantInt* literal;
    Block* hit;
    Block* miss;
};

// Accept either operand order. In a continuation block the comparison
// and terminator must be its only instructions. This excludes callbacks,
// guards with other effects, cleanups and any change of the tested value.
std::optional<Test> test(Block& block, bool first) {
    auto* branch = llvm::dyn_cast<llvm::BranchInst>(block.getTerminator());
    if (!branch || !branch->isConditional())
        return {};
    auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
    if (!cmp || !cmp->isEquality() || cmp->getParent() != &block || !cmp->hasOneUse() ||
        (!first && (block.size() != 2 || block.hasAddressTaken())))
        return {};
    auto* input = cmp->getOperand(0);
    auto* other = cmp->getOperand(1);
    if (llvm::isa<llvm::ConstantInt>(input))
        std::swap(input, other);
    auto* literal = llvm::dyn_cast<llvm::ConstantInt>(other);
    if (!literal || llvm::isa<llvm::Constant>(input))
        return {};
    bool inverted = cmp->getPredicate() == llvm::CmpInst::ICMP_NE;
    return Test{cmp, input, literal, branch->getSuccessor(inverted), branch->getSuccessor(!inverted)};
}

// After threading successful binds, several callbacks may inspect the
// same input in succession. Preserve every failure destination and the
// final continuation. A switch gives LLVM the same choices as direct
// multi-clause source code, without cloning either callback or result.
unsigned collectTests(Block& start) {
    auto first = test(start, true);
    if (!first)
        return 0;
    std::set<Block*> blocks{&start};
    std::set<llvm::ConstantInt*> literals{first->literal};
    std::vector<Test> cases{*first};
    while (true) {
        auto* next = cases.back().miss;
        if (blocks.contains(next) || !next->getSinglePredecessor())
            break;
        auto item = test(*next, false);
        if (!item || item->input != first->input || !literals.insert(item->literal).second)
            break;
        blocks.insert(next);
        cases.push_back(*item);
    }
    if (cases.size() < 3)
        return 0;
    auto canRedirect = [&](Block* destination) {
        return !blocks.contains(destination) && destination->phis().empty();
    };
    auto* fallback = cases.back().miss;
    if (!canRedirect(fallback))
        return 0;
    for (const auto& item : cases)
        if (!canRedirect(item.hit))
            return 0;

    auto* oldBranch = start.getTerminator();
    auto* dispatch =
        llvm::SwitchInst::Create(first->input, fallback, cases.size(), oldBranch->getIterator());
    for (const auto& item : cases)
        dispatch->addCase(item.literal, item.hit);
    oldBranch->eraseFromParent();
    first->comparison->eraseFromParent();
    for (size_t i = 1; i < cases.size(); ++i)
        cases[i].comparison->getParent()->eraseFromParent();
    return cases.size();
}

unsigned discriminants(const llvm::Function& fn) {
    unsigned count{};
    for (const auto& inst : llvm::instructions(fn))
        count += inst.getMetadata("ebi.variant") != nullptr;
    return count;
}
} // namespace

llvm::json::Array fuseVariants(llvm::Module& module, llvm::FunctionAnalysisManager& analyses) {
    llvm::json::Array report;
    // A string lookup on an instruction with unrelated metadata registers
    // a new kind in the shared context. That changes replayed LTO bitcode.
    llvm::SmallVector<llvm::StringRef> kinds;
    module.getMDKindNames(kinds);
    if (!llvm::is_contained(kinds, "ebi.variant"))
        return report;
    for (auto& fn : module) {
        auto incoming = discriminants(fn);
        if (!incoming)
            continue;
        // Run before the ordinary pipeline flattens the branch into selects.
        // A producer with live intervening effects or an unknown tag is left
        // to the usual optimizer. Never change a retained call or a wait ABI.
        bool local = true;
        for (const auto& inst : llvm::instructions(fn))
            if (llvm::isa<llvm::CallBase>(inst)) {
                local = false;
                break;
            }
        if (!local)
            continue;
        llvm::FunctionPassManager passes;
        passes.addPass(llvm::JumpThreadingPass());
        passes.run(fn, analyses);
        unsigned comparisons{};
        for (auto& block : fn)
            comparisons += collectTests(block);
        if (comparisons)
            analyses.invalidate(fn, llvm::PreservedAnalyses::none());
        report.push_back(llvm::json::Object{{"function", fn.getName().str()},
                                            {"incoming_tags", incoming},
                                            {"remaining_tags", discriminants(fn)},
                                            {"switch_cases", comparisons}});
    }
    return report;
}
} // namespace ebi::aot
