#include "emitter.hpp"
#include "record_reuse_ir.hpp"

#include <llvm/IR/Verifier.h>

namespace ebi::aot {
bool hasRecordUpdates(const RuntimeModule& module) {
    return std::ranges::any_of(module.functions, [](const RuntimeFunction& fn) {
        return fn.output && record(fn.output) &&
               std::ranges::any_of(fn.inputs, [](const Ty& type) { return type && record(type); });
    });
}

std::string recordWriterSymbol(const std::string& module, const RecordReuseChain& chain) {
    return symbol(module, chain.helper->key) + ".local." + std::to_string(chain.call->valueId);
}

// Share one private implementation per selected function and one writer per
// final call site. Their declarations and bodies have a stable source order.
void Emitter::declareLocalUpdates() {
    std::map<Key, const RecordReuseSite*> selected;
    for (const auto& [_, site] : *recordPlan) {
        if (!site.reason.empty())
            continue;
        if (site.loop) {
            auto& caller = definitions.at({owner.name, site.caller->key});
            if (&caller.source != site.caller ||
                (caller.recordLoop && caller.recordLoop != site.loop.get()))
                return;
            caller.recordLoop = site.loop.get();
        }
        auto [it, fresh] = selected.try_emplace(site.callee->key, &site);
        const auto& prior = *it->second;
        if (!fresh &&
            (prior.input != site.input || prior.writes != site.writes ||
             bool(prior.chain) != bool(site.chain) || (site.chain && *prior.chain != *site.chain)))
            return; // conflicting summaries cannot authorize a shared body
    }

    auto declareBody = [&](const RuntimeFunction& fn, const std::string& name,
                           const RecordReuseSite* site, const RecordReuseChain* writer) {
        auto found = definitions.find({owner.name, fn.key});
        if (found == definitions.end() || localUpdates.contains(name))
            return;
        const auto& value = found->second;
        auto* ordinary = value.function;
        const auto input = writer ? writer->input : site->input;
        if (&value.source != &fn || fn.exported || fn.checkedExport || value.tagged ||
            value.imageOutput || value.variantOutput || !ordinary->hasLocalLinkage() ||
            ordinary->arg_size() != fn.inputs.size() + 1 || input >= fn.inputs.size() ||
            !ordinary->getArg(input + 1)->getType()->isPointerTy())
            return;

        // Argument zero is now a readable and writable working slot. Do not
        // copy any pointer, initialization or aliasing promises from either
        // ordinary parameter.
        llvm::SmallVector<T*> args(ordinary->getFunctionType()->params());
        args.erase(args.begin() + input + 1);
        if (writer)
            args.push_back(b.getInt1Ty());
        auto* type = llvm::FunctionType::get(ordinary->getReturnType(), args, false);
        auto* local = llvm::Function::Create(type, llvm::Function::InternalLinkage, name, output);
        local->getArg(0)->setName("slot");
        if (writer)
            local->getArg(args.size() - 1)->setName("choice");
        local->addFnAttr(llvm::Attribute::NoUnwind);
        if (!allowInline)
            local->addFnAttr(llvm::Attribute::NoInline);
        auto& body = localUpdates.emplace(name, value).first->second;
        body.function = local;
        body.update = site;
        body.writer = writer;
    };
    for (const auto& [key, site] : selected) {
        declareBody(*site->callee, symbol(owner.name, key) + ".local", site, nullptr);
        if (const auto* chain = site->chain.get())
            declareBody(*chain->helper, recordWriterSymbol(owner.name, *chain), nullptr, chain);
    }
}

// A terminal writer sees the very same working address. Its payload may
// still refer to this frame, so keep the caller alive and return its status
// directly. All argument evaluation and preparation has already happened.
bool Emitter::forwardRecord(const RuntimeNode& node, const Definition& callee,
                            std::vector<V*>& args) {
    const auto& chain = *current->update->chain;
    auto* slot = current->function->getArg(0);
    if (chain.call != node.get() || chain.helper != &callee.source || !node->tail ||
        !recordChoice || !recordChoice->getType()->isIntegerTy(1) || specialized() || active ||
        runtimeContext || !owners.empty() || !afterScopes.empty() ||
        args.size() != callee.source.inputs.size() || chain.input >= args.size() ||
        args[chain.input] != slot)
        return false;
    auto writer = localUpdates.find(recordWriterSymbol(owner.name, chain));
    if (writer == localUpdates.end() || writer->second.writer != &chain)
        return false;

    auto* target = writer->second.function;
    args.erase(args.begin() + chain.input);
    args.insert(args.begin(), slot);
    args.push_back(recordChoice);
    reportOperation(node, false);
    tailEdges[current->function].push_back({target, node->loc});
    auto* status = b.CreateCall(target, args);
    if (conditionalInputs)
        noteMarkedCall(node, *status);
    status->setTailCallKind(llvm::CallInst::TCK_NoTail);
    if (recordTrace)
        recordTrace->noteCall(current->source, *node, *status);
    returnStatus(status);
    return true;
}

llvm::Function* Emitter::localUpdate(const RuntimeNode& call, const Definition& callee,
                                     std::vector<V*>& args, V*& slot, T* type) {
    const auto choice = recordPlan->find(call.get());
    if (choice == recordPlan->end() || !choice->second.reason.empty() || current->update ||
        current->writer || call->tail || specialized() || active || runtimeContext)
        return callee.function;

    const auto& site = choice->second;
    const auto local = localUpdates.find(callee.function->getName().str() + ".local");
    if (site.caller != &current->source || site.callee != &callee.source ||
        local == localUpdates.end() || site.input >= args.size())
        return callee.function;
    auto* address = args[site.input];
    auto* entry = address;
    if (site.loop) {
        if (site.loop.get() != current->recordLoop || !site.loop->updates.contains(call.get()))
            return callee.function;
        auto input = site.loop->updates.at(call.get());
        if (input >= loopArgs.size() || address != loopArgs[input])
            return callee.function;
        entry = loopArgs[input]->getIncomingValue(0);
    }
    auto* initial = llvm::dyn_cast<llvm::AllocaInst>(entry);
    if (!initial || !initial->isStaticAlloca() || initial->getFunction() != current->function ||
        initial->getAllocatedType() != type)
        return callee.function;

    // All operands, including the old input, have been prepared exactly once.
    // The fresh readPayload after status propagation produces the new version.
    slot = address;
    args.erase(args.begin() + site.input);
    return local->second.function;
}

// After validation, keep the loop's working pointer in its caller. Fold
// the private aggregate read into the update instead of carrying all the
// fields across a call in the loop. Both attributes belong to call sites.
void RecordReuseIR::planLoopInlining(const RuntimeModule& owner, llvm::Module& ir,
                                     const RecordReusePlan& sites) const {
    using Call = llvm::CallInst;
    using Function = llvm::Function;
    auto optional = [](const Call& call) {
        return !call.hasFnAttr(llvm::Attribute::NoInline) &&
               !call.hasFnAttr(llvm::Attribute::AlwaysInline);
    };
    std::set<const llvm::User*> selected;
    std::map<const Function*, const RecordReuseChain*> updates;
    for (const auto& [node, site] : sites)
        if (site.reason.empty() && site.loop && site.chain) {
            auto* from = ir.getFunction(symbol(owner.name, site.caller->key));
            auto* call = calls.at({site.caller, node, from});
            if (optional(*call)) {
                selected.insert(call);
                updates.emplace(call->getCalledFunction(), site.chain.get());
            }
        }
    // A private update shared with any other caller keeps its ordinary
    // optimization policy, including all calls inside the update.
    std::erase_if(updates, [&](const auto& entry) {
        return !llvm::all_of(entry.first->users(),
                             [&](auto* use) { return selected.contains(use); });
    });
    if (updates.empty())
        return;

    std::map<Function*, const RuntimeFunction*> sources;
    for (const auto& fn : owner.functions)
        if (!fn.exported && !fn.checkedExport && !fn.requested && flatIntegerTuple(fn.output))
            if (auto* body = ir.getFunction(symbol(owner.name, fn.key)))
                sources.emplace(body, &fn);

    // chain() proved that every non-writer call using this slot is a
    // reader. fixedTuple() independently checks the typed stores, private
    // result storage and complete delivery on the successful edge.
    std::map<Function*, Call*> readers, parents;
    auto unique = [](auto& map, Function* key, Call* call) {
        auto [it, fresh] = map.try_emplace(key, call);
        if (!fresh)
            it->second = nullptr;
    };
    for (const auto& [witness, call] : calls) {
        const auto& [_, node, body] = witness;
        auto update = updates.find(body);
        if (update == updates.end() || !call || node == update->second->project ||
            node == update->second->call || !optional(*call))
            continue;
        auto* callee = call->getCalledFunction();
        auto found = sources.find(callee);
        if (found == sources.end() || !node->target || node->target->external ||
            node->target->checked || node->target->module != owner.name ||
            node->target->key != found->second->key ||
            std::count(call->arg_begin(), call->arg_end(), body->getArg(0)) != 1)
            continue;
        unique(readers, callee, call);
        unique(parents, call->getFunction(), call);
    }
    // Force at most one additional copy of each reader. On ties leave
    // every competing site to LLVM, regardless of traversal order.
    for (auto [reader, call] : readers) {
        if (!call || parents.at(call->getFunction()) != call ||
            !fixedTuple(*sources.at(reader), *reader))
            continue;
        call->addFnAttr(llvm::Attribute::AlwaysInline);
        for (auto* use : call->getFunction()->users())
            llvm::cast<Call>(use)->addFnAttr(llvm::Attribute::NoInline);
    }
}

llvm::json::Object Emitter::generateWithReuse(const LoweringOptions& options) {
    if (contextual || host || cpuLimit || separateUnits || program.modules.size() != 1 ||
        !hasRecordUpdates(owner))
        return generate();

    // Establish actual representation on an ordinary translation. This stays
    // intact as the fallback until the new implementation is checked in full.
    auto& result = *options.recordReuse;
    RecordReuseIR original;
    auto baseline = generate(&original);
    // Never derive target facts from malformed IR. Leave any ordinary
    // verification failure to the required backend check and diagnostic.
    if (llvm::verifyModule(output))
        return baseline;
    std::set<KeyedFunction> ordinary;
    for (const auto& [key, _] : definitions)
        ordinary.insert(key);
    const auto effects = original.suspension(program, output);
    auto& sites = result.sites;
    sites = planRecordReuse(program, owner, ordinary, effects);
    auto selected = [&] {
        return std::ranges::any_of(sites,
                                   [](const auto& item) { return item.second.reason.empty(); });
    };
    if (!selected())
        return baseline;
    auto fallback = [&](const char* reason) {
        for (auto& [_, site] : sites)
            if (site.reason.empty())
                site.reason = reason;
        bindRecordOrigins(sites);
        return std::move(baseline);
    };
    std::set<const RuntimeExpr*> failed;
    if (!original.valid(owner, output, sites, false, &failed)) {
        // An unavailable proof at one call need not disable other calls.
        // A rejected call produces a fresh result for any later update.
        for (auto* node : failed)
            sites.at(node).reason = "unverified ordinary storage";
        bindRecordOrigins(sites);
        if (failed.empty() || !original.valid(owner, output, sites, false))
            return fallback("inconsistent ordinary storage");
        if (!selected())
            return baseline;
    }
    if (result.analyzeOnly)
        return baseline;

    // Recreate from the same checked source on the same target. No LLVM
    // values or work-slot addresses from the first emission are reused.
    llvm::Module candidate(output.getModuleIdentifier(), context);
    candidate.setTargetTriple(output.getTargetTriple());
    candidate.setDataLayout(output.getDataLayout());
    Emitter local(program, owner, candidate, probe, versionLoops, options, host);
    RecordReuseIR actual;
    auto report = local.generate(&actual, &sites);
    if (local.localUpdates.empty() || llvm::verifyModule(candidate) ||
        !actual.valid(owner, candidate, sites, true))
        return fallback("unverified local update");
    const auto finalEffects = actual.suspension(program, candidate);
    auto stable = [&](const RuntimeFunction& fn) {
        const KeyedFunction key{owner.name, fn.key};
        auto before = effects.find(key), after = finalEffects.find(key);
        return before != effects.end() && after != finalEffects.end() && after->second.noSuspend &&
               after->second.work && after->second.work == before->second.work;
    };
    for (const auto& [_, site] : sites)
        if (site.reason.empty() &&
            (!stable(*site.caller) || !stable(*site.callee) ||
             (site.chain && (!stable(*site.chain->helper) || !stable(*site.chain->reader)))))
            return fallback("changed suspension or work evidence");
    if (allowInline) {
        actual.planLoopInlining(owner, candidate, sites);
        if (llvm::verifyModule(candidate))
            return fallback("invalid loop inlining plan");
    }
    for (const auto& [_, implementation] : local.localUpdates)
        result.implementations.insert(implementation.function->getName().str());
    for (const auto& [_, body] : local.definitions)
        if (body.recordLoop)
            result.countdowns.emplace(body.function->getName().str(),
                                      body.recordLoop->countdown.iterations);
    result.applied = true;
    output = std::move(candidate);
    return report;
}
} // namespace ebi::aot
