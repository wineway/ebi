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

// A single private implementation per selected function. Preserve the checked
// signature and value representation for every other call. Sorting by source
// key keeps declarations and emitted bodies independent of pointer order.
void Emitter::declareLocalUpdates() {
    std::map<Key, const RecordReuseSite*> selected;
    for (const auto& [_, site] : *recordPlan) {
        if (!site.reason.empty())
            continue;
        auto [it, fresh] = selected.try_emplace(site.callee->key, &site);
        if (!fresh && (it->second->input != site.input || it->second->writes != site.writes))
            return; // conflicting summaries cannot authorize a shared body
    }

    for (const auto& [key, site] : selected) {
        const auto& value = definitions.at({owner.name, key});
        auto* ordinary = value.function;
        const auto& fn = value.source;
        if (&fn != site->callee || fn.exported || fn.checkedExport || value.tagged ||
            value.imageOutput || value.variantOutput ||
            ordinary->arg_size() != fn.inputs.size() + 1 || site->input >= fn.inputs.size() ||
            !ordinary->getArg(site->input + 1)->getType()->isPointerTy())
            continue;
        // Argument zero is now a readable and writable working slot. Do not
        // copy any pointer, initialization or aliasing promises from either
        // ordinary parameter.
        auto parameters = ordinary->getFunctionType()->params();
        llvm::SmallVector<T*> args(parameters);
        args.erase(args.begin() + site->input + 1);
        auto* type = llvm::FunctionType::get(ordinary->getReturnType(), args, false);
        auto* local = llvm::Function::Create(type, llvm::Function::InternalLinkage,
                                             ordinary->getName() + ".local", output);
        local->getArg(0)->setName("slot");
        local->addFnAttr(llvm::Attribute::NoUnwind);
        if (!allowInline)
            local->addFnAttr(llvm::Attribute::NoInline);
        auto& body = localUpdates.emplace(key, value).first->second;
        body.function = local;
        body.update = site;
    }
}

llvm::Function* Emitter::localUpdate(const RuntimeNode& call, const Definition& callee,
                                     std::vector<V*>& args, V*& slot, T* type) {
    const auto choice = recordPlan->find(call.get());
    if (choice == recordPlan->end() || !choice->second.reason.empty() || current->update ||
        call->tail || specialized() || active || runtimeContext)
        return callee.function;

    const auto& site = choice->second;
    const auto local = localUpdates.find(callee.source.key);
    if (site.caller != &current->source || site.callee != &callee.source ||
        local == localUpdates.end() || site.input >= args.size())
        return callee.function;
    auto* address = llvm::dyn_cast<llvm::AllocaInst>(args[site.input]);
    if (!address || !address->isStaticAlloca() || address->getFunction() != current->function ||
        address->getAllocatedType() != type)
        return callee.function;

    // All operands, including the old input, have been prepared exactly once.
    // The fresh readPayload after status propagation produces the new version.
    slot = address;
    args.erase(args.begin() + site.input);
    return local->second.function;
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
        if (site.reason.empty() && (!stable(*site.caller) || !stable(*site.callee)))
            return fallback("changed suspension or work evidence");
    for (const auto& [_, implementation] : local.localUpdates)
        result.implementations.insert(implementation.function->getName().str());
    result.applied = true;
    output = std::move(candidate);
    return report;
}
} // namespace ebi::aot
