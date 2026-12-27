#include "ebi/specialize.hpp"
#include "ebi/checker.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/tuple_expansion.hpp"

#include <algorithm>
#include <sstream>

namespace ebi {
namespace {
using Names = std::set<std::string>;

void collect(const Ty& t, Names& names) {
    if (t->kind == K::Var)
        names.insert(t->name);
    for (auto& child : t->args)
        collect(child, names);
}

Names variables(const Signature& sig) {
    Names names;
    for (auto& input : sig.inputs)
        collect(input, names);
    collect(sig.output, names);
    return names;
}

[[noreturn]] void invalid(const Loc& at, const Function& f, const std::string& message) {
    fail(at, "E_SPECIALIZE: " + message + " for " + f.name() + "\n" +
                 (f.sig ? f.sig->loc : f.loc).str() + ": declaration here");
}

bool closed(const Ty& type) {
    switch (type->kind) {
    case K::Value:
        // The endpoints of integer() and non_neg_integer() are sentinels,
        // not free value indices.
        return type->name == "-inf" || type->name == "+inf";
    case K::Var:
    case K::Meta:
    case K::Hkt:
        return false;
    default:
        return std::ranges::all_of(type->args, closed);
    }
}

bool needsDependentInstantiation(const Signature& sig) {
    return std::ranges::any_of(sig.inputs, dependent) || dependent(sig.output) ||
           !sig.constructors.empty();
}

void validate(Program& program, Function& f, SpecializationRequest& request) {
    if (!f.sig || f.external)
        invalid(request.loc, f, "a local definition with -spec is required");
    const auto& sig = *f.sig;
    if (isTupleTemplate(f) || needsDependentInstantiation(sig))
        invalid(request.loc, f, "only ordinary type parameters may be requested");
    auto names = variables(sig);
    if (names.empty())
        invalid(request.loc, f, "no type parameters");
    Subst bindings;
    for (auto& binding : request.bindings) {
        if (!names.contains(binding.name))
            invalid(binding.loc, f, "unknown parameter " + binding.name);
        if (bindings.contains(binding.name))
            invalid(binding.loc, f, "duplicate or conflicting binding for " + binding.name);
        try {
            binding.type = program.resolveType(f.module, binding.type);
        } catch (const Error& error) {
            invalid(binding.loc, f, error.what());
        }
        if (!closed(binding.type) || dependent(binding.type) || ghost(binding.type))
            invalid(binding.loc, f, "expected a concrete runtime type for " + binding.name);
        bindings.emplace(binding.name, binding.type);
    }
    for (auto& name : names) {
        if (!bindings.contains(name))
            invalid(request.loc, f, "missing binding for " + name);
        auto it = sig.constraints.find(name);
        if (it == sig.constraints.end())
            continue;
        auto& t = bindings.at(name);
        auto& bound = it->second;
        if (usageConstraint(bound)) {
            try {
                requireUsage(node(Op::Call, request.loc), t, bound);
            } catch (const Error& error) {
                invalid(request.loc, f, error.what());
            }
        } else if (!subtype(t, substitute(bound, bindings))) {
            invalid(request.loc, f, name + "=" + show(t) + " violates " + show(bound));
        }
    }
}

// Literal arguments may select a wider requested instance of the same
// representation. Never pick an instance by structural subtyping alone:
// a named constructor or a machine layout also belongs to its identity.
void selectRequested(Program& program, const Function& f, Subst& types) {
    for (auto& request : program.modules.at(f.module).specializations) {
        if (request.key != f.key || request.bindings.size() != types.size())
            continue;
        Subst candidate;
        for (auto& binding : request.bindings) {
            if (!types.contains(binding.name))
                break;
            const auto& actual = types.at(binding.name);
            const auto& wanted = binding.type;
            if (actual->layout || wanted->layout || actual->application || wanted->application)
                break;
            if (!equal(actual, wanted) &&
                !(((actual->kind == K::Integer && wanted->kind == K::Range) ||
                   (actual->kind == K::Literal && wanted->kind == K::Atom) ||
                   (actual->kind == K::Binary && wanted->kind == K::Binary)) &&
                  subtype(actual, wanted)))
                break;
            candidate.emplace(binding.name, wanted);
        }
        if (candidate.size() == types.size()) {
            types = std::move(candidate);
            return;
        }
    }
}
} // namespace

// Count logical field occurrences rather than distinct nodes. Type storage
// can share an identical subtree, but a single recursive step from A to
// {A,A} doubles the number of values that require checking and cleanup.
bool exceedsRecursiveShape(const Subst& types) {
    size_t remaining = RecursiveShapeLimit;
    auto overBudget = [&](auto&& self, const Ty& type) -> bool {
        if (!remaining)
            return true;
        --remaining;
        for (auto& child : type->args)
            if (self(self, child))
                return true;
        return false;
    };
    for (auto& [_, type] : types)
        if (overBudget(overBudget, type))
            return true;
    return false;
}

void validateSpecializations(Program& program) {
    for (auto& [name, m] : program.modules)
        for (auto& request : m.specializations) {
            auto target = program.lookup(name, request.key);
            if (!target)
                fail(request.loc, "E_SPECIALIZE: unknown local function " + label(request.key));
            validate(program, *target, request);
        }
}

void Checker::explicitInstances(Function& f) {
    for (auto& request : program.modules.at(f.module).specializations) {
        if (request.key != f.key)
            continue;
        Subst types;
        for (auto& binding : request.bindings)
            types.emplace(binding.name, binding.type);
        auto site = node(Op::Call, request.loc, f.key.first);
        site->target = &f;
        try {
            requiresResourceInstance(site, *f.sig, types);
            bindInstance(site, *f.sig, types, {}, InstanceSource::Explicit);
        } catch (const Error& error) {
            invalid(request.loc, f, error.what());
        }
    }
}

void Checker::automaticInstance(const Node& call, const Signature& sig, const Subst& types) {
    auto& f = *call->target;
    if (f.external || f.instanceOf || f.inferred || f.pure() || current->pure() ||
        isTupleTemplate(f) || needsDependentInstantiation(sig))
        return;
    auto names = variables(sig);
    if (names.empty())
        return;
    auto fallback = [&](const std::string& why) {
        ++f.specialization.fallbacks[why];
    };
    if (f.exported && !call->module.empty())
        return fallback("ordinary remote entry");
    Subst concrete;
    for (auto& name : names) {
        auto it = types.find(name);
        if (it == types.end())
            continue;
        const auto& t = it->second;
        if (!closed(t) || dependent(t) || t->kind == K::Bottom || t->kind == K::Any ||
            contains(t, K::Fun))
            continue;
        concrete.emplace(name, t);
    }
    if (concrete.empty())
        return fallback("abstract arguments");
    if (concrete.size() != names.size() && !program.partialSpecialization)
        return fallback("partial specialization disabled");
    selectRequested(program, f, concrete);
    bindInstance(call, sig, concrete, {}, InstanceSource::Automatic);
}

std::string dumpSpecialization(const Function& f) {
    if (!f.sig)
        return {};
    std::ostringstream out;
    const auto& info = f.specialization;
    if (f.instanceOf) {
        out << "  specialization " << (variables(*f.sig).empty() ? "full" : "partial");
        for (auto& [name, t] : info.arguments)
            out << " " << name << "=" << show(t);
        out << " requests=" << info.requests.size() << " reused=" << info.reused << '\n';
        for (auto& loc : info.requests)
            out << "  requested at " << loc.str() << '\n';
    } else if (!variables(*f.sig).empty()) {
        out << "  specialization generic automatic_limit=" << AutomaticInstanceLimit
            << " instance_limit=" << InstanceLimit << " depth_limit=" << InstanceDepth
            << " recursive_shape_limit=" << RecursiveShapeLimit << '\n';
        for (auto& [reason, count] : info.fallbacks)
            out << "  generic reuse " << count << " (" << reason << ")\n";
    }
    return out.str();
}
} // namespace ebi
