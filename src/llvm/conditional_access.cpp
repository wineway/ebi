#include "conditional_access.hpp"
#include "if_conversion.hpp"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/ConstantRange.h>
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

// A field carried into the next decision may have been masked, scaled
// and biased. Check the flags from the operands without using the flags
// themselves as evidence. The ordinary walk still checks every operand.
bool safeFieldStep(Instruction& op) {
    auto* bin = dyn_cast<BinaryOperator>(&op);
    if (!bin || op.hasMetadata() || canCreateUndefOrPoison(cast<Operator>(&op), false))
        return false;
    auto bits = [&](Value* v) {
        return computeKnownBits(v, op.getDataLayout(), nullptr, nullptr, nullptr, false);
    };
    auto* lhs = bin->getOperand(0);
    auto* rhs = bin->getOperand(1);
    auto code = bin->getOpcode();
    if (code == Instruction::Or)
        return (bits(lhs).Zero | bits(rhs).Zero).isAllOnes();
    if (code != Instruction::Add && code != Instruction::Mul)
        return false;
    auto range = [&](Value* v) {
        return ConstantRange::fromKnownBits(bits(v), false);
    };
    auto left = range(lhs);
    // A product can have a tighter bound than its individual known bits.
    if (auto* scale = dyn_cast<BinaryOperator>(lhs);
        scale && scale->getOpcode() == Instruction::Mul)
        left = range(scale->getOperand(0)).multiply(range(scale->getOperand(1)));
    auto fits = [&](unsigned flag) {
        return ConstantRange::makeGuaranteedNoWrapRegion(code, range(rhs), flag).contains(left);
    };
    return (!bin->hasNoUnsignedWrap() || fits(OverflowingBinaryOperator::NoUnsignedWrap)) &&
           (!bin->hasNoSignedWrap() || fits(OverflowingBinaryOperator::NoSignedWrap));
}

// Check the roots and operations of the actual optimized decision. This
// proof never assumes that a branch using the value makes it defined.
// PHIs are inductive: all entry values and all incoming steps are checked,
// with backedge operands referring only to preceding dynamic iterations.
bool stable(Value* decision, const DominatorTree& tree, const ConditionalInputs& inputs,
            bool fields = false) {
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
            if (!load->isSimple() || !(inputs.defined(*load) || (fields && inputs.borrowed(*load))))
                return false;
            auto index = [&](Value* address) {
                if (auto* gep = dyn_cast<GetElementPtrInst>(address))
                    pending.push_back(gep->getOperand(1));
            };
            auto* address = load->getPointerOperand();
            if (auto* select = dyn_cast<SelectInst>(address)) {
                pending.push_back(select->getCondition());
                index(select->getTrueValue());
                index(select->getFalseValue());
            } else {
                index(address);
            }
            continue;
        }
        if (auto* trunc = dyn_cast<TruncInst>(op)) {
            if (!safeTrunc(*trunc, dom(op->getFunction())))
                return false;
        } else if (!isa<PHINode>(op)) {
            if (!isa<ZExtInst, SExtInst, ICmpInst, SelectInst, BinaryOperator>(op) ||
                op->isIntDivRem() ||
                (canCreateUndefOrPoison(cast<Operator>(op)) && !(fields && safeFieldStep(*op))))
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
        if (inst.isUsedByMetadata() || inst.hasMetadata() || inst.hasDbgRecords())
            return false;
        if (auto* gep = dyn_cast<GetElementPtrInst>(&inst)) {
            if (!byteIndex(*gep) || !isa<ConstantInt>(gep->getOperand(1)) || !gep->hasOneUse())
                return false;
            auto* use = dyn_cast<Instruction>(*gep->user_begin());
            if (!use || use->getParent() != &block || !isa<LoadInst, StoreInst>(use) ||
                getLoadStorePointerOperand(use) != gep)
                return false;
        } else if (auto* load = dyn_cast<LoadInst>(&inst)) {
            if (!load->isSimple() || load->use_empty() ||
                (!ops.empty() && !isa<LoadInst>(ops.front())))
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
    return true;
}

// Access position and field position are independent. An arm-local read
// may supply several results, but only along its own edge into this join.
bool delivered(const Arm& reads, BasicBlock* join) {
    for (auto* read : reads)
        for (auto& use : read->uses()) {
            auto* phi = dyn_cast<PHINode>(use.getUser());
            if (!phi || phi->getParent() != join || phi->getIncomingBlock(use) != read->getParent())
                return false;
        }
    return true;
}

bool delivery(ConditionalAccess& site, const Arm& yes, const Arm& no, const DominatorTree& dom) {
    auto& branch = *site.branch;
    auto* a = branch.getSuccessor(0);
    auto* b = branch.getSuccessor(1);
    bool load = !yes.empty() && isa<LoadInst>(yes.front());
    auto same = [&](Value* x, Value* y) {
        return x == y && (!x || available(x, branch, dom));
    };
    if (!site.join) {
        if (auto* first = dyn_cast<ReturnInst>(a->getTerminator())) {
            auto* second = dyn_cast<ReturnInst>(b->getTerminator());
            if (!second || yes.empty())
                return false;
            auto* x = first->getReturnValue();
            auto* y = second->getReturnValue();
            return load ? yes.size() == 1 && x == yes.front() && y == no.front() : same(x, y);
        }
        site.join = a->getSingleSuccessor();
        if (!site.join || site.join != b->getSingleSuccessor())
            return false;
    } else {
        // One edge leads directly to the join. Reuse its incoming slot.
        if (!yes.empty())
            return false;
        if (a == site.join)
            a = branch.getParent();
        else
            b = branch.getParent();
    }
    auto* join = site.join;
    if (join->isEHPad() || join->hasAddressTaken() || dom.dominates(join, branch.getParent()))
        return false;
    if (load && (!delivered(yes, join) || !delivered(no, join)))
        return false;

    auto usable = [&](Value* value, BasicBlock* source) {
        auto* read = dyn_cast<LoadInst>(value);
        return available(value, branch, dom) || (load && read && read->getParent() == source);
    };
    unsigned differences = 0;
    for (auto& phi : join->phis()) {
        auto* x = phi.getIncomingValueForBlock(a);
        auto* y = phi.getIncomingValueForBlock(b);
        if (same(x, y))
            continue;
        ++differences;
        if (!yes.empty() && !load)
            return false;
        if (yes.size() == 1) {
            if (x != yes.front() || y != no.front() || differences != 1)
                return false;
            continue;
        }
        if (!phi.getType()->isIntegerTy() || phi.getType()->getIntegerBitWidth() % 8 != 0 ||
            phi.isUsedByMetadata() || phi.hasMetadata() || phi.hasDbgRecords() || !usable(x, a) ||
            !usable(y, b))
            return false;
    }
    return !yes.empty() || differences > 1;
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

// A field is identified by its original base and both ordered byte indices.
// The address and its users stay in place. Only the selected integer index
// of a later GEP can be replaced.
struct IndexedAccess {
    Instruction* access;
    GetElementPtrInst* address;
    SelectInst* index;
    ConstantInt* yes;
    ConstantInt* no;

    bool sameBase(const IndexedAccess& other) const {
        return address->getPointerOperand() == other.address->getPointerOperand() &&
               address->getNoWrapFlags() == other.address->getNoWrapFlags();
    }

    bool sameField(const IndexedAccess& other) const {
        return sameBase(other) && yes == other.yes && no == other.no &&
               getLoadStoreType(access) == getLoadStoreType(other.access) &&
               getLoadStoreAlignment(access) == getLoadStoreAlignment(other.access);
    }
};

std::optional<IndexedAccess> indexed(Instruction* op) {
    auto* gep = dyn_cast<GetElementPtrInst>(getLoadStorePointerOperand(op));
    if (!gep || !byteIndex(*gep) || gep->hasDbgRecords() || gep->getPointerAddressSpace() != 0)
        return {};
    auto* sel = dyn_cast<SelectInst>(gep->getOperand(1));
    if (!sel || !sel->hasOneUse() || sel->isUsedByMetadata() || sel->hasMetadata() ||
        sel->hasDbgRecords() ||
        !sel->getType()->isIntegerTy(gep->getDataLayout().getIndexSizeInBits(0)))
        return {};
    auto* yes = dyn_cast<ConstantInt>(sel->getTrueValue());
    auto* no = dyn_cast<ConstantInt>(sel->getFalseValue());
    if (!yes || !no || yes == no || yes->isNegative() || no->isNegative())
        return {};
    for (auto* user : gep->users()) {
        auto* inst = dyn_cast<Instruction>(user);
        if (!inst || !isa<LoadInst, StoreInst>(inst) || inst->isAtomic() || inst->isVolatile())
            return {};
        if (getLoadStorePointerOperand(inst) != gep || inst->hasMetadata() ||
            inst->hasDbgRecords() || getLoadStoreType(inst) != getLoadStoreType(op) ||
            getLoadStoreAlignment(inst) != getLoadStoreAlignment(op))
            return {};
    }
    return IndexedAccess{op, gep, sel, yes, no};
}

bool plain(const Instruction* op) {
    return op && !op->hasMetadata() && !op->hasDbgRecords() && !op->isUsedByMetadata();
}

// A zero-extended comparison yields exactly zero or one. Recognize its
// complement as another comparison, or the high bit of the same value.
bool opposite(Instruction* left, Instruction* right) {
    auto comparison = [](Instruction* op) -> ICmpInst* {
        auto* ext = dyn_cast<ZExtInst>(op);
        if (!ext || ext->hasNonNeg())
            return nullptr;
        auto* cmp = dyn_cast<ICmpInst>(ext->getOperand(0));
        return plain(cmp) && !cmp->hasSameSign() ? cmp : nullptr;
    };
    auto* test = comparison(left);
    if (!test)
        return false;
    auto* x = test->getOperand(0);
    auto* y = test->getOperand(1);
    auto pred = test->getPredicate();
    if (auto* other = comparison(right)) {
        if (other->getOperand(0) == y && other->getOperand(1) == x) {
            std::swap(x, y);
            pred = ICmpInst::getSwappedPredicate(pred);
        }
        return other->getOperand(0) == x && other->getOperand(1) == y &&
               other->getPredicate() == ICmpInst::getInversePredicate(pred);
    }
    if (auto* narrow = dyn_cast<TruncInst>(right))
        right = dyn_cast<Instruction>(narrow->getOperand(0));
    if (!plain(right) || right->getOpcode() != Instruction::LShr || right->isExact())
        return false;
    auto* count = dyn_cast<ConstantInt>(right->getOperand(1));
    if (!count || !count->equalsInt(right->getType()->getIntegerBitWidth() - 1))
        return false;
    if (x != right->getOperand(0)) {
        std::swap(x, y);
        pred = ICmpInst::getSwappedPredicate(pred);
    }
    auto* bound = dyn_cast<ConstantInt>(y);
    bool negative;
    return x == right->getOperand(0) && bound &&
           isSignBitCheck(pred, bound->getValue(), negative) && !negative;
}

// Follow only single-use scalar joins feeding an actual converted test.
// Keep the later projection so the earlier one need not stay live through
// the choice. No projection, check or memory operation changes position.
void shortenProjections(ArrayRef<IndexedAccess> fields, const DominatorTree& dom,
                        const ConditionalInputs& inputs) {
    SmallPtrSet<Value*, 8> indices, seen;
    for (auto& field : fields)
        indices.insert(field.index);
    for (auto& field : fields) {
        auto* cmp = dyn_cast<ICmpInst>(field.index->getCondition());
        if (!plain(cmp) || !cmp->isEquality() || !seen.insert(cmp).second ||
            !llvm::all_of(cmp->users(), [&](User* user) { return indices.contains(user); }))
            continue;
        SmallVector<Value*> pending{cmp->getOperand(0), cmp->getOperand(1)};
        bool checked = false;
        while (!pending.empty()) {
            auto* op = dyn_cast<Instruction>(pending.pop_back_val());
            if (!plain(op) || !op->hasOneUse() || !seen.insert(op).second)
                continue;
            if (auto* phi = dyn_cast<PHINode>(op)) {
                if (llvm::none_of(phi->blocks(), [&](BasicBlock* pred) {
                        return dom.dominates(phi->getParent(), pred);
                    }))
                    pending.append(phi->op_begin(), phi->op_end());
                continue;
            }
            auto* choice = dyn_cast<SelectInst>(op);
            if (!choice || !choice->getType()->isIntegerTy())
                continue;
            auto* a = dyn_cast<Instruction>(choice->getTrueValue());
            auto* b = dyn_cast<Instruction>(choice->getFalseValue());
            if (!plain(a) || !plain(b) || !(opposite(a, b) || opposite(b, a)))
                continue;
            // Both operands must be stable, even the one the original
            // select would ignore. Check before constructing any new use.
            if (!checked && !stable(cmp, dom, inputs))
                break;
            checked = true;
            bool keepB = dom.dominates(a, b);
            auto* flip = SelectInst::Create(
                choice->getCondition(), ConstantInt::get(choice->getType(), keepB),
                ConstantInt::get(choice->getType(), !keepB), "", choice->getIterator());
            auto* result =
                BinaryOperator::CreateXor(keepB ? b : a, flip, "", choice->getIterator());
            choice->replaceAllUsesWith(result);
            choice->eraseFromParent();
        }
    }
}

// A guard may skip the later access. Never move the arithmetic or any memory
// operation across it. Stop at joins, calls, lifetime changes and unverified
// writes. The converted stores themselves are already ordered and checked.
bool follows(const IndexedAccess& first, const IndexedAccess& next, const DominatorTree& dom,
             const SmallPtrSetImpl<Instruction*>& converted) {
    if (!dom.dominates(first.address, next.index))
        return false;
    auto* block = next.index->getParent();
    auto it = next.index->getIterator();
    for (;;) {
        while (it != block->begin()) {
            auto* op = &*--it;
            if (op == first.index)
                return true;
            if (isa<CallBase>(op) || op->isAtomic() || op->isVolatile() ||
                (op->mayHaveSideEffects() && !converted.contains(op)))
                return false;
        }
        auto* pred = block->getSinglePredecessor();
        if (!pred || !dom.properlyDominates(pred, block))
            return false;
        block = pred;
        it = block->end();
    }
}
} // namespace

std::optional<ConditionalAccess> checkConditionalAccess(llvm::BranchInst& branch,
                                                        const llvm::DominatorTree& dom,
                                                        const ConditionalInputs& inputs) {
    using namespace llvm;
    auto* parent = branch.getParent();
    if (!branch.isConditional() || !branch.getMetadata("ebi.unpredictable") ||
        branch.hasDbgRecords() || parent->isEHPad() || parent->hasAddressTaken() ||
        !dom.isReachableFromEntry(parent) || branch.getSuccessor(0) == branch.getSuccessor(1) ||
        isa<Constant>(branch.getCondition()))
        return {};
    ConditionalAccess site{&branch};
    auto* a = branch.getSuccessor(0);
    auto* b = branch.getSuccessor(1);
    if (a->getSingleSuccessor() == b)
        site.join = b;
    else if (b->getSingleSuccessor() == a)
        site.join = a;
    Arm yes, no;
    if ((a != site.join && !readArm(*a, *parent, yes)) ||
        (b != site.join && !readArm(*b, *parent, no)) || yes.size() != no.size() ||
        !delivery(site, yes, no, dom))
        return {};

    bool fields = yes.empty() || (yes.size() > 1 && isa<LoadInst>(yes.front()));
    if (!inputs.selected(branch, fields))
        return {};
    bool distinct = yes.empty();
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
    if (!distinct || !stable(branch.getCondition(), dom, inputs, fields))
        return {};
    return site;
}

void simplifyConditionalAddresses(llvm::ArrayRef<llvm::WeakVH> accesses,
                                  const llvm::DominatorTree& dom, const ConditionalInputs& inputs) {
    using namespace llvm;
    SmallVector<IndexedAccess> fields;
    SmallPtrSet<Instruction*, 8> converted;
    for (auto& handle : accesses) {
        auto* op = dyn_cast_or_null<Instruction>(handle);
        if (!op)
            continue;
        if (auto field = indexed(op)) {
            fields.push_back(*field);
            converted.insert(op);
        }
    }
    shortenProjections(fields, dom, inputs);
    if (fields.size() < 2)
        return;

    // LLVM may already have selected fields feeding the stored values.
    // Follow the actual data dependencies, without authorizing a branch.
    const auto marked = fields.size();
    SmallPtrSet<Instruction*, 8> included;
    for (size_t i = 0; i < marked; ++i) {
        auto field = fields[i];
        auto* store = dyn_cast<StoreInst>(field.access);
        if (!store || !inputs.defined(*field.address->getPointerOperand()))
            continue;
        SmallVector<Value*> pending{store->getValueOperand()};
        SmallPtrSet<Instruction*, 32> seen;
        while (!pending.empty()) {
            auto* op = dyn_cast<Instruction>(pending.pop_back_val());
            if (!op || !seen.insert(op).second || converted.contains(op))
                continue;
            if (isa<LoadInst>(op)) {
                if (auto read = indexed(op);
                    read && field.sameField(*read) && included.insert(op).second)
                    fields.push_back(*read);
            } else if (isa<PHINode, BinaryOperator, CastInst, ICmpInst, SelectInst>(op)) {
                for (auto& operand : op->operands())
                    pending.push_back(operand);
            }
        }
    }

    // Data dependencies can be discovered in reverse program order. Visit
    // dominators first so an index chosen as a source stays live, even when
    // a third access could otherwise build a chain of offsets.
    llvm::erase_if(fields, [&](const auto& field) {
        return !dom.isReachableFromEntry(field.index->getParent());
    });
    dom.updateDFSNumbers();
    llvm::sort(fields, [&](const auto& a, const auto& b) {
        auto* x = a.index->getParent();
        auto* y = b.index->getParent();
        return x == y ? a.index->comesBefore(b.index)
                      : dom.getNode(x)->getDFSNumIn() < dom.getNode(y)->getDFSNumIn();
    });

    SmallPtrSet<SelectInst*, 8> replaced;
    SmallPtrSet<Value*, 8> proved;
    for (auto& next : fields) {
        auto* choice = next.index->getCondition();
        if (replaced.contains(next.index))
            continue;
        for (auto& first : fields) {
            if (first.index == next.index)
                break;
            if (first.index->getCondition() != choice || replaced.contains(first.index) ||
                !first.sameBase(next))
                continue;
            // All four indices fit the nonnegative signed domain of the
            // target index type. Check each order before subtracting.
            bool subtract = next.yes->getValue().ult(first.yes->getValue());
            auto& high = subtract ? first : next;
            auto& low = subtract ? next : first;
            if (high.yes->getValue().ule(low.yes->getValue()) ||
                high.no->getValue().ule(low.no->getValue()))
                continue;
            auto step = high.yes->getValue() - low.yes->getValue();
            if (step != high.no->getValue() - low.no->getValue() ||
                !follows(first, next, dom, converted))
                continue;
            if (!proved.contains(choice) && !stable(choice, dom, inputs))
                break;
            proved.insert(choice);
            auto* delta = ConstantInt::get(choice->getContext(), step);
            auto code = subtract ? Instruction::Sub : Instruction::Add;
            auto* index =
                BinaryOperator::Create(code, first.index, delta, "", next.index->getIterator());
            next.address->setOperand(1, index);
            replaced.insert(next.index);
            break;
        }
    }
    for (auto* old : replaced)
        old->eraseFromParent();
}
} // namespace ebi::aot
