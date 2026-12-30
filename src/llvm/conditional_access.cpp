#include "conditional_access.hpp"
#include "if_conversion.hpp"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/KnownBits.h>

#include <map>

namespace ebi::aot {
namespace {
using namespace llvm;

// A successful range check can guard an ABI boolean even when combined
// with earlier pointer checks. Follow only conjunctions on the true edge.
bool checkedRange(Value* condition, Value* source, unsigned width) {
    SmallVector<Value*> pending{condition};
    SmallPtrSet<Value*, 8> seen;
    while (!pending.empty()) {
        auto* v = pending.pop_back_val();
        if (!seen.insert(v).second)
            continue;
        if (auto* cmp = dyn_cast<ICmpInst>(v)) {
            auto* n = dyn_cast<ConstantInt>(cmp->getOperand(1));
            if (cmp->getOperand(0) != source || !n)
                continue;
            if (cmp->getPredicate() == ICmpInst::ICMP_ULT && !n->isZero() &&
                (n->getValue() - 1).getActiveBits() <= width)
                return true;
        } else if (auto* choice = dyn_cast<SelectInst>(v)) {
            auto* other = dyn_cast<ConstantInt>(choice->getFalseValue());
            if (other && other->isZero()) {
                pending.push_back(choice->getTrueValue());
                pending.push_back(choice->getCondition());
            }
        } else if (auto* both = dyn_cast<BinaryOperator>(v);
                   both && both->getOpcode() == Instruction::And) {
            pending.push_back(both->getOperand(0));
            pending.push_back(both->getOperand(1));
        }
    }
    return false;
}

bool safeTrunc(TruncInst& cast, const DominatorTree& tree) {
    if (!cast.hasNoUnsignedWrap() && !cast.hasNoSignedWrap())
        return true;
    // A nonnegative bound with the sign bit clear also proves nsw.
    auto bits = cast.getType()->getIntegerBitWidth() - cast.hasNoSignedWrap();
    auto* input = cast.getOperand(0);
    auto known = computeKnownBits(input, cast.getDataLayout());
    if (known.getMaxValue().getActiveBits() <= bits)
        return true;
    auto* block = cast.getParent();
    for (auto* at = tree.getNode(block); at && (at = at->getIDom());) {
        auto* br = dyn_cast<BranchInst>(at->getBlock()->getTerminator());
        if (br && br->isConditional() &&
            tree.dominates(BasicBlockEdge(br->getParent(), br->getSuccessor(0)), block) &&
            checkedRange(br->getCondition(), input, bits))
            return true;
    }
    return false;
}

// Check the roots and operations of the actual optimized decision. This
// proof never assumes that a branch using the value makes it defined.
// PHIs are inductive: all entry values and all incoming steps are checked,
// with backedge operands referring only to preceding dynamic iterations.
bool stable(Value* decision, const DominatorTree& tree, const ConditionalInputs& inputs) {
    SmallVector<Value*> pending{decision};
    SmallPtrSet<Value*, 32> seen;
    std::map<Function*, DominatorTree> callers;
    auto dom = [&](Function* f) -> const DominatorTree& {
        if (f == tree.getRoot()->getParent())
            return tree;
        return callers.try_emplace(f, *f).first->second;
    };
    while (!pending.empty()) {
        auto* v = pending.pop_back_val();
        if (!seen.insert(v).second || isa<ConstantInt>(v))
            continue;
        if (!v->getType()->isIntegerTy())
            return false;
        if (auto* arg = dyn_cast<Argument>(v)) {
            if (arg->hasAttribute(Attribute::NoUndef) || inputs.defined(*arg))
                continue;
            auto* fn = arg->getParent();
            if (!fn->hasLocalLinkage() || fn->use_empty() || fn->hasAddressTaken())
                return false;
            for (auto* user : fn->users()) {
                auto* call = dyn_cast<CallInst>(user);
                if (!call || call->getCalledFunction() != fn ||
                    arg->getArgNo() >= call->arg_size() || call->getFunction() == fn)
                    return false;
                pending.push_back(call->getArgOperand(arg->getArgNo()));
            }
            continue;
        }
        auto* op = dyn_cast<Instruction>(v);
        if (!op || !dom(op->getFunction()).isReachableFromEntry(op->getParent()))
            return false;
        if (auto* load = dyn_cast<LoadInst>(op)) {
            if (!load->isSimple() || !inputs.defined(*load))
                return false;
            if (auto* gep = dyn_cast<GetElementPtrInst>(load->getPointerOperand()))
                pending.push_back(gep->getOperand(1));
            continue;
        }
        if (auto* trunc = dyn_cast<TruncInst>(op)) {
            if (!safeTrunc(*trunc, dom(op->getFunction())))
                return false;
        } else if (!isa<PHINode>(op)) {
            if (!isa<ZExtInst, SExtInst, ICmpInst, SelectInst, BinaryOperator>(op) ||
                op->isIntDivRem() || canCreateUndefOrPoison(cast<Operator>(op)))
                return false;
        }
        for (auto& input : op->operands())
            pending.push_back(input);
    }
    return true;
}

bool available(Value* value, BranchInst& branch, const DominatorTree& tree) {
    if (auto* op = dyn_cast<Instruction>(value))
        return tree.dominates(op, &branch);
    return isa<Argument, ConstantInt, GlobalVariable>(value);
}

bool byteIndex(const GetElementPtrInst& gep) {
    return gep.getSourceElementType()->isIntegerTy(8) && gep.getNumIndices() == 1 &&
           gep.getType()->isPointerTy() && !gep.hasMetadata();
}

// Nothing crosses a call, a guard, a lifetime operation or an extra
// memory access. Local addresses may only serve their own access.
using Arm = SmallVector<Instruction*, 4>;
bool readArm(BasicBlock& block, BasicBlock& from, Arm& ops) {
    if (block.getSinglePredecessor() != &from || block.isEHPad() || block.hasAddressTaken())
        return false;
    for (auto& inst : block) {
        if (inst.hasMetadata() || inst.hasDbgRecords())
            return false;
        if (auto* gep = dyn_cast<GetElementPtrInst>(&inst)) {
            if (!byteIndex(*gep) || !isa<ConstantInt>(gep->getOperand(1)) || !gep->hasOneUse())
                return false;
            auto* use = dyn_cast<Instruction>(*gep->user_begin());
            if (!use || use->getParent() != &block || !isa<LoadInst, StoreInst>(use) ||
                getLoadStorePointerOperand(use) != gep)
                return false;
        } else if (auto* load = dyn_cast<LoadInst>(&inst)) {
            if (!load->isSimple() || !load->hasOneUse() || !ops.empty())
                return false;
            ops.push_back(load);
        } else if (auto* store = dyn_cast<StoreInst>(&inst)) {
            if (!store->isSimple() || (!ops.empty() && isa<LoadInst>(ops.front())))
                return false;
            ops.push_back(store);
        } else if (auto* branch = dyn_cast<BranchInst>(&inst)) {
            if (branch->isConditional())
                return false;
        } else if (!isa<ReturnInst>(inst)) {
            return false;
        }
    }
    return !ops.empty();
}

// Both paths must deliver the same continuation. A load is consumed
// exactly once, by this return or the matching incoming edge of one PHI.
bool delivery(BranchInst& branch, const Arm& yes, const Arm& no, const DominatorTree& dom) {
    auto* a = branch.getSuccessor(0);
    auto* b = branch.getSuccessor(1);
    bool load = isa<LoadInst>(yes.front());
    bool delivered = false;
    auto same = [&](Value* x, Value* y) {
        if (load && x == yes.front() && y == no.front()) {
            delivered = true;
            return true;
        }
        return x == y && (!x || available(x, branch, dom));
    };
    if (auto* first = dyn_cast<ReturnInst>(a->getTerminator())) {
        auto* second = dyn_cast<ReturnInst>(b->getTerminator());
        return second && same(first->getReturnValue(), second->getReturnValue()) &&
               delivered == load;
    }
    auto* join = a->getSingleSuccessor();
    if (!join || join != b->getSingleSuccessor() || join->isEHPad() || join->hasAddressTaken() ||
        dom.dominates(join, branch.getParent()))
        return false;
    for (auto& phi : join->phis())
        if (!same(phi.getIncomingValueForBlock(a), phi.getIncomingValueForBlock(b)))
            return false;
    return delivered == load;
}

// Match a selector already used by an actual field read. A pointer whose
// relation to the condition, base or offsets is unknown is never reused.
Value* priorAddress(const AccessPair& pair, BranchInst& branch, const GetElementPtrInst& address,
                    StoreInst& store, const DominatorTree& dom) {
    auto* block = branch.getParent();
    while (block) {
        for (auto& inst : llvm::reverse(*block)) {
            if (isa<CallBase>(inst) || inst.mayWriteToMemory())
                return nullptr;
            auto* load = dyn_cast<LoadInst>(&inst);
            if (!load || !load->isSimple() || load->hasMetadata() ||
                load->getType() != store.getValueOperand()->getType() ||
                load->getAlign() != store.getAlign())
                continue;
            auto* gep = dyn_cast<GetElementPtrInst>(load->getPointerOperand());
            if (!gep || !byteIndex(*gep) || gep->getPointerOperand() != pair.base ||
                gep->getNoWrapFlags() != address.getNoWrapFlags())
                continue;
            auto* select = dyn_cast<SelectInst>(gep->getOperand(1));
            if (select && !select->hasMetadata() &&
                select->getCondition() == branch.getCondition() &&
                select->getTrueValue() == pair.yesIndex && select->getFalseValue() == pair.noIndex)
                return gep;
        }
        auto* pred = block->getSinglePredecessor();
        if (!pred || !dom.properlyDominates(pred, block))
            break;
        block = pred;
    }
    return nullptr;
}

bool locations(AccessPair& pair, BranchInst& branch, const DominatorTree& dom,
               const ConditionalInputs& inputs) {
    auto* a = getLoadStorePointerOperand(pair.yes);
    auto* b = getLoadStorePointerOperand(pair.no);
    if (a->getType() != b->getType() || a->getType()->getPointerAddressSpace() != 0)
        return false;
    if (available(a, branch, dom) && available(b, branch, dom)) {
        if (a == b)
            pair.selected = a;
        return true;
    }

    // The arms may form addresses only by indexing a common base. The
    // unindexed base denotes offset zero. Preserve the original index width
    // and GEP flags; there is no cast or second address calculation.
    auto local = [](Value* p, Instruction* op) -> GetElementPtrInst* {
        auto* gep = dyn_cast<GetElementPtrInst>(p);
        return gep && gep->getParent() == op->getParent() ? gep : nullptr;
    };
    auto* left = local(a, pair.yes);
    auto* right = local(b, pair.no);
    auto* gep = left ? left : right;
    if (!gep || (left && right && left->getNoWrapFlags() != right->getNoWrapFlags()))
        return false;
    pair.base = gep->getPointerOperand();
    if ((left ? left->getPointerOperand() : a) != pair.base ||
        (right ? right->getPointerOperand() : b) != pair.base || !available(pair.base, branch, dom))
        return false;
    auto* zero = ConstantInt::get(cast<IntegerType>(gep->getOperand(1)->getType()), 0);
    pair.yesIndex = left ? cast<ConstantInt>(left->getOperand(1)) : zero;
    pair.noIndex = right ? cast<ConstantInt>(right->getOperand(1)) : zero;
    if (pair.yesIndex->getType() != pair.noIndex->getType())
        return false;
    // Reusing an earlier pointer also reuses its base. Without a stable
    // object identity select the original offsets at the branch instead.
    auto* arg = dyn_cast<Argument>(pair.base);
    if (auto* store = dyn_cast<StoreInst>(pair.yes);
        store && (isa<AllocaInst>(pair.base) ||
                  (arg && (arg->hasAttribute(Attribute::NoUndef) || inputs.defined(*arg)))))
        pair.selected = priorAddress(pair, branch, *gep, *store, dom);
    return true;
}
} // namespace

std::optional<ConditionalAccess> checkConditionalAccess(llvm::BranchInst& branch,
                                                        const llvm::DominatorTree& dom,
                                                        const ConditionalInputs& inputs) {
    using namespace llvm;
    auto* parent = branch.getParent();
    if (!branch.isConditional() || !inputs.selected(branch) || branch.hasDbgRecords() ||
        parent->isEHPad() || parent->hasAddressTaken() || !dom.isReachableFromEntry(parent) ||
        branch.getSuccessor(0) == branch.getSuccessor(1) || isa<Constant>(branch.getCondition()))
        return {};
    Arm yes, no;
    if (!readArm(*branch.getSuccessor(0), *parent, yes) ||
        !readArm(*branch.getSuccessor(1), *parent, no) || yes.size() != no.size() ||
        !delivery(branch, yes, no, dom))
        return {};

    ConditionalAccess site{&branch};
    bool distinct = false;
    for (size_t i = 0; i < yes.size(); ++i) {
        auto* type = getLoadStoreType(yes[i]);
        if (yes[i]->getOpcode() != no[i]->getOpcode() || type != getLoadStoreType(no[i]) ||
            getLoadStoreAlignment(yes[i]) != getLoadStoreAlignment(no[i]) || !type->isIntegerTy() ||
            type->getIntegerBitWidth() % 8 != 0)
            return {};
        if (auto* store = dyn_cast<StoreInst>(yes[i])) {
            auto* payload = store->getValueOperand();
            if (payload != cast<StoreInst>(no[i])->getValueOperand() ||
                !available(payload, branch, dom))
                return {};
        }
        auto& pair = site.pairs.emplace_back(yes[i], no[i]);
        if (!locations(pair, branch, dom, inputs))
            return {};
        distinct |= pair.base
                        ? pair.yesIndex != pair.noIndex
                        : getLoadStorePointerOperand(yes[i]) != getLoadStorePointerOperand(no[i]);
    }
    if (!distinct || !stable(branch.getCondition(), dom, inputs))
        return {};
    return site;
}
} // namespace ebi::aot
