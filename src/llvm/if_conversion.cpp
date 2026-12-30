#include "if_conversion.hpp"

#include "conditional_access.hpp"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallSet.h>
#include <llvm/Analysis/DomTreeUpdater.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>

namespace ebi::aot {
namespace {
llvm::Value* address(llvm::IRBuilder<>& ir, llvm::Value* choice, const AccessPair& pair) {
    if (pair.selected)
        return pair.selected;
    auto* yes = llvm::getLoadStorePointerOperand(pair.yes);
    auto* no = llvm::getLoadStorePointerOperand(pair.no);
    if (!pair.base)
        return ir.CreateSelect(choice, yes, no);

    // Both offsets belong to the original arms. Select before computing
    // the address so the unchosen GEP is never evaluated.
    auto* gep = llvm::cast<llvm::GetElementPtrInst>(yes == pair.base ? no : yes);
    auto* offset = ir.CreateSelect(choice, pair.yesIndex, pair.noIndex);
    return ir.CreateGEP(gep->getSourceElementType(), pair.base, offset, "", gep->getNoWrapFlags());
}

void convert(const ConditionalAccess& site, llvm::DomTreeUpdater& updater,
             llvm::SmallVectorImpl<llvm::WeakVH>& accesses) {
    auto* branch = site.branch;
    auto* parent = branch->getParent();
    auto* yes = branch->getSuccessor(0);
    auto* no = branch->getSuccessor(1);
    llvm::IRBuilder<> ir(branch);
    llvm::DenseMap<llvm::Value*, llvm::Value*> reads;
    for (const auto& pair : site.pairs) {
        auto* ptr = address(ir, branch->getCondition(), pair);
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(pair.yes)) {
            auto* result = ir.CreateAlignedLoad(load->getType(), ptr, load->getAlign());
            reads[pair.yes] = reads[pair.no] = result;
            if (pair.base)
                accesses.emplace_back(result);
        } else {
            auto* store = llvm::cast<llvm::StoreInst>(pair.yes);
            auto* write = ir.CreateAlignedStore(store->getValueOperand(), ptr, store->getAlign());
            if (pair.base)
                accesses.emplace_back(write);
        }
    }

    auto mapped = [&](llvm::Value* value) {
        auto* result = reads.lookup(value);
        return result ? result : value;
    };
    llvm::SmallVector<llvm::DominatorTree::UpdateType, 3> edges;
    if (auto* join = site.join) {
        bool direct = yes == join || no == join;
        for (auto& phi : join->phis()) {
            auto* x = mapped(phi.getIncomingValueForBlock(yes == join ? parent : yes));
            auto* y = mapped(phi.getIncomingValueForBlock(no == join ? parent : no));
            auto* incoming = x == y ? x : ir.CreateSelect(branch->getCondition(), x, y);
            if (direct)
                phi.setIncomingValueForBlock(parent, incoming);
            else
                phi.addIncoming(incoming, parent);
        }
        ir.CreateBr(join);
        if (!direct)
            edges.push_back({llvm::DominatorTree::Insert, parent, join});
    } else {
        auto* exit = llvm::cast<llvm::ReturnInst>(yes->getTerminator());
        if (auto* returned = exit->getReturnValue())
            ir.CreateRet(mapped(returned));
        else
            ir.CreateRetVoid();
    }
    branch->eraseFromParent();
    llvm::SmallVector<llvm::BasicBlock*, 2> dead;
    for (auto* arm : {yes, no})
        if (arm != site.join) {
            edges.push_back({llvm::DominatorTree::Delete, parent, arm});
            dead.push_back(arm);
        }
    updater.applyUpdates(edges);
    llvm::DeleteDeadBlocks(dead, &updater, true);
}

// A field proof covers the physical scalar, never a byte in its padding
// or a wider load spanning two initialized fields.
std::optional<unsigned> field(llvm::StructType* type, const llvm::DataLayout& data,
                              const llvm::Value* index, const llvm::Type* scalar) {
    auto* offset = llvm::dyn_cast_or_null<llvm::ConstantInt>(index);
    if (index && (!offset || offset->isNegative() || offset->getBitWidth() > 64))
        return {};
    auto bytes = offset ? offset->getZExtValue() : 0;
    auto* layout = data.getStructLayout(type);
    if (bytes >= layout->getSizeInBytes())
        return {};
    auto i = layout->getElementContainingOffset(bytes);
    if (layout->getElementOffset(i) != bytes || type->getElementType(i) != scalar)
        return {};
    return i;
}

bool beforeWrites(const llvm::LoadInst& load) {
    auto* block = load.getParent();
    llvm::SmallPtrSet<const llvm::BasicBlock*, 8> seen;
    while (block && seen.insert(block).second) {
        for (const auto& inst : *block) {
            if (&inst == &load)
                break;
            if (llvm::isa<llvm::CallBase>(inst) || inst.mayWriteToMemory())
                return false;
        }
        if (block->isEntryBlock())
            return true;
        block = block->getSinglePredecessor();
    }
    return false;
}

// Recheck each private argument against the actual optimized caller.
// Every local object must have a full dominating copy from checked host
// fields. Only this call may update it later, under the original typed
// parameter contract. Follow aliases through reads and simultaneous PHIs.
bool initialized(const llvm::AllocaInst& slot, const llvm::CallInst& call,
                 const llvm::Value* actual, llvm::StructType* type, const ConditionalInputs& inputs,
                 const llvm::DominatorTree& tree) {
    using namespace llvm;
    if (slot.getAllocatedType() != type || !slot.isStaticAlloca() || slot.isArrayAllocation())
        return false;
    SmallSet<unsigned, 8> fields;
    SmallPtrSet<const Value*, 16> seen;
    SmallVector<const Value*> pending{&slot};
    while (!pending.empty()) {
        auto* ptr = pending.pop_back_val();
        if (!seen.insert(ptr).second)
            continue;
        for (auto* use : ptr->users()) {
            if ((use == &call && ptr == actual) || isa<LoadInst>(use))
                continue;
            if (isa<PHINode, GetElementPtrInst>(use)) {
                pending.push_back(use);
                continue;
            }
            auto* store = dyn_cast<StoreInst>(use);
            if (!store || !store->isSimple() || store->getPointerOperand() != ptr ||
                !tree.dominates(store, &call))
                return false;
            auto* source = dyn_cast<LoadInst>(store->getValueOperand());
            if (!source || !inputs.defined(*source))
                return false;
            if (auto* from = dyn_cast<GetElementPtrInst>(source->getPointerOperand());
                from && !from->hasAllConstantIndices())
                return false;
            auto* gep = dyn_cast<GetElementPtrInst>(ptr);
            if (ptr != &slot &&
                (!gep || gep->getPointerOperand() != &slot ||
                 !gep->getSourceElementType()->isIntegerTy(8) || gep->getNumIndices() != 1))
                return false;
            auto number = field(type, slot.getDataLayout(), gep ? gep->getOperand(1) : nullptr,
                                source->getType());
            if (!number || !fields.insert(*number).second)
                return false;
        }
    }
    return fields.size() == type->getNumElements();
}

bool checkedCallers(llvm::Argument& arg, llvm::StructType* type, const ConditionalInputs& inputs) {
    using namespace llvm;
    auto* fn = arg.getParent();
    if (fn->use_empty() || fn->hasAddressTaken())
        return false;
    for (auto* use : fn->users()) {
        auto* call = dyn_cast<CallInst>(use);
        if (!call || call->getCalledFunction() != fn || call->getFunction()->hasLocalLinkage() ||
            call->arg_size() != fn->arg_size())
            return false;
        auto* actual = call->getArgOperand(arg.getArgNo());
        if (std::count(call->arg_begin(), call->arg_end(), actual) != 1)
            return false;
        DominatorTree tree(*call->getFunction());
        SmallVector<const Value*> pending{actual};
        SmallPtrSet<const Value*, 8> seen;
        bool found = false;
        while (!pending.empty()) {
            auto* value = pending.pop_back_val();
            if (!seen.insert(value).second)
                continue;
            if (auto* phi = dyn_cast<PHINode>(value)) {
                for (auto& incoming : phi->incoming_values())
                    pending.push_back(incoming.get());
                continue;
            }
            auto* slot = dyn_cast<AllocaInst>(value);
            if (!slot || !initialized(*slot, *call, actual, type, inputs, tree))
                return false;
            found = true;
        }
        if (!found)
            return false;
    }
    return true;
}
} // namespace

// A local result can feed the marked comparison through a promoted field.
// Identify the exact enclosing slot and member before any inlining.
FieldSource::FieldSource(llvm::Value* value) {
    using namespace llvm;
    auto* load = dyn_cast_or_null<LoadInst>(value);
    if (!load || !load->isSimple() || load->hasMetadata() || load->isUsedByMetadata())
        return;
    auto* ptr = load->getPointerOperand();
    auto* gep = dyn_cast<GetElementPtrInst>(ptr);
    auto* local = dyn_cast<AllocaInst>(gep ? gep->getPointerOperand() : ptr);
    if (!local || !local->isStaticAlloca() || local->isArrayAllocation() ||
        local->getAddressSpace() || !isa<StructType>(local->getAllocatedType()) ||
        local->getAllocatedType()->isScalableTy())
        return;
    slot = local;
    auto* type = cast<StructType>(local->getAllocatedType());
    if (!gep || gep->getSourceElementType() != type) {
        index = member(ptr, load->getType());
        return;
    }
    // Checked lowering names a struct member. The optimizer can spell
    // the same address with a byte GEP, checked below against its layout.
    if (gep->getNumIndices() != 2 || gep->hasMetadata() || !isa<ConstantInt>(gep->getOperand(1)) ||
        !cast<ConstantInt>(gep->getOperand(1))->isZero())
        return;
    auto* number = dyn_cast<ConstantInt>(gep->getOperand(2));
    if (!number || !number->getType()->isIntegerTy(32))
        return;
    auto i = static_cast<unsigned>(number->getZExtValue());
    if (i < type->getNumElements() && type->getElementType(i) == load->getType())
        index = i;
}

std::optional<unsigned> FieldSource::member(llvm::Value* ptr, llvm::Type* scalar) const {
    using namespace llvm;
    auto* local = dyn_cast_or_null<AllocaInst>(slot);
    if (!local || !isa<StructType>(local->getAllocatedType()) ||
        local->getAllocatedType()->isScalableTy() || !scalar->isIntegerTy())
        return {};
    auto& layout = local->getDataLayout();
    auto* gep = dyn_cast<GetElementPtrInst>(ptr);
    if (ptr != local &&
        (!gep || gep->getPointerOperand() != local || gep->hasMetadata() ||
         !gep->getSourceElementType()->isIntegerTy(8) || gep->getNumIndices() != 1 ||
         !gep->getOperand(1)->getType()->isIntegerTy(layout.getIndexSizeInBits(0))))
        return {};
    return field(cast<StructType>(local->getAllocatedType()), layout,
                 gep ? gep->getOperand(1) : nullptr, scalar);
}

// Inspect the complete use list, including sibling fields. No address may
// escape or name padding, straddle fields, or end the lifetime. The PHI
// and store execute together, so this also holds on a loop backedge.
llvm::PHINode* FieldSource::stored(llvm::LoadInst& load, const llvm::DominatorTree& dom) const {
    using namespace llvm;
    if (!index || !load.isSimple() || load.hasMetadata() ||
        member(load.getPointerOperand(), load.getType()) != index)
        return nullptr;
    SmallVector<Value*> addresses{slot};
    PHINode* source = nullptr;
    while (!addresses.empty()) {
        auto* ptr = addresses.pop_back_val();
        if (ptr->isUsedByMetadata())
            return nullptr;
        for (auto* user : ptr->users()) {
            if (ptr == slot && isa<GetElementPtrInst>(user)) {
                addresses.push_back(user);
                continue;
            }
            auto* op = dyn_cast<Instruction>(user);
            if (!op || !isa<LoadInst, StoreInst>(op) || op->hasMetadata() || op->isAtomic() ||
                op->isVolatile() || getLoadStorePointerOperand(op) != ptr)
                return nullptr;
            auto actual = member(ptr, getLoadStoreType(op));
            if (!actual)
                return nullptr;
            auto* store = dyn_cast<StoreInst>(op);
            if (!store || actual != index)
                continue;
            if (source || !dom.dominates(store, &load))
                return nullptr;
            source = dyn_cast<PHINode>(store->getValueOperand());
            if (!source || source->getParent() != store->getParent() ||
                source->getType() != load.getType())
                return nullptr;
        }
    }
    return source;
}

llvm::Argument* ConditionalInputs::Input::current() const {
    auto* arg = llvm::dyn_cast_or_null<llvm::Argument>(argument);
    if (!arg || !owner || arg->getParent() != owner || arg->getArgNo() != position ||
        arg->getParent()->hasLocalLinkage() != local)
        return nullptr;
    return arg;
}

void ConditionalInputs::note(llvm::Argument& argument, llvm::StructType* fields) {
    auto* fn = argument.getParent();
    inputs.push_back({fn, &argument, argument.getArgNo(), fn->hasLocalLinkage(), fields});
}

std::unique_ptr<llvm::Module> ConditionalInputs::clone(const llvm::Module& module,
                                                       ConditionalInputs& copy) const {
    llvm::ValueToValueMapTy mapping;
    auto result = llvm::CloneModule(module, mapping);
    // Lowering can move an intact definition into its final module.
    // Copy only a surviving formal and its exact definition, using the
    // same LLVM clone map as the body rather than a name or signature.
    for (const auto& input : inputs) {
        auto* arg = input.current();
        if (!arg || arg->getParent()->getParent() != &module)
            continue;
        auto* cloned = llvm::dyn_cast_or_null<llvm::Argument>(mapping.lookup(arg));
        if (cloned && cloned->getParent() == mapping.lookup(arg->getParent()))
            copy.note(*cloned, input.fields);
    }
    for (const auto& decision : decisions) {
        auto* original = decision.current();
        if (!original || original->getModule() != &module ||
            original->getMetadata("ebi.unpredictable") != token)
            continue;
        auto* cloned = llvm::dyn_cast_or_null<llvm::Instruction>(mapping.lookup(original));
        if (!cloned || cloned->getFunction() != mapping.lookup(original->getFunction()))
            continue;
        copy.mark(*cloned);
        if (decision.limit) {
            auto& mapped = copy.decisions.back();
            mapped.field = mapping.lookup(decision.field);
            mapped.limit = decision.limit;
            mapped.relation = decision.relation;
        }
    }
    return result;
}

bool ConditionalInputs::defined(const llvm::Value& value) const {
    auto* load = llvm::dyn_cast<llvm::LoadInst>(&value);
    auto* address = load ? load->getPointerOperand() : &value;
    auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
    if (load && (!load->isSimple() || load->hasMetadata() || !beforeWrites(*load)))
        return false;
    if (gep && (!load || !gep->getSourceElementType()->isIntegerTy(8) || gep->getNumIndices() != 1))
        return false;
    auto* base = gep ? gep->getPointerOperand() : address;
    for (const auto& input : inputs) {
        auto* arg = input.current();
        if (arg != base)
            continue;
        if (!input.fields)
            return !load && !input.local && value.getType()->isIntegerTy();
        if (input.local && !checkedCallers(*arg, input.fields, *this))
            return false;
        if (!load)
            return true;
        auto matches = [&](const llvm::Value* index) {
            return field(input.fields, load->getDataLayout(), index, load->getType()).has_value();
        };
        auto* index = gep ? gep->getOperand(1) : nullptr;
        if (auto* select = llvm::dyn_cast_or_null<llvm::SelectInst>(index))
            return matches(select->getTrueValue()) && matches(select->getFalseValue());
        return matches(index);
    }
    return false;
}

// Check every path to a borrowed read, including the suffix of the
// initial block if a backedge can revisit it. Even a write through an
// unrelated argument might alias this storage.
static bool untouched(const llvm::Instruction& use) {
    using namespace llvm;
    SmallVector<const BasicBlock*> pending;
    SmallPtrSet<const BasicBlock*, 16> seen;
    auto prefix = [&](const BasicBlock& block, const Instruction* stop) {
        if (block.isEHPad() || block.hasAddressTaken())
            return false;
        for (auto& op : block) {
            if (&op == stop)
                break;
            if (isa<CallBase>(op) || op.mayWriteToMemory() || op.isAtomic() || op.isVolatile())
                return false;
        }
        append_range(pending, predecessors(&block));
        return true;
    };
    if (!prefix(*use.getParent(), &use))
        return false;
    while (!pending.empty()) {
        auto* block = pending.pop_back_val();
        if (seen.insert(block).second && !prefix(*block, nullptr))
            return false;
    }
    return true;
}

// This proof concerns only input fields used in a multi-field decision.
// The checked host argument supplies initialization. Read-only attributes
// alone would say nothing about padding or the original object.
bool ConditionalInputs::borrowed(const llvm::LoadInst& load) const {
    using namespace llvm;
    if (!load.isSimple() || load.hasMetadata() || load.getAlign() != Align(1) || !untouched(load))
        return false;
    auto& layout = load.getDataLayout();
    auto matches = [&](const Value* address) {
        auto* gep = dyn_cast<GetElementPtrInst>(address);
        if (gep && (gep->hasMetadata() || !gep->getSourceElementType()->isIntegerTy(8) ||
                    gep->getNumIndices() != 1 ||
                    !gep->getOperand(1)->getType()->isIntegerTy(layout.getIndexSizeInBits(0))))
            return false;
        auto* arg = dyn_cast<Argument>(gep ? gep->getPointerOperand() : address);
        if (!arg || arg->getType()->getPointerAddressSpace() != 0)
            return false;
        auto host = [&](const Value* actual) {
            for (auto& input : inputs) {
                if (input.local || !input.fields || input.current() != actual)
                    continue;
                auto valid = [&](const Value* offset) {
                    return field(input.fields, layout, offset, load.getType()).has_value();
                };
                auto* index = gep ? gep->getOperand(1) : nullptr;
                if (auto* select = dyn_cast_or_null<SelectInst>(index))
                    return !select->hasMetadata() && valid(select->getTrueValue()) &&
                           valid(select->getFalseValue());
                return valid(index);
            }
            return false;
        };
        auto* fn = arg->getParent();
        if (!fn->hasLocalLinkage())
            return host(arg);
        if (fn->hasAddressTaken() || fn->use_empty() || !arg->hasNoCaptureAttr() ||
            !arg->hasAttribute(Attribute::ReadOnly))
            return false;
        for (auto* user : fn->users()) {
            auto* call = dyn_cast<CallInst>(user);
            if (!call || call->getCalledFunction() != fn || call->arg_size() != fn->arg_size() ||
                call->getModule() != fn->getParent() || !untouched(*call) ||
                !host(call->getArgOperand(arg->getArgNo())))
                return false;
        }
        return true;
    };
    auto* address = load.getPointerOperand();
    if (auto* select = dyn_cast<SelectInst>(address))
        return !select->hasMetadata() && matches(select->getTrueValue()) &&
               matches(select->getFalseValue());
    return matches(address);
}

bool convertConditionalAccesses(llvm::Module& module, const ConditionalInputs& inputs,
                                llvm::function_ref<bool(const llvm::Function&)> skip) {
    if (inputs.empty())
        return false;
    bool changed = false;
    for (auto& fn : module) {
        if (fn.isDeclaration() || fn.hasPersonalityFn() || fn.hasGC() || (skip && skip(fn)))
            continue;
        // The only blocks removed are terminal arms with an unconditional
        // jump or return. Conditional terminators remain valid until visited.
        llvm::SmallVector<llvm::BranchInst*, 8> branches;
        for (auto& block : fn)
            if (auto* branch = llvm::dyn_cast<llvm::BranchInst>(block.getTerminator());
                branch && branch->isConditional())
                branches.push_back(branch);
        if (branches.empty())
            continue;
        llvm::DominatorTree tree(fn);
        llvm::DomTreeUpdater updater(tree, llvm::DomTreeUpdater::UpdateStrategy::Eager);
        llvm::SmallVector<llvm::WeakVH, 8> accesses;
        for (auto* branch : branches)
            if (auto site = checkConditionalAccess(*branch, tree, inputs)) {
                convert(*site, updater, accesses);
                changed = true;
            }
        // Preserve the original SSA witnesses until every decision has
        // been checked. Nested conversions may erase an earlier access.
        if (!accesses.empty())
            simplifyConditionalAddresses(accesses, tree, inputs);
    }
    return changed;
}
} // namespace ebi::aot
