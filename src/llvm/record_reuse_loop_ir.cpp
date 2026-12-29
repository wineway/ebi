#include "record_reuse_ir.hpp"

#include "integer_domain.hpp"
#include "lower.hpp"
#include "record_reuse_ir_detail.hpp"
#include "runtime_visit.hpp"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>

namespace ebi::aot {
void RecordReuseIR::noteBackedge(const RuntimeFunction& fn, const RuntimeExpr& node,
                                 llvm::BasicBlock& latch) {
    auto& loop = loops[&fn];
    if (loop.tail)
        loop.duplicate = true;
    loop.tail = &node;
    loop.latch = &latch;
}

void RecordReuseIR::noteLoop(const RuntimeFunction& fn, llvm::ArrayRef<llvm::PHINode*> parameters) {
    if (parameters.empty() || parameters.front()->getNumIncomingValues() < 2)
        return;
    auto& loop = loops[&fn];
    if (!loop.inputs.empty())
        loop.duplicate = true;
    loop.inputs.assign(parameters.begin(), parameters.end());
}

namespace {
using namespace record_ir;
using Block = llvm::BasicBlock;
using Tree = llvm::DominatorTree;
using Phi = llvm::PHINode;
using Slot = llvm::AllocaInst;
using Load = llvm::LoadInst;

// A verified latch removes exactly one edge. Topologically account for
// every other edge, including ones in uncommon failure paths. Finding a
// natural loop alone would not exclude irreducible or nested cycles.
bool acyclicTurn(const IR& body, const Block* latch) {
    llvm::DenseMap<const Block*, unsigned> degree;
    llvm::SmallVector<const Block*> ready;
    for (const auto& block : body)
        degree[&block] = 0;
    for (const auto& block : body)
        if (&block != latch)
            for (const auto* to : llvm::successors(&block))
                ++degree[to];
    for (const auto& [block, count] : degree)
        if (!count)
            ready.push_back(block);
    unsigned seen = 0;
    while (!ready.empty()) {
        const auto* block = ready.pop_back_val();
        ++seen;
        if (block != latch)
            for (const auto* to : llvm::successors(block))
                if (!--degree[to])
                    ready.push_back(to);
    }
    return seen == body.size();
}

// Native integer subtraction computes the exact difference in a widened
// domain. On the nonzero edge truncation therefore loses no information.
bool predecessor(const Phi& counter) {
    auto* narrow = llvm::dyn_cast<llvm::TruncInst>(counter.getIncomingValue(1));
    auto* sub = narrow ? llvm::dyn_cast<llvm::BinaryOperator>(narrow->getOperand(0)) : nullptr;
    if (!sub || sub->getOpcode() != llvm::Instruction::Sub)
        return false;
    auto* one = llvm::dyn_cast<llvm::ConstantInt>(sub->getOperand(1));
    auto* extend = llvm::dyn_cast<llvm::ZExtInst>(sub->getOperand(0));
    return one && one->isOne() && extend && extend->getOperand(0) == &counter;
}
} // namespace

// Check the actual pre-optimization graph separately from source progress
// and slot provenance. Only this one emitter invocation owns these PHIs.
bool RecordReuseIR::counted(const RuntimeFunction& fn, const IR& body,
                            const RecordCountdown& proof) const {
    auto it = loops.find(&fn);
    if (it == loops.end())
        return false;
    const auto& loop = it->second;
    if (loop.duplicate || !loop.latch || loop.latch->getParent() != &body || !loop.tail ||
        loop.tail != proof.tail || proof.counter >= loop.inputs.size() ||
        loop.inputs.size() != fn.inputs.size() || body.arg_size() != fn.inputs.size() + 1)
        return false;
    auto* counter = loop.inputs[proof.counter];
    if (!counter || counter->getFunction() != &body || !counter->getType()->isIntegerTy())
        return false;
    unsigned width = counter->getType()->getIntegerBitWidth();
    if ((width != 8 && width != 16 && width != 32) || proof.iterations != (uint64_t{1} << width))
        return false;
    auto* head = counter->getParent();
    auto* back = llvm::dyn_cast<llvm::BranchInst>(loop.latch->getTerminator());
    auto* test = llvm::dyn_cast<llvm::BranchInst>(head->getTerminator());
    if (!back || !back->isUnconditional() || back->getSuccessor(0) != head || !test ||
        !test->isConditional() || counter->getNumIncomingValues() != 2)
        return false;
    auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(test->getCondition());
    if (!cmp || cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ)
        return false;
    unsigned pos = cmp->getOperand(0) == counter ? 0 : 1;
    auto* zero = llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(1 - pos));
    if (cmp->getOperand(pos) != counter || !zero || !zero->isZero())
        return false;

    // The source work sum charges each direct call once per turn. Require
    // its actual emitted site and target. A second unrecorded call to an
    // otherwise closed helper would escape that bound.
    llvm::DenseMap<const Call*, const RuntimeExpr*> sites;
    visitTerms(fn.clauses, [&](const RuntimeNode& node) {
        if (node->op != Op::Call || !node->target || node.get() == proof.tail)
            return;
        auto observed = calls.find({&fn, node.get(), &body});
        if (observed != calls.end() && observed->second)
            sites[observed->second] = node.get();
    });
    for (const auto& inst : llvm::instructions(body)) {
        auto* call = llvm::dyn_cast<Call>(&inst);
        if (!call)
            continue;
        auto* source = sites.lookup(call);
        auto* callee = call->getCalledFunction();
        if (!source || !callee)
            return false;
        auto name = symbol(source->target->module, source->target->key);
        if (callee->getName() != name && callee->getName() != name + ".local")
            return false;
        sites.erase(call);
    }
    if (!sites.empty())
        return false;

    auto* entry = counter->getIncomingBlock(0);
    llvm::SmallPtrSet<const Phi*, 8> known;
    for (unsigned i = 0; i < loop.inputs.size(); ++i) {
        auto* input = loop.inputs[i];
        if (!input || input->getParent() != head || input->getNumIncomingValues() != 2 ||
            input->getIncomingBlock(0) != entry || input->getIncomingBlock(1) != loop.latch ||
            input->getType() != body.getArg(i + 1)->getType() ||
            (!input->getType()->isPointerTy() &&
             input->getIncomingValue(0) != body.getArg(i + 1)) ||
            !known.insert(input).second)
            return false;
    }
    Tree dom(*head->getParent());
    return entry != loop.latch && dom.isReachableFromEntry(head) &&
           dom.isReachableFromEntry(loop.latch) && dom.dominates(entry, head) &&
           dom.dominates(llvm::BasicBlockEdge(head, test->getSuccessor(1)), loop.latch) &&
           predecessor(*counter) && acyclicTurn(body, loop.latch);
}

namespace {
// A direct zero return is possible only after input validation. Check
// every incoming pointer (including unused arguments and the result) and
// the status on its rejected edge, before consuming any of its fields.
bool checkedPointer(const llvm::Argument& arg, const Block& before, const Tree& dom) {
    for (auto* user : arg.users()) {
        auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(user);
        if (!cmp || cmp->getPredicate() != llvm::ICmpInst::ICMP_NE ||
            !llvm::isa<llvm::ConstantPointerNull>(cmp->getOperand(1)))
            continue;
        auto* block = cmp->getParent();
        auto* test = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
        if (!test || !test->isConditional() || test->getCondition() != cmp)
            continue;
        auto* ret = llvm::dyn_cast<llvm::ReturnInst>(test->getSuccessor(1)->getTerminator());
        auto* code = ret ? llvm::dyn_cast<llvm::ConstantInt>(ret->getReturnValue()) : nullptr;
        llvm::BasicBlockEdge pass(block, test->getSuccessor(0));
        if (!code || !code->equalsInt(BadArgument) || !dom.dominates(pass, &before))
            continue;
        if (llvm::all_of(arg.users(), [&](const auto* use) {
                auto* op = llvm::dyn_cast<llvm::Instruction>(use);
                return use == cmp || (op && dom.dominates(pass, op->getParent()));
            }))
            return true;
    }
    return false;
}

// An identity zero clause returns this argument's current version. In the
// selected loop a read-only PHI joins the validated host input (zero turns)
// and the carried version. Preserve the ordinary publication order, loading
// every logical field before writing any output.
bool identity(const IR& body, const Block& seed, const Tree& dom, unsigned counter, unsigned result,
              const Phi& current, const Phi* joined, Struct* type, llvm::ArrayRef<Store*> stores) {
    if (stores.size() != type->getNumElements())
        return false;
    const auto* source = joined ? joined : &current;
    for (unsigned i = 0; i < stores.size(); ++i) {
        auto* load = llvm::dyn_cast<Load>(stores[i]->getValueOperand());
        if (!load || !load->isSimple() || !dom.dominates(load, stores.front()) ||
            field(load->getPointerOperand(), source, type) != i)
            return false;
        if (joined && (stores[i]->getParent() != joined->getParent() ||
                       load->getParent() != joined->getParent() || !load->hasOneUse() ||
                       !load->getPointerOperand()->hasOneUse()))
            return false;
    }
    if (!joined)
        return true;
    auto* gate = seed.getSinglePredecessor();
    auto* test = gate ? llvm::dyn_cast<llvm::BranchInst>(gate->getTerminator()) : nullptr;
    if (!test || !test->isConditional() || test->getSuccessor(1) != &seed ||
        !dom.dominates(llvm::BasicBlockEdge(gate, &seed), &seed))
        return false;
    auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(test->getCondition());
    if (!cmp || cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ ||
        cmp->getOperand(0) != body.getArg(1 + counter))
        return false;
    auto* zero = llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(1));
    auto* head = current.getParent();
    auto* done = joined->getParent();
    if (!zero || !zero->isZero() || test->getSuccessor(0) != done || !done->hasNPredecessors(2) ||
        joined->getNumIncomingValues() != 2 || joined->getBasicBlockIndex(gate) < 0 ||
        joined->getBasicBlockIndex(head) < 0 ||
        joined->getIncomingValueForBlock(gate) != body.getArg(1 + result) ||
        joined->getIncomingValueForBlock(head) != &current || !joined->hasNUses(stores.size()) ||
        !llvm::all_of(*done, [&](const auto& inst) {
            return &inst == joined ||
                   llvm::isa<llvm::GetElementPtrInst, Load, Store, llvm::ReturnInst>(inst);
        }))
        return false;
    for (const auto& arg : body.args())
        if (arg.getType()->isPointerTy() && !checkedPointer(arg, *gate, dom))
            return false;
    return true;
}

// In addition to normal checked field and call uses, each pointer has
// only its transfer and possible read-only exit. No other PHI, escape, captured
// address or lifetime marker may refer to it.
bool otherUses(const Value& root, Struct* type, const llvm::User* transfer, Accept accept,
               const Phi* exit = nullptr) {
    for (const auto* use : root.users())
        if (use != transfer && use != exit && !directAccess(root, &root, use, type, accept))
            return false;
    return true;
}

using Scratch = llvm::SmallVector<const Store*>;

bool initialize(Phi& input, Slot& local, Struct* type, const Value& external, const Tree& dom,
                Scratch& scratch) {
    auto* entry = input.getIncomingBlock(0);
    std::set<unsigned> filled;
    if (!otherUses(local, type, &input, [&](const auto* op, const auto*) {
            auto* store = llvm::dyn_cast<Store>(op);
            if (!store || store->getParent() != entry)
                return false;
            auto* load = llvm::dyn_cast<Load>(store->getValueOperand());
            auto fieldNo = load ? field(load->getPointerOperand(), &external, type) : std::nullopt;
            if (!fieldNo || !load->isSimple() || !dom.dominates(load, store) ||
                !writes(*store, local, type, *fieldNo) || !filled.insert(*fieldNo).second)
                return false;
            scratch.push_back(store);
            return true;
        }))
        return false;
    return filled.size() == type->getNumElements();
}

struct Carrier {
    Phi* input{};
    Slot* storage{};
    const Call* writer{};
    const llvm::User* transfer{};
    const Phi* exit{};
};

// The ordinary ABI copies all next values before modifying any carried
// slot. Check each load against the successful result (or unchanged PHI)
// for the same origin and each store against its distinct destination.
bool copies(const RecordReuseLoop& proof, std::map<unsigned, Carrier>& slots, Struct* type,
            const Block& latch, Scratch& scratch) {
    const Store* first{};
    const Load* last{};
    for (auto [dest, origin] : proof.moves) {
        auto& into = slots.at(dest);
        auto& from = slots.at(origin);
        auto* slot = into.storage;
        if (!slot->hasNUses(2))
            return false;
        auto use = llvm::find_if(slot->users(), [&](auto* u) { return u != into.input; });
        auto* store = use != slot->user_end() ? llvm::dyn_cast<Store>(*use) : nullptr;
        if (!store || !store->isSimple() || store->getParent() != &latch ||
            store->getPointerOperand() != slot)
            return false;
        auto* load = llvm::dyn_cast<Load>(store->getValueOperand());
        auto* value = from.writer ? from.writer->getArgOperand(0) : from.input;
        if (!load || !load->isSimple() || !load->hasOneUse() || load->getType() != type ||
            load->getParent() != &latch || load->getPointerOperand() != value)
            return false;
        if (!first || store->comesBefore(first))
            first = store;
        if (!last || last->comesBefore(load))
            last = load;
        from.transfer = load;
        scratch.push_back(store);
    }
    return first && last->comesBefore(first);
}

// The entry PHI is the old version. On a selected call only the immediate
// guarded loads can observe the new one through this same pointer. The
// ordinary path must instead deliver those fields via a separate result.
bool versions(const Carrier& slot, Struct* type, const Tree& dom, bool local) {
    auto* call = slot.writer;
    auto* input = slot.input;
    auto* head = input->getParent();
    auto* zero = head->getTerminator()->getSuccessor(0);
    auto* success = call ? guard(*call)->getSuccessor(0) : nullptr;
    std::set<unsigned> delivered;
    auto result = [&](const llvm::Instruction* op, const Value* ptr) {
        if (op == call)
            return true;
        auto* load = llvm::dyn_cast<Load>(op);
        if (!load || load->getParent() != success)
            return false;
        auto index = field(load->getPointerOperand(), ptr, type);
        return index && delivered.insert(*index).second;
    };
    if (call && !local && !otherUses(*call->getArgOperand(0), type, slot.transfer, result))
        return false;
    auto* forward = local || !call ? slot.transfer : nullptr;
    if (!otherUses(
            *input, type, forward,
            [&](const llvm::Instruction* op, const Value* ptr) {
                if (!dom.isReachableFromEntry(op->getParent()))
                    return false;
                if (op == call)
                    return true;
                if (call && !dom.dominates(op, call) &&
                    !dom.dominates(llvm::BasicBlockEdge(head, zero), op->getParent()))
                    return local && result(op, ptr);
                if (auto* read = llvm::dyn_cast<Call>(op))
                    return reader(*read, ptr, type);
                return llvm::isa<Load>(op);
            },
            slot.exit))
        return false;
    return !call || delivered.size() == type->getNumElements();
}
} // namespace

// Check the induction on all positions together. The ordinary body uses
// independent results and simultaneous copies. The local body starts from
// fresh snapshots and transfers exactly those addresses on the backedge.
Struct* RecordReuseIR::loopStorage(const RuntimeFunction& fn, IR& body, const RecordReusePlan& plan,
                                   const RecordReuseSite& site, bool local) const {
    const auto& proof = *site.loop;
    const auto& loop = loops.at(&fn);
    const auto& args = loop.inputs;
    auto* head = args.front()->getParent();
    auto* entry = args.front()->getIncomingBlock(0);
    auto* branch = head->getTerminator();
    Tree dom(body);
    llvm::BasicBlockEdge base(head, branch->getSuccessor(0));
    llvm::BasicBlockEdge step(head, branch->getSuccessor(1));
    auto result = recordZeroReturn(fn);
    bool direct = local && result;
    auto groups = commits.find(&body);
    auto* validated = direct ? entry->getSinglePredecessor() : entry;
    auto* joined = direct ? llvm::dyn_cast<Phi>(&branch->getSuccessor(0)->front()) : nullptr;
    if (!validated || groups == commits.end() || groups->second.size() != 1 ||
        groups->second.front().empty() || (direct && !joined) ||
        (!direct && !dom.dominates(base, groups->second.front().front()->getParent())))
        return nullptr;

    // A later operand can still fail after a private update. Keep that
    // failure separate from the simultaneous transfer and propagate its
    // exact status without publishing any part of the external result.
    for (const auto& inst : llvm::instructions(body)) {
        auto* call = llvm::dyn_cast<Call>(&inst);
        if (!call)
            continue;
        auto* test = guard(*call);
        auto* reject = test ? test->getSuccessor(1) : nullptr;
        auto* ret = reject ? llvm::dyn_cast<llvm::ReturnInst>(reject->getTerminator()) : nullptr;
        if (!ret || ret->getReturnValue() != call || reject->size() != 1)
            return nullptr;
    }

    Struct* type{};
    std::map<unsigned, Carrier> carriers;
    std::set<Slot*> distinct;
    Scratch scratch;
    for (unsigned i = 0; i < fn.inputs.size(); ++i) {
        if (!flatIntegerRecord(fn.inputs[i]))
            continue;
        auto* value = args[i];
        auto* external = body.getArg(1 + i);
        auto* slot = llvm::dyn_cast<Slot>(value->getIncomingValue(local ? 0 : 1));
        auto* physical = slot ? llvm::dyn_cast<Struct>(slot->getAllocatedType()) : nullptr;
        if (!slot || !distinct.insert(slot).second || slot->getFunction() != &body ||
            !matches(*slot, physical, fn.output) || !sameNativeType(fn.inputs[i], fn.output) ||
            (type && type != physical) || (!local && value->getIncomingValue(0) != external))
            return nullptr;
        type = physical;
        auto* exit = result == i ? joined : nullptr;
        if (!otherUses(*external, type, local ? exit : value,
                       [&](const auto* op, const auto*) {
                           return llvm::isa<Load>(op) &&
                                  dom.dominates(op, validated->getTerminator());
                       }) ||
            (local && !initialize(*value, *slot, type, *external, dom, scratch)))
            return nullptr;
        carriers[i] = {value, slot, nullptr, nullptr, exit};
    }
    if (!type || carriers.size() != proof.moves.size() || proof.updates.empty())
        return nullptr;

    if (result && !identity(body, *entry, dom, proof.countdown.counter, *result, *args[*result],
                            joined, type, groups->second.front()))
        return nullptr;

    // Each selected call must consume this row's own argument. No failed
    // call may reach the next turn, even when a later argument can fail.
    for (auto [node, origin] : proof.updates) {
        auto it = plan.find(node);
        auto witness = calls.find({&fn, node, &body});
        if (!carriers.contains(origin) || it == plan.end() || !it->second.reason.empty() ||
            it->second.loop != site.loop || it->second.caller != &fn ||
            it->second.version != fn.clauses.back().patterns[origin].get() ||
            it->second.origin != it->second.version || witness == calls.end() || !witness->second)
            return nullptr;
        auto& carried = carriers.at(origin);
        auto* call = witness->second;
        auto* test = guard(*call);
        auto index = local ? 0 : it->second.input + 1;
        if (carried.writer || !test || call->getFunction() != &body || index >= call->arg_size() ||
            call->getArgOperand(index) != carried.input ||
            std::count(call->arg_begin(), call->arg_end(), carried.input) != 1 ||
            !dom.dominates(step, call->getParent()) ||
            !dom.dominates(test->getSuccessor(0), loop.latch))
            return nullptr;
        if (!local) {
            auto* out = llvm::dyn_cast<Slot>(call->getArgOperand(0));
            if (!out || !distinct.insert(out).second || out->getFunction() != &body ||
                !matches(*out, type, fn.output))
                return nullptr;
        }
        carried.writer = call;
    }
    std::set<unsigned> used;
    for (auto [dest, origin] : proof.moves) {
        if (!carriers.contains(dest) || !carriers.contains(origin) || !used.insert(origin).second)
            return nullptr;
        if (local) {
            auto& from = carriers.at(origin);
            auto* next = carriers.at(dest).input;
            if (next->getIncomingValue(1) != from.input)
                return nullptr;
            from.transfer = next;
        }
    }
    if (!local && !copies(proof, carriers, type, *loop.latch, scratch))
        return nullptr;
    for (const auto& [_, carried] : carriers)
        if (!versions(carried, type, dom, local))
            return nullptr;

    return definition(body, type, groups->second, nullptr, false, scratch) ? type : nullptr;
}
} // namespace ebi::aot
