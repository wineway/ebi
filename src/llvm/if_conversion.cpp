#include "if_conversion.hpp"

#include "conditional_access.hpp"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallSet.h>
#include <llvm/Analysis/DomTreeUpdater.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/ProfDataUtils.h>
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
    llvm::Instruction* result{};
    for (const auto& pair : site.pairs) {
        auto* ptr = address(ir, branch->getCondition(), pair);
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(pair.yes)) {
            result = ir.CreateAlignedLoad(load->getType(), ptr, load->getAlign());
            if (pair.base)
                accesses.emplace_back(result);
        } else {
            auto* store = llvm::cast<llvm::StoreInst>(pair.yes);
            auto* write = ir.CreateAlignedStore(store->getValueOperand(), ptr, store->getAlign());
            if (pair.base)
                accesses.emplace_back(write);
        }
    }

    llvm::SmallVector<llvm::DominatorTree::UpdateType, 3> edges;
    if (auto* exit = llvm::dyn_cast<llvm::ReturnInst>(yes->getTerminator())) {
        auto* returned = result ? result : exit->getReturnValue();
        if (returned)
            ir.CreateRet(returned);
        else
            ir.CreateRetVoid();
    } else {
        auto* join = yes->getSingleSuccessor();
        // Update only the paired incoming edges. Other paths, including
        // guard failures sharing this continuation, retain their own values.
        for (auto& phi : join->phis()) {
            auto* incoming = phi.getIncomingValueForBlock(yes);
            if (result && incoming == site.pairs.front().yes)
                incoming = result;
            phi.addIncoming(incoming, parent);
        }
        ir.CreateBr(join);
        edges.push_back({llvm::DominatorTree::Insert, parent, join});
    }
    branch->eraseFromParent();
    edges.push_back({llvm::DominatorTree::Delete, parent, yes});
    edges.push_back({llvm::DominatorTree::Delete, parent, no});
    updater.applyUpdates(edges);
    llvm::DeleteDeadBlocks({yes, no}, &updater, true);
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

namespace {
llvm::Value* predicate(llvm::Instruction& test) {
    if (auto* branch = llvm::dyn_cast<llvm::BranchInst>(&test); branch && branch->isConditional())
        return branch->getCondition();
    if (auto* cases = llvm::dyn_cast<llvm::SwitchInst>(&test))
        return cases->getCondition();
    return nullptr;
}

// Identify the same Boolean in either polarity, including the private ABI's
// one-byte packing. Never walk into just one operand of a combined guard.
llvm::Value* subject(llvm::Value* value) {
    using namespace llvm;
    SmallPtrSet<Value*, 8> seen;
    while (value && seen.insert(value).second) {
        if (auto* phi = dyn_cast<PHINode>(value); phi && phi->getNumIncomingValues() == 1)
            value = phi->getIncomingValue(0);
        else if (auto* pack = dyn_cast<ZExtInst>(value);
                 pack && pack->getSrcTy()->isIntegerTy(1) && pack->getType()->isIntegerTy(8))
            value = pack->getOperand(0);
        else if (auto* unpack = dyn_cast<TruncInst>(value);
                 unpack && unpack->getSrcTy()->isIntegerTy(8) && unpack->getType()->isIntegerTy(1))
            value = unpack->getOperand(0);
        else if (auto* cmp = dyn_cast<ICmpInst>(value);
                 cmp && cmp->isEquality() && cmp->getOperand(0)->getType()->isIntegerTy(1) &&
                 (isa<ConstantInt>(cmp->getOperand(0)) || isa<ConstantInt>(cmp->getOperand(1))))
            value = cmp->getOperand(isa<ConstantInt>(cmp->getOperand(0)));
        else if (auto* op = dyn_cast<BinaryOperator>(value);
                 op && op->getOpcode() == Instruction::Xor && op->getType()->isIntegerTy(1) &&
                 isa<ConstantInt>(op->getOperand(1)))
            value = op->getOperand(0);
        else
            return value;
    }
    return nullptr;
}

struct Origin {
    struct Actual {
        llvm::WeakVH call, entry;
        llvm::WeakTrackingVH operand, value;
    };

    llvm::WeakVH test, owner, original;
    llvm::WeakTrackingVH result;
    llvm::SmallVector<Actual, 2> actuals;
    bool formal;

    Origin(llvm::Instruction* site, llvm::Value* value,
           llvm::SmallPtrSetImpl<llvm::Function*>& callers)
        : test(site), owner(site->getFunction()), original(value), result(value),
          formal(llvm::isa_and_nonnull<llvm::Argument>(value)) {
        using namespace llvm;
        auto* fn = site->getFunction();
        auto* arg = dyn_cast_or_null<Argument>(value);
        if (!arg || arg->getParent() != fn || !fn->hasLocalLinkage() || fn->hasAddressTaken())
            return;
        for (auto* use : fn->users()) {
            auto* call = dyn_cast<CallInst>(use);
            if (!call || call->getCalledFunction() != fn || call->arg_size() != fn->arg_size() ||
                call->getFunction() == fn) {
                actuals.clear();
                return;
            }
            auto* operand = call->getArgOperand(arg->getArgNo());
            callers.insert(call->getFunction());
            actuals.push_back(
                {call, &call->getFunction()->getEntryBlock(), operand, subject(operand)});
        }
    }

    // Dead argument elimination can move the original branch into a new
    // private definition. Require the formal's exact replacement and match
    // each remaining caller by its entry and its actual packed operand.
    bool dispatch(llvm::Function& fn, llvm::Value* choice) const {
        using namespace llvm;
        auto* arg = dyn_cast<Argument>(choice);
        if (actuals.empty() || result != choice || !arg || arg->getParent() != &fn ||
            !fn.hasLocalLinkage() || fn.use_empty() || fn.hasAddressTaken())
            return false;
        for (auto* use : fn.users()) {
            auto* call = dyn_cast<CallInst>(use);
            if (!call || call->getCalledFunction() != &fn || call->arg_size() != fn.arg_size())
                return false;
            auto* operand = call->getArgOperand(arg->getArgNo());
            if (none_of(actuals, [&](const Actual& prior) {
                    return prior.entry == &call->getFunction()->getEntryBlock() &&
                           prior.operand == operand;
                }))
                return false;
        }
        return true;
    }

    bool matches(llvm::Instruction& site, bool existing) const {
        auto* value = subject(predicate(site));
        auto* fn = site.getFunction();
        if (!value || llvm::isa<llvm::Constant>(value))
            return false;
        if (test == &site) {
            if (!formal)
                return owner == fn && subject(result) == value;
            if (owner && (owner != fn || original != value))
                return false;
            return actuals.empty() ? owner == fn : dispatch(*fn, value);
        }

        // A new test must come from a consumed direct call. If several
        // calls shared the caller, they must agree on this Boolean.
        if (existing)
            return false;
        bool bound = false;
        for (const auto& prior : actuals) {
            if (prior.entry != &fn->getEntryBlock())
                continue;
            if (prior.call || subject(prior.value) != value)
                return false;
            bound = true;
        }
        return bound;
    }
};
} // namespace

llvm::Instruction* ConditionalInputs::Decision::current() const {
    auto* site = llvm::dyn_cast_or_null<llvm::Instruction>(test);
    return site && site->getFunction() == owner && input && predicate(*site) == input ? site
                                                                                      : nullptr;
}

// This private token is issued by checked Ebi lowering. A serialized IR
// annotation or a generic LLVM predictability hint cannot supply it.
void ConditionalInputs::mark(llvm::Instruction& decision) {
    if (!token)
        token = llvm::MDNode::getDistinct(decision.getContext(), {});
    decision.setMetadata("ebi.unpredictable", token);
    decisions.push_back({&decision, decision.getFunction(), predicate(decision)});
}

// LLVM may retain the annotation on a branch while changing its condition,
// for example when merging two adjacent guards. Use a private ID for each
// decision during the pipeline and independently track its SSA result.
void ConditionalInputs::optimize(llvm::Module& module, llvm::function_ref<void()> pipeline) {
    using namespace llvm;
    if (empty())
        return pipeline();

    DenseMap<MDNode*, Origin> origins;
    SmallPtrSet<Function*, 8> callers;
    for (const auto& decision : decisions) {
        auto* test = decision.current();
        if (!test || test->getMetadata("ebi.unpredictable") != token)
            continue;
        auto* id = MDNode::getDistinct(module.getContext(), {});
        test->setMetadata("ebi.unpredictable", id);
        origins.try_emplace(id, test, subject(decision.input), callers);
    }

    // An inlined copy can only introduce a new test at a consumed
    // call. An existing unrelated branch must never inherit its authority.
    SmallVector<WeakVH> oldTests;
    for (auto* caller : callers)
        for (auto& block : *caller)
            oldTests.emplace_back(block.getTerminator());

    decisions.clear();
    pipeline();

    SmallPtrSet<Value*, 16> existing;
    for (const auto& test : oldTests)
        if (test)
            existing.insert(test);

    for (auto& fn : module)
        for (auto& inst : instructions(fn)) {
            if (!inst.hasMetadata())
                continue;
            auto it = origins.find(inst.getMetadata("ebi.unpredictable"));
            if (it == origins.end())
                continue;
            inst.setMetadata("ebi.unpredictable", token);
            if (it->second.matches(inst, existing.contains(&inst)))
                decisions.push_back({&inst, &fn, predicate(inst)});
        }
}

bool ConditionalInputs::selected(const llvm::BranchInst& branch) const {
    if (!token || branch.getMetadata("ebi.unpredictable") != token ||
        llvm::none_of(decisions, [&](const auto& item) { return item.current() == &branch; }))
        return false;
    llvm::SmallVector<std::pair<unsigned, llvm::MDNode*>, 2> metadata;
    branch.getAllMetadata(metadata);
    for (auto [kind, node] : metadata) {
        if (kind == branch.getContext().getMDKindID("ebi.unpredictable"))
            continue;
        // Frequencies describe the removed branch. Profile counters remain
        // real operations in the arms and must still pass the effect check.
        if (kind != llvm::LLVMContext::MD_prof || !llvm::hasValidBranchWeightMD(branch))
            return false;
    }
    return true;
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
        if (cloned && cloned->getFunction() == mapping.lookup(original->getFunction()))
            copy.mark(*cloned);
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
