#include "cell_segments.hpp"
#include "ebi/flow.hpp"
#include "lower.hpp"
#include "runtime_visit.hpp"

#include <llvm/ADT/STLExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>

namespace ebi::aot {
namespace {
using Name = std::pair<std::string, Key>;
using Origins = std::set<unsigned>;

// Recover the waiting call graph from checked source. A may-suspend effect
// by itself does not tell us that lowering actually has to split the caller.
std::set<Name> waiters(const RuntimeProgram& program) {
    std::map<Name, std::set<Name>> callers;
    std::vector<Name> work;
    std::set<Name> waiting;
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions) {
            const Name source{module.name, fn.key};
            if (mayParkHere(fn) && waiting.insert(source).second)
                work.push_back(source);
            visitTerms<VisitScope::CurrentProcess>(fn.clauses, [&](const RuntimeNode& node) {
                if (node->op == Op::Call && node->target && !node->target->external)
                    callers[{node->target->module, node->target->key}].insert(source);
            });
        }
    while (!work.empty()) {
        auto from = work.back();
        work.pop_back();
        for (const auto& caller : callers[from])
            if (waiting.insert(caller).second)
                work.push_back(caller);
    }
    return waiting;
}

enum class Kind { Receive, Yield, Invoke };
struct Split {
    Kind kind;
    std::string callee;
    Origins parents;
    const char* suffix() const {
        return kind == Kind::Receive ? ".resume." : kind == Kind::Yield ? ".yield." : ".complete.";
    }
};

// The public worker gate is added after original lowering. Replaying the
// emitted IR must establish the exact body and complete argument transfer.
// Calls within the same process continue to target the body directly.
const llvm::Function* processBody(const llvm::Module& ir, const std::string& name) {
    const auto* gate = ir.getFunction(name);
    const auto* body = ir.getFunction(name + ".owned");
    if (!body)
        return gate;
    if (!gate || gate->arg_size() < 2 || gate->size() != 3 || !gate->hasExternalLinkage() ||
        !body->hasInternalLinkage() || body->isDeclaration() ||
        gate->getFunctionType() != body->getFunctionType())
        return nullptr;
    auto* ctx = gate->getArg(1);
    auto matches = [&](const llvm::Instruction& inst, llvm::StringRef target) {
        auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
        return call && call->arg_size() == 1 && call->getCalledFunction() &&
               call->getCalledFunction()->isDeclaration() &&
               call->getCalledFunction()->getName() == target && call->getArgOperand(0) == ctx;
    };
    const auto& entry = gate->front();
    auto* branch = llvm::dyn_cast_or_null<llvm::BranchInst>(entry.getTerminator());
    if (entry.size() != 3 || !branch || !branch->isConditional() ||
        !matches(entry.front(), "ebi_rt_v1_process_enter"))
        return nullptr;
    auto* guard = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
    if (!guard || guard->getPredicate() != llvm::ICmpInst::ICMP_EQ ||
        guard->getOperand(0) != &entry.front() ||
        !llvm::isa<llvm::ConstantInt>(guard->getOperand(1)) ||
        !llvm::cast<llvm::ConstantInt>(guard->getOperand(1))->isZero())
        return nullptr;
    auto* run = branch->getSuccessor(0);
    if (run == branch->getSuccessor(1) || run->size() != 3 ||
        !matches(*std::next(run->begin()), "ebi_rt_v1_process_leave"))
        return nullptr;
    auto* call = llvm::dyn_cast<llvm::CallInst>(&run->front());
    auto* ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(run->getTerminator());
    if (!call || call->getCalledFunction() != body || call->arg_size() != gate->arg_size() ||
        !ret || ret->getReturnValue() != call)
        return nullptr;
    for (const auto& arg : gate->args())
        if (call->getArgOperand(arg.getArgNo()) != &arg)
            return nullptr;
    for (const auto& inst : *branch->getSuccessor(1))
        if (llvm::isa<llvm::CallBase>(inst))
            return nullptr;
    return body;
}

llvm::StringRef originalName(const llvm::Function& fn) {
    auto name = fn.getName();
    name.consume_back(".owned");
    return name;
}

// Verify both halves of invoke. The completion callback can consume a
// handle from this caller only after the matching child has been called.
bool childEntry(const llvm::Value* value, const llvm::Function& parent, const std::string& callee,
                unsigned id) {
    auto* start = llvm::dyn_cast<llvm::Function>(value);
    if (!start || !start->hasInternalLinkage() || !start->hasOneUse() || start->size() != 1 ||
        start->arg_size() != 3 ||
        start->getName() != (originalName(parent) + ".start." + std::to_string(id)).str())
        return false;
    auto* ret = llvm::dyn_cast<llvm::ReturnInst>(start->front().getTerminator());
    auto* call = ret ? llvm::dyn_cast_or_null<llvm::CallInst>(ret->getReturnValue()) : nullptr;
    return call && call->getCalledFunction() &&
           call->getCalledFunction() == processBody(*parent.getParent(), callee) &&
           call->arg_size() >= 2 && call->getArgOperand(0) == start->getArg(0) &&
           call->getArgOperand(1) == start->getArg(1);
}

// A callback name identifies a candidate only. Require the actual function
// pointer at the runtime call and check that the ready path of receive uses
// that same callback, caller slot, saved state and selected clause index.
bool registered(const llvm::Function& parent, const llvm::Function& child, const Split& split,
                unsigned id) {
    const bool receive = split.kind == Kind::Receive;
    const bool invoke = split.kind == Kind::Invoke;
    const unsigned arity = receive ? 8 : invoke ? 7 : 4;
    const auto* runtime = receive  ? "ebi_rt_v1_receive_frame"
                          : invoke ? "ebi_rt_v1_invoke_frame"
                                   : "ebi_rt_v1_yield_frame";
    if (!child.hasInternalLinkage() || child.isDeclaration() || child.isVarArg() ||
        !child.getReturnType()->isIntegerTy(32) || child.getCallingConv() != llvm::CallingConv::C ||
        child.arg_size() != (invoke ? 5u : 4u) || parent.arg_size() < 2)
        return false;
    for (const auto& arg : child.args())
        if (arg.getArgNo() + 1 == child.arg_size() ? !arg.getType()->isIntegerTy(32)
                                                   : !arg.getType()->isPointerTy())
            return false;
    const llvm::CallInst *registration{}, *ready{};
    for (const auto* user : child.users()) {
        auto* call = llvm::dyn_cast<llvm::CallInst>(user);
        if (!call || call->getFunction() != &parent || !call->getCalledFunction() ||
            call->getCallingConv() != llvm::CallingConv::C)
            return false;
        if (call->getCalledFunction() == &child) {
            if (!receive || ready)
                return false;
            ready = call;
        } else {
            if (registration || call->getCalledFunction()->getName() != runtime ||
                !call->getCalledFunction()->isDeclaration() || call->arg_size() != arity ||
                call->getArgOperand(arity - 1) != &child ||
                call->getArgOperand(receive || invoke ? 1 : 0) != parent.getArg(1))
                return false;
            registration = call;
        }
    }
    if (!registration)
        return false;
    if (invoke)
        return registration->getArgOperand(0) == parent.getArg(0) &&
               childEntry(registration->getArgOperand(5), parent, split.callee, id);
    if (!receive)
        return true;
    if (!ready || ready->arg_size() != 4 || ready->getArgOperand(0) != parent.getArg(0) ||
        ready->getArgOperand(1) != parent.getArg(1) ||
        ready->getArgOperand(2) != registration->getArgOperand(5))
        return false;
    auto* index = llvm::dyn_cast<llvm::LoadInst>(ready->getArgOperand(3));
    auto* dispatch = llvm::dyn_cast<llvm::SwitchInst>(registration->getParent()->getTerminator());
    return index && index->getPointerOperand() == registration->getArgOperand(0) &&
           index->getParent() == ready->getParent() && index->comesBefore(ready) && dispatch &&
           dispatch->getCondition() == registration &&
           llvm::any_of(dispatch->cases(), [&](const auto& arm) {
               return arm.getCaseValue()->isZero() && arm.getCaseSuccessor() == ready->getParent();
           });
}

void collect(CellSegments& result, const llvm::Module& ir, const std::string& root,
             const RuntimeFunction& fn, const std::set<Name>& waiting) {
    std::map<unsigned, Split> splits;
    std::map<unsigned, Origins> cells;
    visitTerms<VisitScope::CurrentProcess>(fn.clauses, [&](const RuntimeNode& node) {
        const auto id = node->valueId;
        if (node->op == Op::Receive)
            splits.emplace(id, Split{Kind::Receive});
        else if (node->yields())
            splits.emplace(id, Split{Kind::Yield});
        else if (node->op == Op::Call && node->target && !node->target->external &&
                 waiting.contains({node->target->module, node->target->key}))
            splits.emplace(id,
                           Split{Kind::Invoke, symbol(node->target->module, node->target->key)});
        else if (node->op == Op::Call && !node->target && node->module == "ebi_heap")
            cells.try_emplace(id);
    });
    if (cells.empty())
        return;
    auto* body = processBody(ir, root);
    if (splits.empty()) {
        for (auto& [id, _] : cells)
            result[id].insert(body);
        return;
    }
    if (!fn.flow)
        fail(fn.loc, "E_CELL_ARTIFACT: missing control flow at a cell suspension");

    // Propagate the identity of the latest suspension over the checked
    // control flow. A skipped candidate goes back to the same receive,
    // without creating another continuation.
    using State = std::pair<PointId, unsigned>;
    std::vector<State> pending;
    std::set<State> seen;
    for (auto start : fn.flow->entries)
        pending.emplace_back(start, 0);
    while (!pending.empty()) {
        auto state = pending.back();
        pending.pop_back();
        if (!seen.insert(state).second)
            continue;
        auto [point, owner] = state;
        const auto& step = fn.flow->points.at(point);
        const auto id = step.value;
        if (step.step == Step::Evaluate && cells.contains(id))
            cells.at(id).insert(owner);
        auto split = splits.find(id);
        const bool boundary =
            split != splits.end() &&
            (step.step == Step::Receive || step.step == Step::Yield || step.step == Step::Evaluate);
        if (boundary && id == owner)
            continue;
        if (boundary)
            split->second.parents.insert(owner);
        for (const auto& edge : step.edges) {
            if (!boundary || edge.kind == Edge::Exception)
                pending.emplace_back(edge.destination, owner);
            // A waiting child's exception is delivered through complete.
            // The caller can also fail before registration.
            if (boundary && (edge.kind != Edge::Exception || split->second.kind == Kind::Invoke))
                pending.emplace_back(edge.destination, id);
        }
    }

    std::map<unsigned, std::set<const llvm::Function*>> functions;
    if (body)
        functions[0].insert(body);
    std::map<unsigned, Origins> children;
    for (const auto& [id, split] : splits)
        for (auto parent : split.parents)
            children[parent].insert(id);
    std::vector<unsigned> work{0};
    while (!work.empty()) {
        auto current = work.back();
        work.pop_back();
        for (auto id : children[current]) {
            const auto& split = splits.at(id);
            for (auto* parent : functions[current]) {
                auto name = (originalName(*parent) + split.suffix() + std::to_string(id)).str();
                auto* child = ir.getFunction(name);
                if (child && registered(*parent, *child, split, id) &&
                    functions[id].insert(child).second)
                    work.push_back(id);
            }
        }
    }
    for (const auto& [id, origins] : cells) {
        auto& permitted = result[id];
        for (auto origin : origins)
            permitted.insert(functions[origin].begin(), functions[origin].end());
    }
}
} // namespace

CellSegments cellSegments(const RuntimeProgram& program, const llvm::Module& ir) {
    CellSegments result;
    const auto waiting = waiters(program);
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            collect(result, ir, symbol(module.name, fn.key), fn, waiting);
    return result;
}
} // namespace ebi::aot
