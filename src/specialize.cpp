#include "ebi/specialize.hpp"
#include "ebi/checker.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/layout.hpp"
#include "ebi/tuple_expansion.hpp"

#include <algorithm>
#include <sstream>

namespace ebi {
std::optional<std::string> lengthParameter(const Signature& sig) {
    if (sig.inputs.size() != 2 || sig.inputs.front()->kind != K::Vector ||
        !sig.constraints.empty() || !sig.constructors.empty() || !sig.interfaces.empty() ||
        sig.output->layout || !equal(sig.output, range({}, {})))
        return {};
    for (const auto& t : sig.inputs)
        if (t->kind != K::Vector || t->layout || t->args[0]->kind != K::Value ||
            t->args[1]->layout || !equal(t->args[1], sig.output))
            return {};
    const auto& n = sig.inputs[0]->args[0];
    if (!equal(n, sig.inputs[1]->args[0]))
        return {};
    return n->name;
}

const Function* lengthTemplate(const Program& program, const Function& function) {
    const auto& source = function.instanceOf ? *function.instanceOf : function;
    if (source.external || !source.sig || !lengthParameter(*source.sig))
        return nullptr;
    const auto& requests = program.modules.at(source.module).specializations;
    return std::ranges::find(requests, source.key, &SpecializationRequest::key) != requests.end()
               ? &source
               : nullptr;
}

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
    case K::Var:
    case K::Meta:
    case K::Hkt:
        return false;
    default:
        return std::ranges::all_of(type->args, closed);
    }
}

bool needsDependentInstantiation(const Signature& sig) {
    auto needs = [&](const Ty& type) {
        return requiresIndexEvidence(type, sig.loc);
    };
    return std::ranges::any_of(sig.inputs, needs) || needs(sig.output) || !sig.constructors.empty();
}

void validate(Program& program, Function& f, SpecializationRequest& request) {
    if (!f.sig || f.external)
        invalid(request.loc, f, "a local definition with -spec is required");
    const auto& sig = *f.sig;
    const auto length = lengthParameter(sig);
    if (isTupleTemplate(f) || (needsDependentInstantiation(sig) && !length))
        invalid(request.loc, f,
                "expected ordinary type parameters or two integer vectors "
                "sharing a length parameter and an integer() result");
    auto names = variables(sig);
    if (length)
        names.insert(*length);
    if (names.empty())
        invalid(request.loc, f, "no type parameters");
    Subst bindings;
    for (auto& binding : request.bindings) {
        if (!names.contains(binding.name))
            invalid(binding.loc, f, "unknown parameter " + binding.name);
        if (bindings.contains(binding.name))
            invalid(binding.loc, f, "duplicate or conflicting binding for " + binding.name);
        if (length) {
            if (binding.type->kind != K::Integer || binding.type->name.starts_with('-'))
                invalid(binding.loc, f,
                        "expected a nonnegative integer literal for length " + *length);
            bindings.emplace(binding.name, binding.type);
            continue;
        }
        try {
            binding.type = program.resolveType(f.module, binding.type);
        } catch (const Error& error) {
            invalid(binding.loc, f, error.what());
        }
        if (!closed(binding.type) || requiresIndexEvidence(binding.type, binding.loc) ||
            ghost(binding.type))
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
            if (equal(actual, wanted)) {
                // Structural equality omits nested constructor identities
                // and narrowed formats. Keep them for the instance key.
                candidate.emplace(binding.name, actual);
                continue;
            }
            if (!(((actual->kind == K::Integer && wanted->kind == K::Range &&
                    equal(numericFormat(actual), numericFormat(wanted))) ||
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
        genericUsage.add(nullptr, site, types);
        try {
            if (instanceNeed(site, *f.sig, types) == InstanceNeed::PendingStorage)
                fail(site->loc, "E_HEAP_STORAGE: specialization leaves an unresolved cell layout");
            bindInstance(site, *f.sig, types, {}, InstanceSource::Explicit);
        } catch (const Error& error) {
            invalid(request.loc, f, error.what());
        }
    }
}

void Checker::automaticInstance(const Node& call, const Signature& sig, const Subst& types,
                                const Env& env) {
    auto& f = *call->target;
    if (!f.instanceOf && call->op == Op::Call && lengthTemplate(program, f)) {
        // Unification and require() have already recorded both original
        // operands. A folded extent may select a version, never discharge a
        // goal. Preserve the general definition's structural recursion.
        if (current == &f || current->instanceOf == &f)
            return;
        for (const auto& arg : call->args) {
            const auto n = sizeOf(arg, env, false);
            if (!n || n->kind != K::Integer)
                continue;
            for (const auto& request : program.modules.at(f.module).specializations) {
                if (request.key != f.key)
                    continue;
                const auto& binding = request.bindings.front();
                if (equal(binding.type, n))
                    return bindInstance(call, sig, {{binding.name, binding.type}}, {});
            }
            ++f.specialization.fallbacks["unrequested length"];
            return;
        }
        ++f.specialization.fallbacks["symbolic length"];
        return;
    }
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
        if (!closed(t) || requiresIndexEvidence(t, call->loc) || t->kind == K::Bottom ||
            t->kind == K::Any || contains(t, K::Fun))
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

std::string dumpSpecialization(const Program& program, const Function& f) {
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
    } else if (!variables(*f.sig).empty() || lengthTemplate(program, f)) {
        out << "  specialization generic ";
        if (auto length = lengthParameter(*f.sig))
            out << "length=" << *length;
        else
            out << "automatic_limit=" << AutomaticInstanceLimit;
        out << " instance_limit=" << InstanceLimit << " depth_limit=" << InstanceDepth
            << " recursive_shape_limit=" << RecursiveShapeLimit << '\n';
        for (auto& [reason, count] : info.fallbacks)
            out << "  generic reuse " << count << " (" << reason << ")\n";
    }
    return out.str();
}
} // namespace ebi
