#include "ebi/contracts.hpp"
#include "ebi/heap.hpp"
#include "ebi/updates.hpp"
#include "ebi/callbacks.hpp"
#include "ebi/entry_indices.hpp"
#include "ebi/generic_resources.hpp"
#include "contract_types.hpp"
#include "owner_origins.hpp"
#include "permissions.hpp"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace ebi {
namespace {
bool named(const Ty& t, std::string_view module, std::string_view name) {
    return t && t->kind == K::Name && t->module == module && t->name == name;
}
bool restricted(const Ty& t, bool pure = false, bool input = false) {
    if (!t) return false;
    if (resourceHandle(t) || (!input && named(t, "ebi", "slice")) || (!pure && named(t, "ebi", "once")) ||
        named(t, "ebi", "borrow_mut") || named(t, "ebi", "unique") ||
        named(t, "ebi", "local")) return true;
    return std::ranges::any_of(t->args, [&](const Ty& arg) { return restricted(arg, pure, input); });
}
ParameterContract parameter(const Ty& type, bool output = false) {
    validatePositionModes(type);
    Permission mode = resourceType(type) ? (output ? Permission::Own : Permission::Read)
                                         : Permission::Value;
    ParameterContract result{type, mode};
    for (auto t = type; modeType(t); t = t->args[0]) {
        if (t->name == "once") result.once = true;
        else if (t->name == "local") result.local = true;
        else {
            if (result.explicitMode)
                fail(t->loc, "E_PERMISSION: more than one permission on the same value");
            result.permission = permissionQualifier(t);
            result.explicitMode = true;
        }
    }
    if (result.local && resourceType(type)) {
        if (!result.explicitMode) result.permission = Permission::Read;
        if (result.permission == Permission::Own)
            fail(type->loc, "E_PERMISSION: a local buffer cannot be independently owned");
    }
    return result;
}


// The source of a callback can be a parameter of a forwarding function.
// Record the obligation on that function and recheck actual environments
// after all the producing functions have their capture contracts.
using CheckedContracts = std::map<const Function*, std::shared_ptr<FunctionContract>>;
void checkPlainProjections(const Function& f, const CheckedContracts& checked) {
    for (const auto& [site, loc] : f.contract->plainProjections) {
        const auto& projections = f.callbacks->projections;
        auto proof = projections.find(site);
        if (proof == projections.end() || proof->second.unknown)
            fail(loc, "E_RESOURCE_CAPTURE: cannot prove a plain callback field");
        for (const auto& closure : proof->second.closures) {
            const auto& contract = closure.owner->contract;
            if (!contract || contract->captures.contains(closure.lambda))
                fail(loc, "E_RESOURCE_CAPTURE: record field carries a captured resource");
        }
        for (const auto& [owner, inputs] : proof->second.inputs) {
            auto receiver = checked.find(owner);
            if (receiver == checked.end())
                fail(loc, "E_RESOURCE_CAPTURE: missing callback source contract");
            for (const auto& input : inputs)
                receiver->second->permissions.insert(
                    "arg" + std::to_string(input.parameter + 1) + ownerPosition(input.fields) +
                    " no_resource_capture");
        }
    }
}
} // namespace

std::string_view permissionName(Permission value) {
    switch (value) {
    case Permission::Read: return "borrow";
    case Permission::Write: return "borrow_mut";
    case Permission::Own: return "unique";
    default: return "value";
    }
}

namespace {
Ty canonical(const Ty& type, bool output, bool fixed = false) {
    if (resourceHandle(type) && !fixed)
        return ty(K::Name, output ? "unique" : "borrow", {type}, "ebi");
    // A callback introduces its own input and output positions. An outer
    // borrow or return convention never changes its transfer contract.
    if (type->kind == K::Fun && !type->args.empty()) {
        auto args = type->args;
        for (size_t i = 0; i < args.size(); ++i)
            args[i] = canonical(args[i], i + 1 == args.size());
        return withArgs(type, std::move(args));
    }
    if (!resourceType(type) && !contains(type, K::Fun)) return type;
    Types args;
    for (auto& child : type->args)
        args.push_back(canonical(child, output && !named(type, "ebi", "local"),
                                 fixed || permissionQualifier(type) != Permission::Value));
    return withArgs(type, std::move(args));
}

void validateExport(const Function& f) {
    if (!f.sig) return;
    auto& sig = *f.sig;
    auto invalid = std::ranges::any_of(sig.inputs, [&](const Ty& arg) {
        return restricted(arg, f.pure() && !f.exported, !f.external);
    }) || restricted(sig.output, f.pure() && !f.exported);
    if (invalid && f.external)
        fail(sig.loc, "E_UNTRUSTED_INTERFACE: external signature cannot supply resource or lifetime guarantees for " + f.name());
    if (invalid && f.exported)
        fail(sig.loc, "E_EXPORT_RESOURCE: ordinary entry " + f.name() +
                      " exposes a restricted value, use -export_ebi or a data wrapper");
    if (invalid && f.pure())
        fail(sig.loc, "E_RESOURCE_EFFECT: verified definitions cannot use resource effects");
    if (resourceType(sig.output)) {
        auto result = parameter(sig.output, true);
        if (!result.local && result.permission != Permission::Own)
            fail(sig.loc, "E_PERMISSION: an independent buffer result must be owned");
    }
}
} // namespace

EntryIndices entryIndices(const FunctionContract& contract, std::set<std::string> known) {
    EntryIndices result;
    Types equalities;
    for (auto& parameter : contract.inputs) {
        auto type = parameter.type;
        while (type->kind == K::Val) type = type->args[1];
        if (type->kind == K::Predicate) result.premises.push_back(type);
        if (type->kind != K::Index) continue;
        auto& term = type->args[0];
        result.naturals.push_back(term);
        for (auto t = parameter.type; t->kind == K::Val; t = t->args[1]) {
            auto eq = ty(K::Predicate, "eq", {t->args[0], term}, "ebi", t->loc);
            result.premises.push_back(eq);
            equalities.push_back(eq);
        }
    }

    // Only the equations introduced by val(I,index(N)) define aliases.
    // Other erased predicates are requirements, never sources of evidence.
    auto available = [&](this auto&& self, const Ty& t) -> bool {
        if (t->kind == K::Value) return known.contains(t->name);
        return std::ranges::all_of(t->args, self);
    };
    auto bind = [&](const Ty& name, const Ty& term) {
        if (name->kind != K::Value || known.contains(name->name) || !available(term))
            return;
        known.insert(name->name);
        result.bindings.emplace_back(name->name, term);
    };
    size_t previous;
    do {
        previous = known.size();
        for (auto& eq : equalities) {
            bind(eq->args[0], eq->args[1]);
            bind(eq->args[1], eq->args[0]);
        }
    } while (known.size() != previous);
    return result;
}

bool modeType(const Ty& t) {
    return t && t->kind == K::Name && t->module == "ebi" && t->args.size() == 1 &&
           (t->name == "borrow" || t->name == "borrow_mut" || t->name == "unique" ||
            t->name == "local" || t->name == "once");
}

bool resourceBuffer(const Ty& t) {
    return named(t, "ebi_mem", "buffer") || named(t, "ebi", "buffer");
}

bool resourceHandle(const Ty& t) {
    return resourceBuffer(t) || heapCell(t);
}

bool resourceType(const Ty& t) {
    if (!t || t->kind == K::Fun || t->kind == K::Pi) return false;
    return resourceHandle(t) || std::ranges::any_of(t->args, resourceType);
}

std::optional<Signature> memorySignature(const Node& x) {
    if (x->module == "ebi_heap" && !x->target && !x->args.empty()) {
        auto payload = heapPayload(x->type, x->args.front()->type, x->text == "alloc");
        if (!payload) fail(x->loc, "E_HEAP_STORAGE: missing checked cell type");
        return heapSignature(x->loc, x->text, payload);
    }
    if (x->module != "ebi_mem") return {};
    auto buf = ty(K::Name, "buffer", {}, "ebi_mem", x->loc);
    auto binary = ty(K::Binary);
    auto mut = ty(K::Name, "borrow_mut", {buf}, "ebi", x->loc);
    auto owner = ty(K::Name, "unique", {buf}, "ebi", x->loc);
    auto ok = atom("ok");
    auto tagged = [](const std::string& tag, Ty value) {
        return ty(K::Product, {}, {atom(tag), std::move(value)});
    };
    auto bounds = tagged("error", atom("bounds"));
    auto writeResult = unionOf({ok, bounds});
    const auto& n = x->text;
    auto arena = ty(K::Name, "arena", {}, "ebi_mem", x->loc);
    if (x->arenaIntrinsic && n == "__arena")
        return Signature{x->loc, {natural()}, unionOf({tagged("ok", arena),
            tagged("error", unionOf({atom("enomem"), atom("system_limit")}))})};
    if (x->arenaIntrinsic && n == "__close_arena")
        return Signature{x->loc, {arena}, ok};
    if (n == "buffer" && x->stack && x->args.size() == 1)
        return Signature{x->loc, {natural()}, buf};
    if ((n == "alloc" || n == "alloc_uninit") && x->args.size() == 2)
        return Signature{x->loc, {arena, natural()}, unionOf({tagged("ok", buf),
                                                           tagged("error", atom("enomem"))})};
    if (n == "alloc" || n == "alloc_uninit")
        return Signature{x->loc, {natural()}, unionOf({tagged("ok", owner),
            tagged("error", unionOf({atom("enomem"), atom("system_limit")}))})};
    if (n == "read")
        return Signature{x->loc, {buf, natural(), natural()}, unionOf({tagged("ok", binary), bounds})};
    if (n == "write") return Signature{x->loc, {mut, natural(), binary}, writeResult};
    if (n == "copy") return Signature{x->loc, {buf, natural(), mut, natural(), natural()}, writeResult};
    if (n == "free") return Signature{x->loc, {owner}, ok};
    if (n == "freeze") return Signature{x->loc, {owner}, binary};
    return {};
}

std::string normalizedContract(const Function& f) {
    if (!f.contract) return {};
    auto& contract = *f.contract;
    std::vector<std::string> inputs;
    for (auto& p : contract.inputs) inputs.push_back(contractType(canonical(p.type, false)));
    return "contract v" + std::to_string(contract.version) + " (" + join(inputs, ", ") +
           ") -> " + contractType(canonical(contract.output.type, true));
}

// The interface and the diagnostic dump use the same stable paths. A
// callback returned through a field can still own a non-copyable capture
// even when the call itself required only shared access, or never ran it.
std::string closureContract(const Function& f) {
    const auto& c = *f.contract;
    std::ostringstream out;
    auto fields = [&](const Path& path) { out << ownerPosition(path); };
    if (c.callbacks) {
        for (const auto& [slot, modes] : c.callbacks->access) {
            out << "  access arg" << slot.parameter + 1;
            fields(slot.fields);
            for (auto mode : modes)
                out << " " << callbackAccessName(mode);
            out << '\n';
        }
        for (const auto& [slot, n] : c.callbacks->calls) {
            out << "  receives arg" << slot.parameter + 1;
            fields(slot.fields);
            out << " invoke=" << (n > 1 ? "many" : n ? "one" : "zero") << '\n';
        }
        for (const auto& route : c.callbacks->results) {
            out << "  retains arg" << route.source.parameter + 1;
            fields(route.source.fields);
            out << " in result";
            fields(route.fields);
            out << (route.captured ? ".capture" : "") << '\n';
        }
    }
    for (auto& result : c.closureResults) {
        out << "  environment result" << ownerPosition(result.path)
            << " storage=unique invoke=" << permissionName(result.invocation) << " from "
            << std::quoted(result.source) << ownerPosition(result.sourcePath) << '\n';
    }
    return out.str();
}

std::string dumpContract(const Function& f) {
    if (!f.contract) return {};
    auto& contract = *f.contract;
    std::ostringstream out;
    out << "  " << normalizedContract(f) << '\n';
    out << closureContract(f);
    for (auto& relation : contract.permissions)
        out << "  permission " << relation << '\n';
    for (size_t i = 0; i < contract.inputs.size(); ++i) {
        auto& param = contract.inputs[i];
        if (param.permission == Permission::Value && !param.local && !param.once) continue;
        out << "  parameter " << i + 1 << (!param.explicitMode ? " default " :
                f.instanceOf && i < f.instanceOf->sig->inputs.size() &&
                !modeType(f.instanceOf->sig->inputs[i]) ? " inferred " : " explicit ")
            << permissionName(param.permission) << (param.local ? " local" : "") << (param.once ? " once" : "") << '\n';
    }
    if (contract.output.permission != Permission::Value || !contract.resultSources.empty() || contract.output.local) {
        out << "  result " << (contract.output.explicitMode ? "explicit " : "inferred ")
            << permissionName(contract.output.permission) << (contract.output.local ? " local" : "");
        for (auto& source : contract.resultSources) out << " from " << source;
        out << '\n';
    }
    for (auto& origin : contract.ownerOrigins) out << "  owner " << origin << '\n';
    if (contract.update) out << dumpUpdate(*contract.update);
    if (contract.validateResult) out << "  ordinary entry validates returned data\n";
    if (contract.directForward)
        out << "  forward argument " << *contract.directForward + 1
            << " unchanged (native verification required at build)\n";
    for (auto arg : contract.forwardDrops)
        out << "  required destructor for argument " << arg + 1 << '\n';
    if (contract.pure) out << "  verified pure" << (contract.total ? " total" : "") << '\n';
    out << "  effects may_throw=" << contract.mayThrow << " may_diverge=" << contract.mayDiverge << '\n';
    for (auto& event : contract.events) {
        constexpr std::string_view names[] = {"Acquire", "Borrow", "BorrowMut", "Move", "Return", "Drop"};
        out << "  " << names[static_cast<int>(event.action)] << " resource=" << event.resource
            << " value=" << event.valueId;
        if (event.loan) out << " loan=" << event.loan;
        if (!event.source.empty()) out << " " << event.source;
        out << " at " << event.loc.str() << '\n';
    }
    return out.str();
}

void checkContracts(Program& program) {
    for (auto& [_, m] : program.modules)
        for (auto& [key, f] : m.functions)
            validateExport(f);
    auto localSources = localResultSources(program);
    OwnerFlows flows;
    CheckedContracts checked;
    for (auto f : program.order) {
        auto c = std::make_shared<FunctionContract>();
        for (auto& t : f->sig->inputs) c->inputs.push_back(parameter(t));
        c->output = parameter(f->sig->output, true);
        c->callbacks = f->callbacks;
        c->permissions = permissionRelations(*f);
        c->validateResult = f->exported &&
            (std::ranges::any_of(f->clauses, [](const Clause& clause) {
                return !clause.body.empty() && clause.body.back()->origin;
            }) || std::ranges::any_of(f->sig->inputs, [](const Ty& t) { return contains(t, K::Fun); }));
        c->pure = f->pure() || f->requirements.contains("pure");
        c->total = f->pure();
        c->mayThrow = c->mayDiverge = !c->total;
        OwnerFlow flow{c};
        try {
            checkOwnership(*f, flow, localSources);
        } catch (const Error& error) {
            if (!f->instanceOf || f->specialization.requests.empty()) throw;
            fail(f->specialization.requests.front(),
                 "E_SPECIALIZE: resource contract failed for " + f->instanceOf->name() +
                 "\n" + f->instanceOf->sig->loc.str() + ": declaration here\n" + error.what());
        }
        if (auto it = localSources.labels.find(f); it != localSources.labels.end())
            c->resultSources.insert(it->second.begin(), it->second.end());
        checked.emplace(f, c);
        f->contract = std::move(c);
        if (!flow.results.empty()) flows.emplace(f, std::move(flow));
    }
    // A factory supplied by the caller can be checked after its generic
    // receiver. Validate uses once all producer contracts are available.
    for (auto f : program.order) {
        checkCallbackResults(*f, localSources);
        checkPlainProjections(*f, checked);
    }
    inferOwnerOrigins(flows);
    inferUpdates(program);
}
} // namespace ebi
