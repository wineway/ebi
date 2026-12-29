#include "../runtime/ebi_runtime.h"
#include "continuation.hpp"

namespace ebi::aot {
// Enter a statically resolved, potentially waiting function. A tail call
// forwards the caller's destination. Otherwise the runtime holds the
// completion callback until the child returns on the owning fiber.
void Emitter::invoke(const RuntimeNode& call, const RuntimeNode& match, const RuntimeNodes& rest,
                     Env& env) {
    const auto& loc = call->loc;
    const auto& callee = target(call, true);
    if (!runtimeContext || inGuard || callee.tagged)
        reject(loc, "waiting calls require a process and an untagged result");
    for (const auto& input : callee.source.inputs) {
        auto domain = scalarDomain(input);
        if (!integerDomain(domain) && domain->kind != K::Float && !booleanType(domain) &&
            !(processes && domain->kind == K::Pid))
            reject(loc, "waiting calls require numeric arguments or booleans");
    }
    T* type = nullptr;
    if (!callee.callerSlot()) {
        if (!integerDomain(callee.payload) && callee.payload->kind != K::Float &&
            !booleanType(callee.payload))
            reject(loc, "waiting calls require a numeric, boolean or caller-slot result");
        type = storage(callee.payload, loc);
        if (output.getDataLayout().getTypeAllocSize(type).getFixedValue() >
            EBI_RT_FRAME_RESULT_BYTES)
            reject(loc, "a waiting scalar result exceeds the continuation ABI");
    }

    auto prepared = arguments(call, callee, env, CallSite::Waiting);
    if (!prepared)
        return;
    auto& args = prepared->values;
    auto* slot = prepared->resultSlot;
    auto* out = current->function->getArg(0);
    bool tail = call->tail && !match && rest.empty() && afterScopes.empty() && !current->tagged &&
                callee.callerSlot() == current->callerSlot() &&
                sameNativeType(callee.payload, current->payload);
    bool recursive = current->waitGroup && callee.waitGroup == current->waitGroup;
    llvm::json::Object info{{"source", loc.str()},
                            {"value_id", call->valueId},
                            {"function", current->function->getName().str()},
                            {"target", callee.function->getName().str()},
                            {"tail", tail},
                            {"recursive", recursive},
                            {"slot", callee.callerSlot()}};
    if (call->tail && slot && (!tail || slot != out))
        reject(loc, "waiting tail call requires an identical caller slot");
    // A source tail transfer cannot retain an adapter frame on each turn.
    if (recursive && call->tail && !tail)
        reject(loc, "recursive waiting tail transfer requires a compatible result");
    if (tail) {
        if (!owners.empty())
            reject(loc, "waiting tail transfer retains an owner");
        args.insert(args.begin(), {out, runtimeContext});
        auto* transfer = b.CreateCall(callee.function, args);
        if (current->function->getFunctionType() == callee.function->getFunctionType())
            transfer->setTailCallKind(llvm::CallInst::TCK_MustTail);
        returnStatus(transfer, transfer);
        invokes.push_back(std::move(info));
        return;
    }

    // Evaluate arguments and reserve a caller-owned result slot exactly
    // once. A failed preparation cannot enter the child.
    Continuation saved(*this, call, env);
    for (auto* arg : args) {
        if (!arg->getType()->isIntegerTy() && !arg->getType()->isFloatingPointTy())
            reject(loc, "cannot preserve a borrowed argument across a waiting call");
        saved.add(arg);
    }
    auto* ptr = b.getPtrTy();
    auto* status = b.getInt32Ty();
    auto* start = saved.callback(call, ".start.", {ptr, ptr, ptr});
    auto* complete = saved.callback(call, ".complete.", {ptr, ptr, ptr, ptr, status});
    complete->getArg(3)->setName("child.out");
    complete->getArg(4)->setName("child.status");
    info["start"] = start->getName().str();
    info["callback"] = complete->getName().str();
    invokes.push_back(saved.report(std::move(info)));

    saved.start(start, callee.function, args);
    auto* dest = slot ? slot : llvm::ConstantPointerNull::get(ptr);
    b.CreateRet(saved.schedule("invoke_frame", {out, runtimeContext, dest}, {start, complete}));
    saved.resume(complete, [&](Env& bindings) {
        propagate(complete->getArg(4), false);
        auto result = slot ? stackValue(callee.payload, saved.get(slot), loc)
                           : unpack(callee.payload,
                                    b.CreateAlignedLoad(type, complete->getArg(3), llvm::Align(1)),
                                    nullptr, loc);
        if (match)
            pattern(match, result, bindings, nullptr);
        if (rest.empty())
            finish(result, loc);
        else
            sequence(rest, bindings);
    });
}
} // namespace ebi::aot
