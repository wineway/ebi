#include "variant_audit.hpp"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>

#include <set>

namespace ebi::aot {
namespace {
// Runtime status mapping may use comparisons, selects and a PHI for a
// rejected argument. Follow only these operations back to the slot writer.
bool producedBy(llvm::Value* status, llvm::CallInst* call) {
    llvm::SmallPtrSet<llvm::Value*, 32> visited;
    auto depends = [&](this auto&& self, llvm::Value* value) -> bool {
        if (value == call)
            return true;
        if (!visited.insert(value).second ||
            !llvm::isa<llvm::PHINode, llvm::ICmpInst, llvm::SelectInst>(value))
            return false;
        for (auto& operand : llvm::cast<llvm::Instruction>(value)->operands())
            if (self(operand))
                return true;
        return false;
    };
    return depends(status);
}
} // namespace

void auditResultRead(const ResultRead& site) {
    auto require = [&](bool valid, const std::string& reason) {
        if (!valid)
            fail(site.loc, "E_LLVM_IR: invalid Result read: " + reason);
    };
    auto* slot = llvm::dyn_cast<llvm::AllocaInst>(site.slot);
    require(slot && slot->getFunction() == site.before->getParent(), "wrong output slot");
    auto* branch = llvm::dyn_cast_or_null<llvm::BranchInst>(site.before->getTerminator());
    require(branch && branch->isConditional() && branch->getSuccessor(0) == site.success &&
                branch->getSuccessor(1) == site.join && site.success != site.join,
            "lost success or failure edge");
    auto* test = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
    require(test && test->getPredicate() == llvm::CmpInst::ICMP_EQ &&
                test->getOperand(0) == site.status && site.status->getType()->isIntegerTy(32) &&
                llvm::isa<llvm::ConstantInt>(test->getOperand(1)) &&
                llvm::cast<llvm::ConstantInt>(test->getOperand(1))->isZero(),
            "test does not require a successful status");
    require(site.success->getSinglePredecessor() == site.before &&
                site.success->getSingleSuccessor() == site.join && llvm::pred_size(site.join) == 2,
            "uncontrolled path into result blocks");

    // The lowering reads either one physical scalar (including binary
    // descriptors) or each field of a product, always in the success block.
    auto* layout = slot->getAllocatedType();
    auto* product = llvm::dyn_cast<llvm::StructType>(layout);
    require(!site.fields || product, "invalid product storage");
    std::set<unsigned> seen;
    auto read = [&](llvm::User* user, unsigned index, llvm::Type* type) {
        auto* load = llvm::dyn_cast<llvm::LoadInst>(user);
        require(load && load->getParent() == site.success && load->isSimple() &&
                    load->getType() == type && seen.insert(index).second,
                "unguarded, repeated or mistyped payload access");
    };
    unsigned writers{};
    for (auto* user : slot->users()) {
        if (auto* call = llvm::dyn_cast<llvm::CallInst>(user)) {
            require(!call->arg_empty() && call->getArgOperand(0) == slot, "escaped output slot");
            auto* target = call->getCalledFunction();
            if (target && target->getName() == "ebi_rt_v1_release_binary")
                continue;
            require(call->getType()->isIntegerTy(32) && ++writers == 1 &&
                        producedBy(site.status, call),
                    "mismatched result producer");
        } else if (auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
            require(site.fields && address->getParent() == site.success &&
                        address->getSourceElementType() == layout &&
                        address->getNumIndices() == 2 && address->hasAllConstantIndices() &&
                        llvm::cast<llvm::ConstantInt>(address->getOperand(1))->isZero(),
                    "unguarded field projection");
            auto field = llvm::cast<llvm::ConstantInt>(address->getOperand(2))->getLimitedValue();
            require(field < product->getNumElements(), "field outside result");
            for (auto* use : address->users())
                read(use, field, product->getElementType(field));
        } else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(user)) {
            // A product can be forwarded as a whole. Never forward its
            // address on a user error.
            require(site.fields && phi->getParent() == site.join &&
                        phi->getIncomingValueForBlock(site.success) == slot &&
                        llvm::isa<llvm::ConstantPointerNull>(
                            phi->getIncomingValueForBlock(site.before)),
                    "inactive result address escaped");
        } else {
            require(!site.fields, "untyped result field");
            read(user, 0, layout);
        }
    }
    require(writers == 1 && seen.size() == (site.fields ? product->getNumElements() : 1),
            "missing result producer or payload");
}
} // namespace ebi::aot
