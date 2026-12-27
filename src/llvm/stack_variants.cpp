#include "stack_variants.hpp"
#include "../runtime/ebi_runtime.h"
#include "lower.hpp"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Local.h>

#include <set>

namespace ebi::aot {
namespace {
using Fn = llvm::Function;
using Builder = llvm::IRBuilder<>;
using Functions = std::set<Fn*>;
using Variants = std::map<Fn*, Fn*>;

std::vector<llvm::CallInst*> callsTo(Fn& fn, llvm::StringRef name) {
    std::vector<llvm::CallInst*> result;
    for (auto& instruction : llvm::instructions(fn))
        if (auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction))
            if (auto* callee = call->getCalledFunction(); callee && callee->getName() == name)
                result.push_back(call);
    return result;
}

void privateBody(Fn& fn, llvm::StringRef name) {
    fn.setName(name);
    fn.setLinkage(Fn::InternalLinkage);
    fn.setVisibility(Fn::DefaultVisibility);
    fn.setDSOLocal(true);
    // No optimizer may hoist these allocations into the dispatch prologue.
    fn.addFnAttr(llvm::Attribute::NoInline);
    fn.addFnAttr(llvm::Attribute::NoRedZone);
}

Fn* cloneBody(Fn& original, const llvm::Twine& name) {
    llvm::ValueToValueMapTy mapping;
    auto* copy = llvm::CloneFunction(&original, mapping);
    privateBody(*copy, name.str());
    return copy;
}

Fn* specialize(Fn& original, StackChoice& choice) {
    auto& module = *original.getParent();
    auto& context = module.getContext();
    auto* native = cloneBody(original, choice.symbol + ".native");
    choice.native = native->getName().str();

    Builder slots(&native->getEntryBlock(), native->getEntryBlock().begin());
    for (auto* site : callsTo(*native, "ebi_rt_v1_stack_push")) {
        auto bytes = llvm::cast<llvm::ConstantInt>(site->getArgOperand(2))->getZExtValue();
        auto align = llvm::cast<llvm::ConstantInt>(site->getArgOperand(3))->getZExtValue();
        // Even a zero-byte logical allocation needs its own address.
        auto* data = llvm::ArrayType::get(slots.getInt8Ty(), std::max<uint64_t>(bytes, 1));
        auto* cell = slots.CreateAlloca(data, nullptr, "native.slot");
        cell->setAlignment(llvm::Align(align));
        site->setArgOperand(4, cell);
    }

    auto* gate = Fn::Create(original.getFunctionType(), original.getLinkage(), "", module);
    gate->copyAttributesFrom(&original);
    gate->takeName(&original);
    gate->addFnAttr(llvm::Attribute::NoInline);
    original.replaceAllUsesWith(gate);
    privateBody(original, choice.symbol + ".process");

    Builder b(llvm::BasicBlock::Create(context, "entry", gate));
    auto* granted = llvm::BasicBlock::Create(context, "sync", gate);
    auto* fallback = llvm::BasicBlock::Create(context, "process", gate);
    auto* ctx = gate->getArg(1);
    auto* ptr = b.getPtrTy();
    auto* wide = b.getInt64Ty();
    auto* status = b.getInt32Ty();
    auto enter = module.getOrInsertFunction("ebi_rt_v1_sync_enter", status, ptr, wide, wide);
    auto leave = module.getOrInsertFunction("ebi_rt_v1_sync_leave", status, ptr);
    // No executable is published with the provisional reservation. Even
    // unbound IR must fail closed if passed to a matching runtime.
    auto* check =
        b.CreateCall(enter, {ctx, b.getInt64(UINT64_MAX), b.getInt64(*choice.effects.work)});
    b.CreateCondBr(b.CreateIsNull(check), granted, fallback);

    llvm::SmallVector<llvm::Value*> args;
    for (auto& arg : gate->args())
        args.push_back(&arg);
    b.SetInsertPoint(granted);
    auto* code = b.CreateCall(native, args);
    b.CreateCall(leave, {ctx});
    b.CreateRet(code);
    b.SetInsertPoint(fallback);
    b.CreateRet(b.CreateCall(&original, args));
    return gate;
}

void useProcess(llvm::CallInst& call) {
    auto* block = call.getParent();
    auto* function = call.getFunction();
    call.replaceAllUsesWith(llvm::ConstantInt::get(call.getType(), EBI_RT_BADARG));
    call.eraseFromParent();
    // At -O0 the branch can still test an icmp of two constants.
    llvm::SimplifyInstructionsInBlock(block);
    llvm::ConstantFoldTerminator(block, true);
    llvm::removeUnreachableBlocks(*function);
}

// Walk backwards through direct callers to find the paths to a guard.
Functions callersOf(const Variants& bodies, const Functions& intermediates) {
    std::vector<Fn*> work;
    for (const auto& [gate, _] : bodies)
        work.push_back(gate);
    Functions routes;
    for (size_t i = 0; i < work.size(); ++i)
        for (auto* use : work[i]->users())
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(use)) {
                auto* parent = call->getFunction();
                if (call->getCalledFunction() == work[i] && intermediates.contains(parent) &&
                    routes.insert(parent).second)
                    work.push_back(parent);
            }

    return routes;
}

// Only callers inside a grant may bypass the inner guard and use its
// native body. The ordinary copies still dispatch on their own budget.
void linkNativeCalls(llvm::Module& module, Variants& bodies, const Functions& intermediates) {
    auto routes = callersOf(bodies, intermediates);
    // Clone on first use in stable module and instruction order. A single
    // nested copy serves all callers; unrelated helpers stay unchanged.
    std::vector<Fn*> work;
    for (auto& fn : module)
        if (auto it = bodies.find(&fn); it != bodies.end())
            work.push_back(it->second);
    for (size_t i = 0; i < work.size(); ++i) {
        for (auto& inst : llvm::instructions(work[i])) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
            if (!call)
                continue;
            auto* target = call->getCalledFunction();
            if (routes.erase(target)) {
                auto* copy = cloneBody(*target, target->getName() + ".nested");
                bodies.emplace(target, copy);
                work.push_back(copy);
            }
            if (auto it = bodies.find(target); it != bodies.end())
                call->setCalledFunction(it->second);
        }
    }
}

} // namespace

StackChoices specializeStacks(const RuntimeProgram& program, llvm::Module& module) {
    StackChoices choices;
    if (!needsStack(program))
        return choices;
    auto summaries =
        analyzeSuspension(program, {.stackArrayTupleStores = true, .fixedArrayLoads = true});
    Variants bodies;
    Functions intermediates;
    std::map<std::string, std::vector<Fn*>> continuations;
    for (auto& fn : module) {
        auto [root, suffix] = fn.getName().split('.');
        if ((suffix.starts_with("resume.") || suffix.starts_with("complete.") ||
             suffix.starts_with("yield.")) &&
            !callsTo(fn, "ebi_rt_v1_stack_push").empty())
            continuations[root.str()].push_back(&fn);
    }
    for (const auto& owner : program.modules) {
        for (const auto& source : owner.functions) {
            auto name = symbol(owner.name, source.key);
            auto* fn = module.getFunction(name);
            if (!fn)
                continue;
            // Each resumed segment is a separate LLVM function. Its own
            // slots follow the original activation, even when every push
            // happens after the first suspension.
            if (auto it = continuations.find(name); it != continuations.end())
                for (auto* segment : it->second) {
                    auto effects = summaries.at({owner.name, source.key});
                    effects.noSuspend = false;
                    if (effects.reason.empty())
                        effects.reason = "resumable activation";
                    auto& resumed = choices.emplace_back(segment->getName().str(), source.loc.str(),
                                                         std::move(effects));
                    resumed.reason = resumed.effects.reason;
                }
            auto pushes = callsTo(*fn, "ebi_rt_v1_stack_push");
            if (pushes.empty()) {
                const auto& effects = summaries.at({owner.name, source.key});
                if (effects.noSuspend && effects.work)
                    intermediates.insert(fn);
                continue;
            }
            auto& choice = choices.emplace_back(name, source.loc.str(),
                                                summaries.at({owner.name, source.key}));
            if (!choice.effects.noSuspend || !choice.effects.work) {
                choice.reason = choice.effects.reason;
                continue;
            }
            // Very large constants can exceed the target's addressing and
            // frame-index limits. Preserve the ordinary process allocation.
            uint64_t capacity = EBI_RT_STACK_DEFAULT_QUOTA;
            for (const auto* push : pushes) {
                auto n = llvm::cast<llvm::ConstantInt>(push->getArgOperand(2))->getZExtValue();
                auto align = llvm::cast<llvm::ConstantInt>(push->getArgOperand(3))->getZExtValue();
                if (n > capacity || align > capacity - n) {
                    choice.reason = "static frame exceeds the native optimization budget";
                    break;
                }
                capacity -= n + align;
            }
            if (!choice.reason.empty())
                continue;
            auto* gate = specialize(*fn, choice);
            bodies.emplace(gate, module.getFunction(choice.native));
        }
    }
    // A nested synchronous call uses the outer grant. Its stack and work
    // are included in the outer bounds. Calls from a waiting function or
    // a resumed segment still reach the callee gate. A new grant covers
    // only its own nonescaping objects and ends before the next wait.
    linkNativeCalls(module, bodies, intermediates);
    return choices;
}

// A host invocation pins the process until all raw accesses finish. Calls
// from the same module keep using the existing body, not a reentrant host
// entry. The owner leaves the interval before retiring the process stack.
void protectProcessEntries(llvm::Module& module) {
    std::vector<Fn*> entries;
    for (auto& fn : module)
        if (!fn.isDeclaration() && fn.hasExternalLinkage() && !fn.hasHiddenVisibility())
            entries.push_back(&fn);
    for (auto* body : entries) {
        auto name = body->getName().str();
        auto* gate = Fn::Create(body->getFunctionType(), Fn::ExternalLinkage, "", module);
        gate->copyAttributesFrom(body);
        gate->takeName(body);
        body->setName(name + ".owned");
        body->setLinkage(Fn::InternalLinkage);
        body->setDSOLocal(true);
        auto& ctx = module.getContext();
        Builder b(llvm::BasicBlock::Create(ctx, "entry", gate));
        auto* run = llvm::BasicBlock::Create(ctx, "execute", gate);
        auto* failed = llvm::BasicBlock::Create(ctx, "unavailable", gate);
        auto* context = gate->getArg(1);
        auto acquire =
            module.getOrInsertFunction("ebi_rt_v1_process_enter", b.getInt32Ty(), b.getPtrTy());
        auto release =
            module.getOrInsertFunction("ebi_rt_v1_process_leave", b.getInt32Ty(), b.getPtrTy());
        auto* status = b.CreateCall(acquire, {context});
        b.CreateCondBr(b.CreateIsNull(status), run, failed);
        b.SetInsertPoint(failed);
        auto* error = b.CreateSelect(b.CreateICmpEQ(status, b.getInt32(EBI_RT_CLOSED)),
                                     b.getInt32(Closed), b.getInt32(NotOwner));
        b.CreateRet(b.CreateSelect(b.CreateIsNull(context), b.getInt32(BadArgument), error));
        b.SetInsertPoint(run);
        llvm::SmallVector<llvm::Value*> args;
        for (auto& arg : gate->args())
            args.push_back(&arg);
        auto* result = b.CreateCall(body, args);
        b.CreateCall(release, {context});
        b.CreateRet(result);
    }
}

// First measure a clone of the optimized module. Bind before re-emission,
// then verify again using the actual object. Missing or changed evidence
// disables only the affected entry and never replays an operation.
bool bindStackFrames(llvm::Module& module, const FrameSizes& frames, StackChoices& choices) {
    bool changed = false;
    for (auto& choice : choices) {
        if (choice.native.empty() || !choice.reason.empty())
            continue;
        auto* entry = module.getFunction(choice.symbol + ".owned");
        if (!entry)
            entry = module.getFunction(choice.symbol);
        if (!entry || entry->isDeclaration()) {
            choice.reason = "unused entry removed by optimization";
            continue;
        }
        auto guards = callsTo(*entry, "ebi_rt_v1_sync_enter");
        if (guards.size() != 1)
            throw Error("E_LLVM_ARTIFACT: expected one native stack guard in " + choice.symbol);
        auto* guard = guards.front();
        auto bound = nativeFrameBound(module, frames, choice.native);
        if (!bound.bytes || (choice.request && *bound.bytes > *choice.request)) {
            choice.reason = bound.bytes ? "final frame exceeded its verified bound" : bound.reason;
            choice.request.reset();
            choice.measured.reset();
            useProcess(*guard);
            if (auto* body = module.getFunction(choice.native);
                body && body->hasLocalLinkage() && body->use_empty())
                body->eraseFromParent();
            changed = true;
            continue;
        }
        choice.measured = bound.bytes;
        if (!choice.request) {
            choice.request = bound.bytes;
            guard->setArgOperand(
                1, llvm::ConstantInt::get(guard->getArgOperand(1)->getType(), *choice.request));
            changed = true;
        }
    }
    return changed;
}

llvm::json::Array stackSelection(const StackChoices& choices) {
    llvm::json::Array report;
    auto number = [](std::optional<uint64_t> n) -> llvm::json::Value {
        if (n)
            return *n;
        return nullptr;
    };
    for (const auto& choice : choices) {
        const auto& summary = choice.effects;
        report.push_back(llvm::json::Object{
            {"source", choice.source},
            {"symbol", choice.symbol},
            {"no_suspend", summary.noSuspend},
            {"work", number(summary.work)},
            {"native_frame_bytes", number(choice.request)},
            {"machine_frame_bytes", number(choice.measured)},
            {"strategy", choice.request ? "native-if-granted" : "process"},
            {"reason", choice.request
                           ? "requires non-preemption, same worker, budget and stack headroom"
                           : choice.reason},
            {"effect_location", summary.location.file.empty() ? "" : summary.location.str()}});
    }
    return report;
}
} // namespace ebi::aot
