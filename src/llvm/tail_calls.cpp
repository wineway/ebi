#include "emitter.hpp"
#include "record_reuse_ir.hpp"

#include <llvm/Analysis/ValueTracking.h>

#include <algorithm>
#include <functional>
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

// The callee can have a stronger postcondition than the caller. Check
// each operand in delivery order, from the producer to its destination.
// Never infer compatibility from a shared LLVM type or total byte count.
bool Emitter::refinedResult(const Definition& callee) {
    if (current->callerSlot() || current->command)
        return false;
    const auto& source = callee.payload;
    const auto& destination = current->payload;
    if (!subtype(source, destination) || !preservesRecords(source, destination))
        return false;

    auto sameCarrier = [](const IntegerStorage& from, const IntegerStorage& to) {
        return from.width == to.width && from.isSigned == to.isSigned &&
               subtype(from.members, to.members);
    };
    const auto& loc = callee.source.loc;
    auto sameNumericCarrier = [&](const Ty& from, const Ty& to) {
        if (!numericUnion(from) || !numericUnion(to) || !subtype(from, to))
            return false;
        const auto a = numericLayout(from, loc);
        const auto target = numericLayout(to, loc);
        return a.slot == target.slot && a.formats == target.formats &&
               (!a.integers || (target.integers && sameCarrier(*a.integers, *target.integers)));
    };
    auto fields = [&](this auto&& self, const Ty& from, const Ty& to) -> bool {
        if (from->usageLimit != UsageLimit::None || to->usageLimit != UsageLimit::None)
            return false;
        if (integerDomain(from) || integerDomain(to)) {
            if (from->layout || to->layout)
                return sameNativeType(from, to);
            return integerDomain(from) && integerDomain(to) && subtype(from, to) &&
                   sameCarrier(integerStorage(from, loc), integerStorage(to, loc));
        }
        if (from->kind != to->kind)
            return false;
        if (numericUnion(from) || numericUnion(to))
            return sameNumericCarrier(from, to);
        if (from->kind == K::Literal || from->kind == K::Float || from->kind == K::Adt)
            return sameNativeType(from, to);
        // Compare declaration identity and the ordered children. A
        // permutation of constructors changes the meaning of a tag.
        if ((from->kind != K::Product && from->kind != K::Union) || !sameTypeHead(from, to))
            return false;
        if (record(from) && (!from->layout || !to->layout ||
                             !std::ranges::equal(from->layout->fieldStorage,
                                                 to->layout->fieldStorage, sameNativeType)))
            return false;
        return std::ranges::equal(from->args, to->args, self);
    };
    if (!fields(source, destination))
        return false;

    if (const auto& from = callee.variantOutput) {
        const auto& to = *current->variantOutput;
        return from->storage == to.storage && from->slots == to.slots &&
               from->discriminant == to.discriminant && from->zeroArm == to.zeroArm;
    }
    if (callee.imageOutput) {
        auto sameLayout = [](this auto&& self, const NativeImage& from,
                             const NativeImage& to) -> bool {
            return from.kind == to.kind && from.layout.size == to.layout.size &&
                   from.layout.alignment == to.layout.alignment &&
                   from.layout.offsets == to.layout.offsets &&
                   std::ranges::equal(from.fields, to.fields, self);
        };
        return sameLayout(*callee.imageOutput, *current->imageOutput);
    }
    return storage(source, loc) == storage(destination, loc);
}

bool Emitter::compatibleTail(const Definition& callee) {
    // Every native result destination has LLVM type ptr. Check what the
    // callee writes and what its status means before forwarding that ptr.
    if (current->function->getFunctionType() != callee.function->getFunctionType() ||
        current->function->getCallingConv() != callee.function->getCallingConv() ||
        current->callerSlot() != callee.callerSlot() || current->tagged != callee.tagged ||
        current->command != callee.command ||
        current->imageOutput.has_value() != callee.imageOutput.has_value() ||
        current->variantOutput.has_value() != callee.variantOutput.has_value())
        return false;
    const auto& type = current->payload;
    // A mixed number has format-based tags, independent of declaration
    // order. Other variants have declaration-based ordinals.
    const bool identical = sameNativeType(type, callee.payload);
    const bool permutation =
        !identical && numericUnion(type) && numericUnion(callee.payload) &&
        std::ranges::is_permutation(type->args, callee.payload->args, sameNativeType);
    const bool refined = !identical && !permutation && refinedResult(callee);
    if (!identical && !permutation && !refined)
        return false;
    if (current->callerSlot())
        return true;
    if (current->tagged && !equal(current->source.output, callee.source.output)) {
        // Only the successful payload can use the proof above. Preserve
        // the status convention and every error alternative verbatim.
        auto success = [](const Ty& arm, const Ty& payload) {
            return arm->kind == K::Product && arm->args.size() == 2 &&
                   arm->args[0]->kind == K::Literal && arm->args[0]->name == "ok" &&
                   equal(arm->args[1], payload);
        };
        auto same = [&](const Ty& left, const Ty& right) {
            return sameNativeType(left, right) ||
                   (success(left, type) && success(right, callee.payload));
        };
        if ((!refined && !numericUnion(type)) ||
            !std::ranges::equal(current->source.output->args, callee.source.output->args, same))
            return false;
    }
    return current->imageOutput || current->variantOutput || integerDomain(type) ||
           booleanType(type) || numericUnion(type) || type->kind == K::Float ||
           type->kind == K::Literal || type->kind == K::Atom ||
           (type->kind == K::Product && !current->variantOutput && !callee.variantOutput);
}

void Emitter::loopBack(const RuntimeNode& tail, Env& env) {
    auto prepared = arguments(tail, *current, env, CallSite::Loop);
    if (!prepared)
        return;
    if (!owners.empty())
        reject(tail->loc, "recursive tail call retains a borrowed native owner");
    auto& args = prepared->values;
    if (args.size() != loopArgs.size())
        reject(tail->loc, "tail-call ABI mismatch");
    for (size_t i = 0; i < args.size(); ++i)
        loopArgs[i]->addIncoming(args[i], b.GetInsertBlock());
    if (recordTrace)
        recordTrace->noteBackedge(current->source, *tail, *b.GetInsertBlock());
    auto* back = b.CreateBr(head);
    if (current->recordLoop && current->recordLoop->countdown.tail == tail.get()) {
        // Keep the single-step descent available to the optimized IR and
        // machine audits. Neither audit uses the hint as evidence.
        auto* hint =
            llvm::MDNode::get(context, llvm::MDString::get(context, "llvm.loop.unroll.disable"));
        auto* id = llvm::MDNode::getDistinct(context, {nullptr, hint});
        id->replaceOperandWith(0, id);
        back->setMetadata(llvm::LLVMContext::MD_loop, id);
    }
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
    // Only the proven, simultaneous permutation may retain these addresses.
    // If emission produced any other edge, preserve the ordinary copies.
    // The independent target audit then disqualifies the changed plan.
    const auto* loop = current->recordLoop;
    auto returnsSlot = [&](const auto& move) {
        auto [dest, source] = move;
        return dest < loopArgs.size() && source < loopArgs.size() &&
               loopArgs[dest]->getNumIncomingValues() == 2 &&
               loopArgs[dest]->getIncomingValue(1) == loopArgs[source];
    };
    const bool rotate = loop && std::ranges::all_of(loop->moves, returnsSlot);

    llvm::SmallVector<std::pair<llvm::PHINode*, llvm::AllocaInst*>> carried;
    for (unsigned i = 0; i < inputs.size(); ++i) {
        const auto& input = inputs[i];
        if (input.kind != Value::Aggregate || !input.data)
            continue;
        if (rotate && loop->moves.contains(i) && input.data == loopArgs[i])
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
    if (conditionalInputs)
        noteMarkedCall(node, *status);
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

namespace {
using NativeFunction = llvm::Function*;
using Components = std::map<NativeFunction, NativeFunction>;

// Both graphs need the same cycle test. Bound compiler stack use even for
// deep call chains and avoid doing a reachability search for every adapter.
template <class Graph, class Target>
Components components(const Graph& graph, Target target) {
    std::map<NativeFunction, std::vector<NativeFunction>> reverse;
    for (const auto& [caller, edges] : graph)
        for (const auto& edge : edges)
            reverse[target(edge)].push_back(caller);

    std::vector<NativeFunction> order;
    std::set<NativeFunction> seen;
    for (const auto& [root, _] : graph) {
        if (!seen.insert(root).second)
            continue;
        std::vector<std::pair<NativeFunction, size_t>> pending{{root, 0}};
        while (!pending.empty()) {
            auto& [fn, index] = pending.back();
            auto it = graph.find(fn);
            if (it == graph.end() || index == it->second.size()) {
                order.push_back(fn);
                pending.pop_back();
                continue;
            }
            auto callee = target(it->second[index++]);
            if (seen.insert(callee).second)
                pending.emplace_back(callee, 0);
        }
    }

    Components component;
    for (auto root : std::views::reverse(order)) {
        if (!component.emplace(root, root).second)
            continue;
        std::vector<NativeFunction> pending{root};
        while (!pending.empty()) {
            auto fn = pending.back();
            pending.pop_back();
            for (auto caller : reverse[fn])
                if (component.emplace(caller, root).second)
                    pending.push_back(caller);
        }
    }

    return component;
}

// The full graph includes ordinary calls in resolved callbacks and expanded
// bodies. A path back through one of them can retain a fresh owner per turn
// even when the tail-only graph is acyclic.
Components callComponents(llvm::Module& module) {
    std::map<NativeFunction, std::vector<NativeFunction>> calls;
    for (auto& caller : module)
        for (auto& block : caller)
            for (auto& instruction : block)
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                    if (auto* callee = call->getCalledFunction();
                        callee && !callee->isDeclaration())
                        calls[&caller].push_back(callee);
    return components(calls, std::identity{});
}
} // namespace

void Emitter::finalizeTailCalls() {
    // Diagnose retained loans first. Otherwise an unrelated ABI mismatch
    // on the return path could hide the reason a tail jump is impossible.
    std::optional<Components> calls;
    for (const auto& [caller, edges] : tailEdges)
        for (const auto& edge : edges)
            if (edge.retainsOwners) {
                if (!calls)
                    calls = callComponents(output);
                if (calls->at(caller) == calls->at(edge.callee))
                    reject(edge.loc, "recursive tail call retains a borrowed native owner");
            }

    const auto component = components(tailEdges, [](const TailEdge& edge) { return edge.callee; });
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
