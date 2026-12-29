#include "record_reuse_ir.hpp"

#include "ebi/layout.hpp"
#include "frame_audit.hpp"
#include "integer_domain.hpp"
#include "lower.hpp"
#include "record_reuse_ir_detail.hpp"

#include <llvm/ADT/SCCIterator.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>

#include <algorithm>

namespace ebi::aot {
namespace record_ir {
// The source work bound cannot describe arbitrary helpers introduced by
// lowering. Check the entire emitted graph, including error continuations.
// This check applies before optimization. Machine code has its own audit.
class ClosedCalls {
    std::map<const IR*, bool> checked;

public:
    // Only bodies with a freshly checked counter and acyclic turn qualify.
    llvm::SmallPtrSet<const IR*, 8> countdowns;
    bool operator()(const IR& root) {
        std::vector<std::pair<const IR*, bool>> todo{{&root, false}};
        while (!todo.empty()) {
            auto [fn, done] = todo.back();
            todo.pop_back();
            if (done) {
                checked.at(fn) = true;
                continue;
            }
            auto [it, fresh] = checked.emplace(fn, false);
            if (!fresh) {
                if (!it->second) // active cycle or a previously failed proof
                    return false;
                continue;
            }
            if (fn->isDeclarationForLinker() || !fn->doesNotThrow() || fn->hasGC() ||
                fn->hasPersonalityFn() || fn->isVarArg())
                return false;
            if (!countdowns.contains(fn))
                for (auto scc = llvm::scc_begin(fn); !scc.isAtEnd(); ++scc)
                    if (scc.hasCycle())
                        return false;
            todo.emplace_back(fn, true);
            for (const auto& instruction : llvm::instructions(fn)) {
                if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                    slot && !slot->isStaticAlloca())
                    return false;
                if (!llvm::isa<llvm::CallBase>(instruction))
                    continue;
                auto* call = llvm::dyn_cast<Call>(&instruction);
                auto* target = call ? call->getCalledFunction() : nullptr;
                if (!target || call->hasOperandBundles() ||
                    call->getCallingConv() != target->getCallingConv())
                    return false;
                if (inlineStackOperation(*target))
                    continue;
                if (!target->isDSOLocal() || target->isInterposable())
                    return false;
                todo.emplace_back(target, false);
            }
        }
        return true;
    }
};

// The pre-optimization emitter uses a two-index GEP even for the first
// field. A singleton loop PHI retains the incoming pointer. A real loop
// or a join needs stronger evidence.
std::optional<unsigned> field(const Value* address, const Value* base, const Struct* type) {
    auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
    if (!gep || gep->getSourceElementType() != type || gep->getNumIndices() != 2 ||
        !gep->hasAllConstantIndices() ||
        !llvm::cast<llvm::ConstantInt>(gep->getOperand(1))->isZero())
        return {};
    auto* root = gep->getPointerOperand();
    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(root); phi && phi->getNumIncomingValues() == 1)
        root = phi->getIncomingValue(0);
    auto index = llvm::cast<llvm::ConstantInt>(gep->getOperand(2))->getLimitedValue();
    if (root != base || index >= type->getNumElements())
        return {};
    return static_cast<unsigned>(index);
}

bool matches(const llvm::AllocaInst& slot, Struct* type, const Ty& recordType) {
    if (!type || !slot.isStaticAlloca() || slot.isArrayAllocation() ||
        slot.getAllocatedType() != type || !flatIntegerRecord(recordType))
        return false;
    const auto& data = slot.getModule()->getDataLayout();
    auto layout = solveLayout(recordType, layoutAbi(data.getPointerSizeInBits()), recordType->loc);
    auto* physical = data.getStructLayout(type);
    if (type->getNumElements() != layout.offsets.size() ||
        slot.getAlign().value() < layout.alignment ||
        physical->getAlignment().value() != layout.alignment ||
        physical->getSizeInBytes().getFixedValue() != layout.size)
        return false;
    for (unsigned i = 0; i < type->getNumElements(); ++i) {
        const auto& stored = recordType->layout->fieldStorage.at(i);
        if (!type->getElementType(i)->isIntegerTy(integerStorage(stored, stored->loc).width) ||
            physical->getElementOffset(i).getFixedValue() != layout.offsets[i].second)
            return false;
    }
    return true;
}

bool zero(const Value* value) {
    auto* integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
    return integer && integer->isZero();
}

// A status-producing call only initializes its output on the true edge.
const llvm::BranchInst* guard(const Call& call) {
    auto* cmp = llvm::dyn_cast_or_null<llvm::ICmpInst>(call.getNextNode());
    auto* br = llvm::dyn_cast<llvm::BranchInst>(call.getParent()->getTerminator());
    if (!cmp || cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ || cmp->getOperand(0) != &call ||
        !zero(cmp->getOperand(1)) || !br || !br->isConditional() || br->getCondition() != cmp ||
        br->getSuccessor(0)->getSinglePredecessor() != call.getParent())
        return nullptr;
    return br;
}

bool writes(const Store& store, const Value& dest, Struct* type, unsigned pos) {
    return store.isSimple() && field(store.getPointerOperand(), &dest, type) == pos &&
           store.getValueOperand()->getType() == type->getElementType(pos);
}

bool CommitPaths::add(llvm::ArrayRef<Store*> group) {
    if (group.empty() || !written.insert(group.front()->getParent()).second)
        return false;
    // All possibly failing work and old reads, including swaps, must
    // precede the first write. No branch or call may split the commit.
    const llvm::Instruction* next = group.front();
    for (auto* store : group) {
        while (llvm::isa_and_nonnull<llvm::GetElementPtrInst>(next))
            next = next->getNextNode();
        if (next != store || !permitted.insert(store).second)
            return false;
        next = next->getNextNode();
    }
    auto* ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(next);
    return ret && zero(ret->getReturnValue());
}

bool CommitPaths::complete(const IR& fn, const Call* forward) const {
    for (const auto& inst : llvm::instructions(fn)) {
        if (auto* store = llvm::dyn_cast<Store>(&inst); store && !permitted.contains(store))
            return false;
        auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&inst);
        if (!ret)
            continue;
        if (auto* status = llvm::dyn_cast<llvm::ConstantInt>(ret->getReturnValue())) {
            if (status->isZero() != written.contains(ret->getParent()))
                return false;
        } else {
            auto* call = llvm::dyn_cast<Call>(ret->getReturnValue());
            if (forward && call == forward && call->getNextNode() == ret)
                continue;
            auto* test = call ? guard(*call) : nullptr;
            if (!test || test->getSuccessor(1) != ret->getParent() ||
                ret->getParent()->getSinglePredecessor() != test->getParent())
                return false;
        }
    }
    return true;
}

// Validate each complete success path using actual SSA operands. Even a
// well-typed store of an equal-width neighbor cannot justify omitting a field.
bool checkCommits(const IR& fn, Struct* type, const Groups& groups, const RecordReuseSite* update,
                  bool local, llvm::ArrayRef<const Store*> scratch) {
    auto* dest = fn.getArg(0);
    auto* input = update && !local ? fn.getArg(1 + update->input) : nullptr;
    if (groups.empty() || !dest->getType()->isPointerTy() ||
        (update && !update->writes.empty() && *update->writes.rbegin() >= type->getNumElements()))
        return false;
    CommitPaths paths;
    paths.permitted.insert(scratch.begin(), scratch.end());
    for (const auto& group : groups) {
        if (!paths.add(group))
            return false;
        auto it = group.begin();
        for (unsigned i = 0; i < type->getNumElements(); ++i) {
            bool inherit = update && !update->writes.contains(i);
            if (local && inherit)
                continue;
            if (it == group.end())
                return false;
            const auto* store = *it++;
            if (store->getFunction() != &fn || !writes(*store, *dest, type, i))
                return false;
            if (inherit) {
                auto* load = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
                if (!load || !load->isSimple() ||
                    field(load->getPointerOperand(), input, type) != i)
                    return false;
            }
        }
        if (it != group.end())
            return false;
    }
    return paths.complete(fn);
}

bool directAccess(const Value& root, const Value* ptr, const llvm::User* use, Struct* type,
                  Accept accept) {
    if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(use);
        cmp && cmp->isEquality() && llvm::isa<llvm::ConstantPointerNull>(cmp->getOperand(1)))
        return true;
    if (auto* call = llvm::dyn_cast<Call>(use))
        return accept(call, ptr);
    auto pos = field(use, &root, type);
    if (!pos)
        return false;
    for (auto* op : use->users()) {
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(op)) {
            if (!load->isSimple() || load->getType() != type->getElementType(*pos) ||
                !accept(load, ptr))
                return false;
        } else if (auto* store = llvm::dyn_cast<Store>(op)) {
            if (store->getPointerOperand() != use || !accept(store, ptr))
                return false;
        } else
            return false;
    }
    return true;
}

// A record pointer has a deliberately small set of uses. No storing the
// address, pointer arithmetic into padding, opaque calls, or loop backedges.
bool accesses(const Value& root, Struct* type, Accept accept) {
    std::vector<const Value*> pending{&root};
    while (!pending.empty()) {
        auto* ptr = pending.back();
        pending.pop_back();
        for (auto* use : ptr->users()) {
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(use);
                phi && phi->getNumIncomingValues() == 1) {
                pending.push_back(phi);
                continue;
            }
            if (!directAccess(root, ptr, use, type, accept))
                return false;
        }
    }
    return true;
}

// Follow a read through other direct helpers. Neither a saved address nor
// a second writer qualifies as a read, even across a forwarding call.
bool reader(const Call& call, const Value* slot, Struct* type) {
    std::vector<std::pair<const Call*, const Value*>> pending{{&call, slot}};
    std::set<const Value*> visited;
    while (!pending.empty()) {
        auto [use, ptr] = pending.back();
        pending.pop_back();
        auto* target = use->getCalledFunction();
        if (!target || target->isDeclarationForLinker() || use->isTailCall() || use->arg_empty() ||
            use->getArgOperand(0) == ptr || target->arg_size() != use->arg_size())
            return false;
        for (unsigned i = 1; i < use->arg_size(); ++i) {
            auto* input = target->getArg(i);
            if (use->getArgOperand(i) != ptr || !visited.insert(input).second)
                continue;
            if (!accesses(*input, type, [&](const llvm::Instruction* op, const Value* alias) {
                    if (auto* child = llvm::dyn_cast<Call>(op))
                        pending.emplace_back(child, alias);
                    return llvm::isa<Call, llvm::LoadInst>(op);
                }))
                return false;
        }
    }
    return true;
}

using Uses = llvm::SmallPtrSet<const llvm::Instruction*, 16>;

// ClosedCalls has already rejected every reachable cycle. In the ordinary
// body even one later use of the old address is forbidden. A local writer
// permits later uses only under its own success edge. Stop at a checked
// successor writer of this slot: its own walk covers the rest by transitivity.
bool ordered(const Call& call, const llvm::BasicBlock* success, const llvm::DominatorTree& dom,
             const Uses& uses, const std::set<const Call*>& selected) {
    if (!success &&
        llvm::all_of(uses, [&](auto* op) { return op == &call || dom.dominates(op, &call); }))
        return true;
    for (auto* op = call.getNextNode(); op; op = op->getNextNode())
        if (uses.contains(op))
            return false;
    llvm::SmallPtrSet<const llvm::BasicBlock*, 16> seen;
    auto pending = llvm::to_vector(llvm::successors(call.getParent()));
    while (!pending.empty()) {
        auto* block = pending.pop_back_val();
        if (!seen.insert(block).second)
            continue;
        bool nextWriter = false;
        for (const auto& op : *block)
            if (uses.contains(&op)) {
                if (!success || !dom.dominates(success, block))
                    return false;
                if (selected.contains(llvm::dyn_cast<Call>(&op))) {
                    nextWriter = true;
                    break;
                }
            }
        if (!nextWriter)
            llvm::append_range(pending, llvm::successors(block));
    }
    return true;
}

// Follow the result pointer of a direct aggregate call through all actual
// field loads. Only successful delivery of the complete tuple qualifies.
bool received(const Call& call, Struct* type) {
    auto* test = guard(call);
    auto* slot =
        call.arg_empty() ? nullptr : llvm::dyn_cast<llvm::AllocaInst>(call.getArgOperand(0));
    if (!slot || !test || !slot->isStaticAlloca() || slot->isArrayAllocation() ||
        slot->getAllocatedType() != type || slot->getFunction() != call.getFunction() ||
        std::count(call.arg_begin(), call.arg_end(), slot) != 1)
        return false;
    std::set<unsigned> loads;
    if (!accesses(*slot, type, [&](const llvm::Instruction* op, const Value* ptr) {
            if (op == &call)
                return ptr == slot;
            auto* load = llvm::dyn_cast<llvm::LoadInst>(op);
            if (!load || load->getParent() != test->getSuccessor(0))
                return false;
            loads.insert(*field(load->getPointerOperand(), slot, type));
            return true;
        }))
        return false;
    return loads.size() == type->getNumElements();
}

bool definition(const IR& fn, Struct* type, const Groups& groups, const RecordReuseSite* update,
                bool local, llvm::ArrayRef<const Store*> scratch) {
    if (fn.arg_empty() || (update && !local && 1 + update->input >= fn.arg_size()) ||
        !checkCommits(fn, type, groups, update, local, scratch))
        return false;
    auto reading = [type](const llvm::Instruction* op, const Value* ptr) {
        if (auto* call = llvm::dyn_cast<Call>(op))
            return reader(*call, ptr, type);
        return llvm::isa<llvm::LoadInst>(op);
    };
    if (!accesses(*fn.getArg(0), type, [&](const llvm::Instruction* op, const Value* ptr) {
            return llvm::isa<Store>(op) || (local && reading(op, ptr));
        }))
        return false;
    return !update || local || accesses(*fn.getArg(1 + update->input), type, reading);
}
} // namespace record_ir

using namespace record_ir;

void RecordReuseIR::bind(const llvm::Module& module) {
    *this = {};
    emission = &module;
    layout = module.getDataLayoutStr();
    target = module.getTargetTriple().str();
}

bool RecordReuseIR::matchesEmission(const llvm::Module& module) const {
    return emission == &module && layout == module.getDataLayoutStr() &&
           target == module.getTargetTriple().str();
}

void RecordReuseIR::recordTuple(const RuntimeFunction& fn, const RuntimeExpr& node) {
    if (node.op != Op::Tuple || node.stack || node.gc || !node.type ||
        node.args.size() != node.type->args.size())
        return;
    if (flatIntegerRecord(node.type) ||
        (flatIntegerTuple(fn.output) && node.type->kind == K::Product && !node.type->layout &&
         subtype(node.type, fn.output)))
        tuples.emplace(&fn, &node);
}

void RecordReuseIR::recordStatus(const RuntimeFunction& fn, const RuntimeExpr& node) {
    statuses.emplace(&fn, &node);
}

void RecordReuseIR::noteCall(const RuntimeFunction& fn, const RuntimeExpr& node, Call& call) {
    auto [it, unique] = calls.emplace(Emitted{&fn, &node, call.getFunction()}, &call);
    if (!unique)
        it->second = nullptr;
}

void RecordReuseIR::noteChoice(const RuntimeFunction& fn, const RuntimeExpr& node, IR& emitted,
                               Value& subject) {
    auto [it, unique] = choices.emplace(Emitted{&fn, &node, &emitted}, &subject);
    if (!unique)
        it->second = nullptr;
}

void RecordReuseIR::noteCommit(const RuntimeFunction& fn, IR& emitted, llvm::ArrayRef<Store*> group,
                               const RuntimeExpr* construction) {
    if (flatIntegerRecord(fn.output) || flatIntegerTuple(fn.output)) {
        implementations[&fn].insert(&emitted);
        commits[&emitted].emplace_back(group.begin(), group.end());
        constructions[&emitted].push_back(construction);
    }
}

void RecordReuseIR::noteArgument(const RuntimeFunction& fn, const RuntimeExpr& node, unsigned input,
                                 llvm::ArrayRef<Store*> group) {
    if (group.empty())
        return;
    auto [it, unique] =
        arguments.try_emplace(std::pair{Emitted{&fn, &node, group.front()->getFunction()}, input},
                              group.begin(), group.end());
    if (!unique)
        it->second.clear();
}

// A tuple without a record declaration qualifies only as the actual
// direct result of a private helper. Match each constructor to a complete
// physical commit and its guarded, fixed receiving slots.
bool RecordReuseIR::fixedTuple(const RuntimeFunction& fn, const IR& body) const {
    if (!flatIntegerTuple(fn.output) || !body.hasLocalLinkage() || body.use_empty() ||
        !commits.contains(&body) || !constructions.contains(&body))
        return false;
    const auto& groups = commits.at(&body);
    const auto& nodes = constructions.at(&body);
    if (groups.empty() || groups.size() != nodes.size() || groups.front().empty())
        return false;
    auto* gep =
        llvm::dyn_cast<llvm::GetElementPtrInst>(groups.front().front()->getPointerOperand());
    auto* type = gep ? llvm::dyn_cast<Struct>(gep->getSourceElementType()) : nullptr;
    if (!type || type->isPacked() || type->getNumElements() != fn.output->args.size() ||
        !definition(body, type, groups))
        return false;
    for (unsigned i = 0; i < type->getNumElements(); ++i)
        if (!type->getElementType(i)->isIntegerTy(integerStorage(fn.output->args[i], fn.loc).width))
            return false;
    std::set<const RuntimeExpr*> seen;
    for (const auto* node : nodes)
        if (!node || !tuples.contains({&fn, node}) || record(node->type) ||
            !seen.insert(node).second)
            return false;
    for (const auto* user : body.users()) {
        auto* call = llvm::dyn_cast<Call>(user);
        if (!call || call->getCalledFunction() != &body || call->isTailCall() ||
            !received(*call, type))
            return false;
    }
    return true;
}

SuspensionMap RecordReuseIR::suspension(const RuntimeProgram& program,
                                        const llvm::Module& ir) const {
    SuspensionFacts facts;
    if (matchesEmission(ir) && ir.getDataLayout().getPointerSizeInBits() == program.wordBits) {
        ClosedCalls closed;
        std::map<const RuntimeFunction*, SuspensionFacts::Countdown> bounded;
        for (const auto& module : program.modules)
            for (const auto& fn : module.functions) {
                if (!loops.contains(&fn))
                    continue;
                auto proof = recordCountdown(module, fn);
                auto* body = ir.getFunction(symbol(module.name, fn.key));
                if (proof && body && counted(fn, *body, *proof)) {
                    closed.countdowns.insert(body);
                    bounded[&fn] = {proof->iterations, proof->tail};
                }
            }
        std::set<const RuntimeFunction*> verified;
        // A fully loaded slot alone cannot establish the identity of its
        // call site. Duplicated or untraced calls lose the tuple proof.
        llvm::SmallPtrSet<const llvm::User*, 16> witnessed;
        for (const auto& [site, call] : calls)
            if (call && call->getFunction() == std::get<2>(site))
                witnessed.insert(call);
        for (const auto& module : program.modules)
            for (const auto& fn : module.functions) {
                auto name = symbol(module.name, fn.key);
                auto* body = ir.getFunction(name);
                auto* local = ir.getFunction(name + ".local");
                // Every specialized writer shares its source instance's summary.
                if (!body || !closed(*body) || (local && !closed(*local)))
                    continue;
                auto copies = implementations.find(&fn);
                if (copies != implementations.end() &&
                    !std::ranges::all_of(copies->second,
                                         [&](const IR* copy) { return closed(*copy); }))
                    continue;
                verified.insert(&fn);
                if (bounded.contains(&fn))
                    facts.countdowns.emplace(&fn, bounded.at(&fn));
                if (fixedTuple(fn, *body) && llvm::all_of(body->users(), [&](const auto* user) {
                        return witnessed.contains(user);
                    }))
                    for (auto* node : constructions.at(body))
                        facts.fixedTuples[&fn].insert(node);
            }
        for (auto [fn, node] : tuples)
            if (record(node->type) && verified.contains(fn))
                facts.fixedRecords[fn].insert(node);
        for (auto [fn, node] : statuses)
            if (verified.contains(fn))
                facts.directErrors[fn].insert(node);
    }
    return analyzeSuspension(program, facts);
}

bool RecordReuseIR::valid(const RuntimeModule& owner, const llvm::Module& ir,
                          const RecordReusePlan& plan, bool local,
                          std::set<const RuntimeExpr*>* failed) const {
    if (failed)
        failed->clear();
    if (!matchesEmission(ir))
        return false;
    std::set<const RuntimeFunction*> functions;
    for (const auto& fn : owner.functions)
        functions.insert(&fn);

    std::set<const Call*> selected, forwarded;
    for (const auto& [node, site] : plan) {
        if (!site.reason.empty())
            continue;
        if (!functions.contains(site.caller) || !functions.contains(site.callee))
            return false;
        auto* from = ir.getFunction(symbol(owner.name, site.caller->key));
        auto found = calls.find({site.caller, node, from});
        if (found == calls.end() || !found->second || !selected.insert(found->second).second)
            return false;
        if (site.chain) {
            if (!functions.contains(site.chain->helper) || !functions.contains(site.chain->reader))
                return false;
            if (local) {
                auto* parent = found->second->getCalledFunction();
                auto writer = calls.find({site.callee, site.chain->call, parent});
                if (writer == calls.end() || !writer->second)
                    return false;
                forwarded.insert(writer->second);
            }
        }
    }

    // Audit every emitted body, even if a stale plan has lost all its
    // selected sites. The converse check below resolves each exact target.
    for (const auto& body : ir) {
        if (!body.getName().ends_with(".local") && !body.getName().contains(".local."))
            continue;
        if (!local || body.use_empty() || body.hasFnAttribute(llvm::Attribute::Memory) ||
            body.getAttributes().getParamAttrs(0).hasAttributes())
            return false;
        for (const auto* user : body.users()) {
            const auto* call = llvm::dyn_cast<Call>(user);
            if (!call || call->getCalledFunction() != &body ||
                (!selected.contains(call) && !forwarded.contains(call)))
                return false;
        }
    }

    // Verify each permutation as a whole before using any of its slots.
    // Selection in either emission still needs the ordinary per-call proof.
    ClosedCalls closed;
    std::map<const RuntimeFunction*, std::pair<const RecordReuseLoop*, Struct*>> layouts;
    for (const auto& [node, site] : plan) {
        if (!site.reason.empty() || !site.loop || layouts.contains(site.caller))
            continue;
        auto& [loop, type] = layouts[site.caller];
        loop = site.loop.get();
        auto* body = ir.getFunction(symbol(owner.name, site.caller->key));
        auto proof = recordCountdown(owner, *site.caller);
        if (body && proof && *proof == site.loop->countdown &&
            counted(*site.caller, *body, *proof)) {
            type = loopStorage(*site.caller, *body, plan, site, local);
            if (type)
                closed.countdowns.insert(body);
        }
    }
    std::map<const IR*, llvm::DominatorTree> dominators;
    auto validSite = [&](const RuntimeExpr* node, const RecordReuseSite& site) {
        if (!functions.contains(site.caller) || !functions.contains(site.callee) || !site.version ||
            !site.origin || !site.liveAliases.empty() || site.writes.empty() || !node->target ||
            node->op != Op::Call || node->stack || node->gc || site.callee->requested ||
            node->args.size() != site.callee->inputs.size() ||
            node->target->key != site.callee->key || node->target->module != owner.name ||
            node->target->external || node->target->checked || node->tail ||
            site.callee->exported || site.callee->checkedExport ||
            site.input >= site.callee->inputs.size() || !site.caller->flow ||
            site.point >= site.caller->flow->points.size() ||
            site.caller->flow->points[site.point].value != node->valueId)
            return false;
        const auto& point = site.caller->flow->points[site.point];
        for (auto edge : point.edges) {
            auto aliases = site.byEdge.find(edge.kind);
            if (aliases == site.byEdge.end() || !aliases->second.empty())
                return false;
        }
        const auto& output = site.callee->output;
        auto* from = ir.getFunction(symbol(owner.name, site.caller->key));
        auto* call = calls.at({site.caller, node, from});
        auto* to = call->getCalledFunction();
        auto name = symbol(owner.name, site.callee->key);
        if (!flatIntegerRecord(output) ||
            !sameNativeType(site.callee->inputs[site.input], output) || !from ||
            call->getFunction() != from || !to ||
            to != ir.getFunction(local ? name + ".local" : name) || !to->hasLocalLinkage() ||
            !closed(*from) || call->isTailCall() ||
            to->arg_size() != site.callee->inputs.size() + !local ||
            call->arg_size() != to->arg_size() || !guard(*call))
            return false;
        if (local && (!call->isNoTailCall() || call->hasFnAttr(llvm::Attribute::Memory) ||
                      call->getAttributes().getParamAttrs(0).hasAttributes()))
            return false;

        Struct* type{};
        llvm::AllocaInst* slot{};
        if (site.loop) {
            auto [loop, physical] = layouts.at(site.caller);
            type = physical;
            if (!type || loop != site.loop.get() || !site.loop->updates.contains(node))
                return false;
        } else {
            slot =
                llvm::dyn_cast<llvm::AllocaInst>(call->getArgOperand(local ? 0 : 1 + site.input));
            type = slot ? llvm::dyn_cast<Struct>(slot->getAllocatedType()) : nullptr;
            if (loops.contains(site.caller) || !slot || slot->getFunction() != from ||
                !matches(*slot, type, output))
                return false;
        }
        if (site.chain) {
            if (!chain(owner, ir, site, type, local))
                return false;
        } else if (!commits.contains(to) || !definition(*to, type, commits.at(to), &site, local))
            return false;
        if (site.loop)
            return true;
        if (!local) {
            auto* out = llvm::dyn_cast<llvm::AllocaInst>(call->getArgOperand(0));
            if (!out || out == slot || !matches(*out, type, output))
                return false;
        }

        const auto& dom = dominators.try_emplace(from, *from).first->second;
        if (!dom.isReachableFromEntry(call->getParent()))
            return false;
        auto* version = site.version;
        if (version != site.origin) {
            auto previous = plan.find(version);
            if (previous == plan.end() || !previous->second.version ||
                !previous->second.reason.empty() || previous->second.caller != site.caller ||
                previous->second.origin != site.origin)
                return false;
            auto* writer = calls.at({site.caller, version, from});
            auto* test = guard(*writer);
            if (writer->getFunction() != from || writer->arg_empty() ||
                writer->getArgOperand(0) != slot || !test ||
                !dom.dominates(test->getSuccessor(0), call->getParent()))
                return false;
            // Every selected predecessor is checked independently. Strict
            // success dominance leads to the root that audits this one slot.
            // Ordinary calls instead each have their own distinct temporary.
            if (local)
                return true;
        }
        const Call* init{};
        const Stores* prepared{};
        const llvm::BasicBlock* initialized{};
        if (version->op == Op::Call) {
            auto producer = calls.find({site.caller, version, from});
            if (producer == calls.end() || !(init = producer->second) || init->arg_empty() ||
                !version->target || version->target->module != owner.name ||
                version->target->checked || version->target->external || version->tail ||
                init->isTailCall() || init->getFunction() != from ||
                init->getArgOperand(0) != slot || !guard(*init))
                return false;
            auto* fn = init->getCalledFunction();
            if (!fn || !fn->hasLocalLinkage() ||
                fn != ir.getFunction(symbol(owner.name, version->target->key)) ||
                !commits.contains(fn))
                return false;
            // An ordinary predecessor may prepare a distinct nested payload.
            // Its full-result proof must account for those scratch stores too.
            auto source = plan.find(version);
            if (source != plan.end() && source->second.chain) {
                const auto& prior = source->second;
                if (!functions.contains(prior.callee) || !functions.contains(prior.chain->helper) ||
                    !functions.contains(prior.chain->reader) || prior.caller != site.caller ||
                    prior.callee->key != version->target->key ||
                    !chain(owner, ir, prior, type, false))
                    return false;
            } else if (!definition(*fn, type, commits.at(fn)))
                return false;
            initialized = guard(*init)->getSuccessor(0);
        } else {
            auto arg = arguments.find({{site.caller, node, from}, site.input});
            if (!tuples.contains({site.caller, version}) || arg == arguments.end() ||
                arg->second.size() != type->getNumElements())
                return false;
            prepared = &arg->second;
            for (unsigned i = 0; i < prepared->size(); ++i)
                if (!writes(*prepared->at(i), *slot, type, i) ||
                    !dom.dominates(prepared->at(i), call))
                    return false;
        }

        Uses uses;
        auto safe = [&](const llvm::Instruction* op, const Value* ptr) {
            if (!dom.isReachableFromEntry(op->getParent()))
                return false;
            if (op == init)
                return ptr == slot && std::count(init->arg_begin(), init->arg_end(), slot) == 1;
            if (auto* store = llvm::dyn_cast<Store>(op))
                return prepared && std::ranges::find(*prepared, store) != prepared->end();
            if (initialized ? !dom.dominates(initialized, op->getParent())
                            : !dom.dominates(prepared->back(), op))
                return false;
            uses.insert(op);
            if (auto* other = llvm::dyn_cast<Call>(op))
                return selected.contains(other) || reader(*other, ptr, type);
            return llvm::isa<llvm::LoadInst>(op);
        };
        if (!accesses(*slot, type, safe))
            return false;
        if (!local)
            return ordered(*call, nullptr, dom, uses, selected);
        for (auto* op : uses) {
            auto* other = llvm::dyn_cast<Call>(op);
            if (!selected.contains(other))
                continue;
            auto* test = guard(*other);
            if (!test || !ordered(*other, test->getSuccessor(0), dom, uses, selected))
                return false;
        }
        return true;
    };

    for (const auto& [node, site] : plan)
        if (site.reason.empty() && !validSite(node, site)) {
            if (!failed)
                return false;
            failed->insert(node);
        }
    return !failed || failed->empty();
}
} // namespace ebi::aot
