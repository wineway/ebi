#include "entry_contracts.hpp"
#include "ebi/contracts.hpp"
#include "ebi/numbers.hpp"
#include "frame_audit.hpp"
#include "runtime_visit.hpp"

#include <llvm/ADT/SCCIterator.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/Object/ObjectFile.h>

#include <algorithm>
#include <limits>

namespace ebi::aot {
namespace {
bool machineNumber(const Ty& type) {
    return type && (type->kind == K::Range || type->kind == K::Float) && type->module == "ebi" &&
           machineName(type->name);
}

bool scalar(const Ty& type) {
    return machineNumber(type) || (type && type->kind == K::Union && equal(type, boolean()));
}

bool fixedParameter(const Ty& input) {
    if (modeType(input) && input->name != "borrow")
        return false;
    auto type = base(input);
    if (scalar(type))
        return true;
    if (type->kind != K::Product || !type->name.starts_with('#') || !type->layout ||
        type->layout->mode != "native" || type->layout->alignment)
        return false;
    // Refinements constrain reads. They do not change the ABI field widths.
    const auto& fields = type->layout->fieldStorage;
    if (!fields.empty())
        return fields.size() + 1 == type->args.size() && std::ranges::all_of(fields, machineNumber);
    return type->args.size() > 1 &&
           std::all_of(type->args.begin() + 1, type->args.end(), machineNumber);
}

bool parameterMatches(const Ty& input, llvm::Type* arg) {
    const auto type = base(input);
    if (type->kind == K::Product)
        return arg->isPointerTy() && arg->getPointerAddressSpace() == 0;
    if (type->kind == K::Union)
        return arg->isIntegerTy(8);
    if (type->kind == K::Float)
        return type->name == "f32" ? arg->isFloatTy() : arg->isDoubleTy();
    // The source types already carry their full machine intervals.
    const mpz_class width = *upper(type) - *lower(type) + 1;
    return arg->isIntegerTy(mpz_sizeinbase(width.get_mpz_t(), 2) - 1);
}

void require(const RuntimeModule& source, const RuntimeFunction& fn, const std::string& requirement,
             bool valid, const std::string& reason) {
    if (valid)
        return;
    const auto& sites = fn.requirements.at(requirement);
    fail(sites.empty() ? fn.loc : sites.front(),
         "E_TARGET_CAPABILITY: llvm/linux-x86_64 cannot verify " + requirement + " for " +
             source.name + ":" + label(fn.sourceKey) + " (" + reason + ")");
}

bool localIntrinsic(const llvm::CallBase& call) {
    const auto* target = call.getCalledFunction();
    if (!target || !llvm::isa<llvm::CallInst>(call) || call.hasOperandBundles() ||
        call.getCallingConv() != target->getCallingConv())
        return false;
    return !llvm::isa<llvm::MemIntrinsic>(call) &&
           (inlineStackOperation(*target) ||
            target->getIntrinsicID() == llvm::Intrinsic::is_fpclass);
}
using Calls = std::map<std::string, std::vector<std::string>>;

// A shared callee is ordered once. Its caller still pays for every call site.
// Use the same closed-graph check before lowering, in IR and in machine code.
std::optional<std::vector<std::string>> calleesFirst(const Calls& graph) {
    Calls callers;
    std::map<std::string, size_t> remaining;
    std::vector<std::string> order;
    for (const auto& [name, calls] : graph) {
        remaining.emplace(name, calls.size());
        if (calls.empty())
            order.push_back(name);
        for (const auto& callee : calls)
            callers[callee].push_back(name);
    }
    for (size_t i = 0; i < order.size(); ++i)
        for (const auto& parent : callers[order[i]])
            if (!--remaining.at(parent))
                order.push_back(parent);
    if (order.size() != graph.size())
        return std::nullopt;
    return order;
}
} // namespace

bool fixedEntryProperty(std::string_view property) {
    return property == "native" || property == "zero_alloc" || property == "no_alloc" ||
           property == "no_gc";
}

const std::string* fixedEntryRequest(const RuntimeFunction& fn) {
    for (auto& [key, locations] : fn.requirements)
        if (fixedEntryProperty(key))
            return &key;
    return nullptr;
}

namespace {
using Definitions = std::map<EntryClosures::key_type, const RuntimeFunction*>;

std::set<std::string> closure(const Definitions& definitions, Definitions::const_iterator entry) {
    const auto& object = entry->first.first;
    const auto& root = *entry->second;
    if (!root.exported || !scalar(root.output) || !std::ranges::all_of(root.inputs, fixedParameter))
        return {};

    Calls graph;
    std::set<std::string> permitted;
    std::vector<Definitions::const_iterator> pending{entry};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        const auto& [owner, key] = current->first;
        const auto& fn = *current->second;
        auto name = symbol(owner, key);
        if (!permitted.insert(name).second)
            continue;
        if (fn.clauses.empty() || fn.checkedExport)
            return {};
        // Only exports of the object being audited have public linkage.
        // This also excludes a call back from a copy to a second host entry.
        if (current != entry && ((owner == object && fn.exported) || !scalar(fn.output) ||
                                 !std::ranges::all_of(fn.inputs, scalar)))
            return {};
        auto& calls = graph[name];
        bool valid = true;
        visitTerms(fn.clauses, [&](const RuntimeNode& node) {
            // Erasure marks every call as a possible suspension. Resolve a
            // direct call by checking its complete definition below.
            if (node->gc || node->stack ||
                (node->maySuspend && !node->target && !isLiteralError(node)) ||
                node->op == Op::Apply || node->op == Op::Ref || node->op == Op::Lambda)
                valid = false;
            if (!node->target)
                return;
            const auto& to = *node->target;
            auto callee = definitions.find({to.module, to.key});
            if (node->op != Op::Call || to.external || to.checked || callee == definitions.end() ||
                !callee->second || callee->second->inputs.size() != node->args.size() ||
                (to.module != owner && !callee->second->exported)) {
                valid = false;
                return;
            }
            calls.push_back(symbol(to.module, to.key));
            pending.push_back(callee);
        });
        if (!valid)
            return {};
    }
    if (!calleesFirst(graph))
        return {};
    return permitted;
}
} // namespace

EntryClosures fixedEntryClosures(const RuntimeProgram& program) {
    if (std::ranges::none_of(program.modules, [](const RuntimeModule& module) {
            return std::ranges::any_of(module.functions, fixedEntryRequest);
        }))
        return {};
    Definitions definitions;
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions) {
            auto [it, unique] = definitions.emplace(std::pair{module.name, fn.key}, &fn);
            if (!unique)
                it->second = nullptr;
        }
    EntryClosures closures;
    for (auto it = definitions.cbegin(); it != definitions.cend(); ++it)
        if (it->second && fixedEntryRequest(*it->second)) {
            auto permitted = closure(definitions, it);
            if (!permitted.empty())
                closures.emplace(it->first, std::move(permitted));
        }
    return closures;
}

void prepareEntryContracts(const RuntimeModule& source, const EntryClosures& closures,
                           llvm::Module& module) {
    for (const auto& fn : source.functions) {
        const auto root = closures.find({source.name, fn.key});
        if (root == closures.end())
            continue;
        // Give each emitted frame an explicit stack-size record for spills.
        for (const auto& name : root->second)
            if (auto* body = module.getFunction(name))
                body->addFnAttr(llvm::Attribute::NoRedZone);
    }
    auditEntryContracts(source, closures, module);
}

void auditEntryContracts(const RuntimeModule& source, const EntryClosures& closures,
                         const llvm::Module& module) {
    for (const auto& fn : source.functions) {
        const auto root = closures.find({source.name, fn.key});
        if (root == closures.end())
            continue;
        const auto* property = fixedEntryRequest(fn);
        auto check = [&](bool condition, const std::string& reason) {
            require(source, fn, *property, condition, reason);
        };
        const auto* entry = module.getFunction(symbol(source.name, fn.key));
        check(entry && entry->hasExternalLinkage() && entry->hasDefaultVisibility() &&
                  !entry->isDeclaration() && !entry->hasGC() && !entry->hasPersonalityFn() &&
                  entry->hasFnAttribute(llvm::Attribute::NoRedZone) && !entry->isVarArg() &&
                  entry->getCallingConv() == llvm::CallingConv::C &&
                  entry->getReturnType()->isIntegerTy(32) &&
                  entry->arg_size() == fn.inputs.size() + 1 &&
                  entry->getArg(0)->getType() == llvm::PointerType::getUnqual(module.getContext()),
              "incompatible host ABI");
        for (unsigned i = 0; i < fn.inputs.size(); ++i)
            check(parameterMatches(fn.inputs[i], entry->getArg(i + 1)->getType()),
                  "incorrect parameter representation");
        const auto& permitted = root->second;
        Calls graph;
        std::vector<const llvm::Function*> pending{entry};
        while (!pending.empty()) {
            const auto* body = pending.back();
            pending.pop_back();
            const auto name = body->getName();
            auto [item, fresh] = graph.try_emplace(name.str());
            if (!fresh)
                continue;
            check(permitted.contains(name.split('.').first.str()) && !body->isDeclaration() &&
                      !body->isVarArg() && !body->hasGC() && !body->hasPersonalityFn() &&
                      body->hasFnAttribute(llvm::Attribute::NoRedZone),
                  "unverified body " + name.str());
            for (auto scc = llvm::scc_begin(body); !scc.isAtEnd(); ++scc)
                check(!scc.hasCycle(), "unbounded IR path in " + name.str());
            for (const auto& inst : llvm::instructions(body)) {
                if (const auto* storage = llvm::dyn_cast<llvm::AllocaInst>(&inst))
                    check(storage->isStaticAlloca(), "dynamic stack storage");
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
                    if (localIntrinsic(*call))
                        continue;
                    auto* target = call->getCalledFunction();
                    check(target && llvm::isa<llvm::CallInst>(call) && !call->hasOperandBundles() &&
                              target->hasLocalLinkage() && target->isDSOLocal() &&
                              target->getCallingConv() == call->getCallingConv() &&
                              (call->getCallingConv() == llvm::CallingConv::C ||
                               call->getCallingConv() == llvm::CallingConv::Fast),
                          "requires a direct private call in " + name.str());
                    item->second.push_back(target->getName().str());
                    pending.push_back(target);
                }
                if (inst.isTerminator())
                    check(llvm::isa<llvm::ReturnInst, llvm::BranchInst, llvm::SwitchInst,
                                    llvm::UnreachableInst>(inst),
                          "unsupported control flow");
            }
        }
        check(calleesFirst(graph).has_value(), "unbounded IR calls");
    }
}

llvm::json::Array entryContractReport(const RuntimeModule& source, const EntryClosures& closures,
                                      const llvm::object::ObjectFile& object,
                                      std::optional<uint64_t> budget) {
    llvm::json::Array report;
    const auto entries = entryMachineBodies(source, closures, object);
    if (entries.empty())
        return report;
    const auto frames = machineFrameSizes(object);
    for (const auto& fn : source.functions) {
        if (!closures.contains({source.name, fn.key}))
            continue;
        const auto* property = fixedEntryRequest(fn);
        auto name = symbol(source.name, fn.key);
        const auto& bodies = entries.at(name);
        Calls graph;
        llvm::json::Array machine;
        for (const auto& [key, body] : bodies) {
            require(source, fn, *property, frames.contains(key), "missing fixed frame for " + key);
            graph.emplace(key, body.calls);
            machine.push_back(llvm::json::Object{{"symbol", key},
                                                 {"frame_bytes", frames.at(key)},
                                                 {"instructions", body.instructions},
                                                 {"calls", llvm::json::Array(body.calls)}});
        }
        auto order = calleesFirst(graph);
        require(source, fn, *property, order && bodies.contains(name), "unbounded machine calls");
        std::map<std::string, uint64_t> costs;
        for (const auto& key : *order) {
            const auto& body = bodies.at(key);
            auto total = body.instructions;
            for (const auto& callee : body.calls) {
                const auto work = costs.at(callee);
                require(source, fn, *property, work <= std::numeric_limits<uint64_t>::max() - total,
                        "instruction bound exceeds u64");
                total += work;
            }
            costs.emplace(key, total);
        }
        const auto bound = costs.at(name);
        const bool noGc = fn.requirements.contains("no_gc");
        if (noGc)
            require(source, fn, "no_gc", budget && *budget >= bound,
                    "requires an instruction budget of at least " + std::to_string(bound));
        llvm::json::Array properties;
        for (auto& [key, sites] : fn.requirements)
            if (fixedEntryProperty(key))
                properties.push_back(key);
        llvm::json::Object row{
            {"symbol", name},
            {"function", source.name + ":" + label(fn.sourceKey)},
            {"requirements", std::move(properties)},
            {"frame_bytes", frames.at(name)},
            {"machine_bodies", std::move(machine)},
            {"instruction_bound", bound},
            {"instruction_budget", nullptr},
            {"evidence", "fixed host ABI, LLVM IR before/after and acyclic x86-64 ELF"}};
        if (noGc)
            row["instruction_budget"] = *budget;
        if (fn.requirements.contains("zero_alloc"))
            row["gc_heap_words"] = 0;
        if (fn.requirements.contains("no_alloc"))
            row["native_allocations"] = 0;
        report.push_back(std::move(row));
    }
    return report;
}
} // namespace ebi::aot
