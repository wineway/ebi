#include "emitter.hpp"

#include <llvm/Analysis/ValueTracking.h>

#include <algorithm>
#include <ranges>

namespace ebi::aot {
namespace {
// At emission time a loop parameter can still be missing an incoming
// pointer. Check the completed graph, including selects, derived addresses
// and the output storage of earlier calls. Only an external or permanent
// backing store can survive destruction of this machine frame.
bool independent(const llvm::Value* pointer) {
    if (!pointer->getType()->isPointerTy())
        return true;
    llvm::SmallVector<const llvm::Value*> bases;
    llvm::getUnderlyingObjects(pointer, bases, nullptr, 0);
    return !bases.empty() && std::ranges::all_of(bases, [](auto* base) {
        return llvm::isa<llvm::Argument, llvm::Constant>(base);
    });
}
} // namespace

bool Emitter::compatibleTail(const Definition& callee) const {
    // Every native result destination has LLVM type ptr. Check what the
    // callee writes and what its status means before forwarding that ptr.
    if (current->function->getFunctionType() != callee.function->getFunctionType() ||
        current->function->getCallingConv() != callee.function->getCallingConv() ||
        current->callerSlot() != callee.callerSlot() || current->tagged != callee.tagged ||
        current->command != callee.command)
        return false;
    const auto& type = current->payload;
    // Numeric tags depend only on the format. Keep the full set of
    // declared domains even when two payloads have the same width.
    if (!equal(type, callee.payload) &&
        !(numericUnion(type) && numericUnion(callee.payload) &&
          std::ranges::is_permutation(type->args, callee.payload->args, equal)))
        return false;
    if (current->callerSlot())
        return true;
    if (current->tagged && !equal(current->source.output, callee.source.output)) {
        // Only the already checked numeric payload may be permuted.
        // Preserve the status convention and every error alternative.
        auto success = [](const Ty& arm, const Ty& payload) {
            return arm->kind == K::Product && arm->args.size() == 2 &&
                   arm->args[0]->kind == K::Literal && arm->args[0]->name == "ok" &&
                   equal(arm->args[1], payload);
        };
        auto same = [&](const Ty& left, const Ty& right) {
            return equal(left, right) || (success(left, type) && success(right, callee.payload));
        };
        if (!numericUnion(type) ||
            !std::ranges::equal(current->source.output->args, callee.source.output->args, same))
            return false;
    }
    return simpleInt(type) || booleanType(type) || numericUnion(type) || type->kind == K::Float ||
           type->kind == K::Literal || type->kind == K::Atom ||
           (type->kind == K::Product && !current->variantOutput && !callee.variantOutput);
}

void Emitter::loopBack(const RuntimeNode& tail, Env& env) {
    auto prepared = arguments(tail, *current, env);
    if (!prepared)
        return;
    auto& args = *prepared;
    if (args.size() != loopArgs.size())
        reject(tail->loc, "tail-call ABI mismatch");
    for (size_t i = 0; i < args.size(); ++i)
        loopArgs[i]->addIncoming(args[i], b.GetInsertBlock());
    b.CreateBr(head);
    operations.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                            {"source", tail->loc.str()},
                                            {"loop", active ? "bounded" : "checked"},
                                            {"value_id", tail->valueId},
                                            {"operation", "tail loop"},
                                            {"tail", true}});
}

// The native ABI passes tuples by address. A loop can reuse the same
// temporary for flip(L) on every turn of f(N - 1, R, flip(L)). Carrying
// that address as R and then L would overwrite a still-live tuple. After
// all backedges are known, give each affected parameter one fixed slot.
void Emitter::preserveLoopInputs(const Values& inputs) {
    llvm::SmallVector<std::pair<llvm::PHINode*, llvm::AllocaInst*>> carried;
    for (const auto& input : inputs) {
        if (input.kind != Value::Aggregate || !input.data)
            continue;
        auto* phi = llvm::dyn_cast<llvm::PHINode>(input.data);
        if (!phi || phi->getParent() != head || phi->getNumIncomingValues() < 2 || independent(phi))
            continue;
        auto* slot = temporary(storage(input.type, current->source.loc));
        slot->setName("tail.arg");
        carried.emplace_back(phi, slot);
    }
    if (carried.empty())
        return;

    // All parameter PHIs have the same predecessor order. Leave the entry
    // edge alone. Copy simultaneous arguments before changing any slot.
    auto* first = carried.front().first;
    for (unsigned edge = 1; edge < first->getNumIncomingValues(); ++edge) {
        llvm::IRBuilder<> builder(first->getIncomingBlock(edge)->getTerminator());
        llvm::SmallVector<V*> values;
        for (auto [phi, slot] : carried)
            values.push_back(builder.CreateAlignedLoad(
                slot->getAllocatedType(), phi->getIncomingValue(edge), llvm::Align(1)));
        for (size_t i = 0; i < carried.size(); ++i) {
            auto [phi, slot] = carried[i];
            builder.CreateStore(values[i], slot);
            phi->setIncomingValue(edge, slot);
        }
    }
}

bool Emitter::forwardTail(const RuntimeNode& node, const Definition& callee, std::vector<V*>& args,
                          V* dest) {
    auto* out = current->function->getArg(0);
    if (!owners.empty() || !afterScopes.empty() || (dest && dest != out) || !compatibleTail(callee))
        return false;
    const auto& loc = node->loc;
    if (runtimeContext)
        args.insert(args.begin(), runtimeContext);
    args.insert(args.begin(), out);
    auto* status = b.CreateCall(callee.function, args);
    // Finish the pointer lifetime check after every loop PHI has
    // received its backedges and before running the LLVM passes.
    tailEdges[current->function].push_back({callee.function, loc, status, operations.size()});
    returnStatus(status, status);
    auto operation = callee.callerSlot()                  ? "forward caller slot"
                     : callee.tagged                      ? "forward tagged result"
                     : callee.payload->kind == K::Product ? "forward tuple result"
                                                          : "forward scalar result";
    operations.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                            {"source", loc.str()},
                                            {"value_id", node->valueId},
                                            {"operation", operation},
                                            {"target", callee.function->getName().str()},
                                            {"tail", true}});
    return true;
}

// Returning adapters are legal off cycles. Compute the components once,
// without a recursive compiler walk or a reachability search per adapter.
void Emitter::finalizeTailCalls() {
    using Function = llvm::Function*;
    std::map<Function, std::vector<Function>> reverse;
    for (const auto& [caller, edges] : tailEdges)
        for (const auto& edge : edges)
            reverse[edge.callee].push_back(caller);

    std::vector<Function> order;
    std::set<Function> seen;
    for (const auto& [root, _] : tailEdges) {
        if (!seen.insert(root).second)
            continue;
        std::vector<std::pair<Function, size_t>> pending{{root, 0}};
        while (!pending.empty()) {
            auto& [fn, index] = pending.back();
            auto it = tailEdges.find(fn);
            if (it == tailEdges.end() || index == it->second.size()) {
                order.push_back(fn);
                pending.pop_back();
                continue;
            }
            auto callee = it->second[index++].callee;
            if (seen.insert(callee).second)
                pending.emplace_back(callee, 0);
        }
    }

    std::map<Function, Function> component;
    for (auto root : std::views::reverse(order)) {
        if (!component.emplace(root, root).second)
            continue;
        std::vector<Function> pending{root};
        while (!pending.empty()) {
            auto fn = pending.back();
            pending.pop_back();
            for (auto caller : reverse[fn])
                if (component.emplace(caller, root).second)
                    pending.push_back(caller);
        }
    }

    for (const auto& [caller, edges] : tailEdges) {
        for (const auto& edge : edges) {
            const bool recursive = component.at(caller) == component.at(edge.callee);
            auto* call = edge.transfer;
            if (!call) {
                if (recursive)
                    reject(edge.loc, "recursive tail transfer requires a compatible ABI");
                continue;
            }
            if (std::ranges::all_of(call->args(), independent)) {
                call->setTailCallKind(llvm::CallInst::TCK_MustTail);
                continue;
            }
            if (recursive)
                reject(edge.loc, "recursive tail transfer would outlive native argument storage");
            // This adapter forwards the destination but must keep its own
            // native argument storage alive until the callee returns.
            call->setTailCallKind(llvm::CallInst::TCK_NoTail);
            (*operations[edge.operation].getAsObject())["tail"] = false;
        }
    }
}
} // namespace ebi::aot
