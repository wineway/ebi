#include "permissions.hpp"
#include "ebi/contracts.hpp"
#include "ebi/generic_resources.hpp"
#include "owner_origins.hpp"

#include <algorithm>

namespace ebi {
namespace {
using enum Permission;

bool genericData(const Ty& t) {
    if (!t || t->kind == K::Pi)
        return false;
    if (t->kind == K::Fun)
        return contains(t, K::Var);
    return t->kind == K::Var || t->kind == K::Hkt || std::ranges::any_of(t->args, genericData);
}

Permission convention(Ty t, Permission fallback = Read) {
    for (; modeType(t); t = t->args.front()) {
        if (t->name == "unique")
            return Own;
        if (t->name == "borrow_mut")
            return Write;
        if (t->name == "borrow")
            return Read;
        if (t->name == "local")
            fallback = Read;
    }
    return fallback;
}

Ty requireMode(const Ty& type, Permission mode) {
    if (mode <= Read || modeType(type) || containsLocalValue(type))
        return type;
    return ty(K::Name, std::string(permissionName(mode)), {type}, "ebi", type->loc);
}

// Callback parameters are independent of the data type substitution.
// In particular, arriving with an owning Input says nothing about F(X).
Ty specialize(const Ty& generic, const Ty& concrete, const Ty& actual) {
    if (!actual || !contains(concrete, K::Fun))
        return concrete;
    if (modeType(generic) && modeType(concrete)) {
        auto inner = specialize(generic->args[0], concrete->args[0], base(actual));
        return inner == concrete->args[0] ? concrete : withArgs(concrete, {inner});
    }
    auto offered = base(actual);
    if (generic->kind != concrete->kind)
        return concrete;
    auto fields = concrete->args;
    bool changed = false;
    if (generic->kind == K::Fun && offered->kind == K::Fun &&
        generic->args.size() == fields.size() && fields.size() == offered->args.size()) {
        for (size_t i = 0; i + 1 < fields.size(); ++i) {
            if (!resourceType(fields[i]) || !genericData(generic->args[i]))
                continue;
            fields[i] = requireMode(fields[i], convention(offered->args[i]));
            changed |= fields[i] != concrete->args[i];
        }
    } else if (generic->kind == K::Union || generic->kind == K::Product) {
        if (generic->args.size() != fields.size())
            return concrete;
        for (size_t i = 0; i < fields.size(); ++i) {
            Ty field;
            if (offered->kind == generic->kind && offered->args.size() == fields.size())
                field = offered->args[i];
            else if (generic->kind == K::Union && subtype(offered, fields[i]))
                field = offered;
            fields[i] = specialize(generic->args[i], fields[i], field);
            changed |= fields[i] != concrete->args[i];
        }
    }
    return changed ? withArgs(concrete, std::move(fields)) : concrete;
}

std::optional<std::string> tag(const Ty& type) {
    if (type && type->kind == K::Product && !type->args.empty() &&
        type->args[0]->kind == K::Literal)
        return type->args[0]->name;
    return {};
}

Permission at(const Ty& formal, const Path& path, Permission fallback, size_t depth = 0) {
    if (!formal)
        return fallback;
    if (modeType(formal))
        return convention(formal, at(formal->args[0], path, fallback, depth));
    if (formal->kind == K::Union) {
        Permission result = Value;
        for (auto& arm : formal->args)
            result = std::max(result, at(arm, path, fallback, depth));
        return result;
    }
    if (depth == path.size() || formal->kind != K::Product)
        return fallback;
    auto& step = path[depth];
    if (formal->args.size() != step.arity || (tag(formal) && step.tag && tag(formal) != step.tag))
        return Value;
    return at(formal->args[step.field], path, fallback, depth + 1);
}

// Constraints refer to a formal position, never to a variable spelling.
// Bindings retain the original position through destructuring and repacking.
// The ownership pass subsequently validates order, aliasing and all exits.
struct Source {
    size_t parameter;
    std::string origin;
    Path path;
    bool callable;
    auto operator<=>(const Source&) const = default;
};
using Sources = std::set<Source>;
void merge(Sources& into, const Sources& other) {
    into.insert(other.begin(), other.end());
}
Sources field(const Sources& value, unsigned index, std::optional<std::string> expected = {},
              size_t arity = 0) {
    Sources result;
    for (auto item : value) {
        if (item.path.empty())
            continue;
        auto& step = item.path.front();
        if (step.field != index || (arity && step.arity != arity) ||
            (step.tag && expected && step.tag != expected))
            continue;
        item.path.erase(item.path.begin());
        result.insert(std::move(item));
    }
    return result;
}

struct Requirements {
    std::vector<Permission> needs;
    std::map<unsigned, Sources> bindings;
    std::set<std::string> relations;
    std::vector<Sources> environments;
    bool symbolic;

    Requirements(size_t size, bool inferRelations) : needs(size, Read), symbolic(inferRelations) {}

    void collect(Sources& result, size_t i, const Ty& type, Path path = {}) const {
        if (modeType(type))
            return collect(result, i, type->args[0], std::move(path));
        if (type->kind == K::Product || type->kind == K::Union) {
            for (unsigned n = 0; n < type->args.size(); ++n) {
                auto next = path;
                if (type->kind == K::Product)
                    next.push_back({n, static_cast<unsigned>(type->args.size()), tag(type)});
                collect(result, i, type->args[n], std::move(next));
            }
            return;
        }
        if (resourceType(type) || (symbolic && (genericData(type) || type->kind == K::Fun))) {
            auto name = "arg" + std::to_string(i + 1) + ownerPosition(path);
            result.insert({i, std::move(name), std::move(path), type->kind == K::Fun});
        }
    }

    void bind(const Node& pattern, const Sources& value) {
        if (pattern->op == Op::Var && pattern->binding)
            merge(bindings[pattern->binding], value);
        else if (pattern->op == Op::Match)
            for (auto& child : pattern->args)
                bind(child, value);
        else if (pattern->op == Op::Tuple) {
            auto expected = tag(pattern->type);
            if (!pattern->args.empty() && pattern->args[0]->op == Op::Atom)
                expected = pattern->args[0]->text;
            for (unsigned i = 0; i < pattern->args.size(); ++i)
                bind(pattern->args[i], field(value, i, expected, pattern->args.size()));
        }
    }

    void demand(const Sources& value, const Ty& formal, bool result, const std::string& dest) {
        for (auto& source : value) {
            if (source.callable)
                continue;
            auto mode = at(formal, source.path, result ? Own : Read);
            if (mode != Value && !environments.empty()) {
                auto capture = source;
                capture.path.clear();
                environments.back().insert(std::move(capture));
            }
            needs[source.parameter] = std::max(needs[source.parameter], mode);
            if (symbolic && mode != Value)
                relations.insert(source.origin + " -> " + dest + ownerPosition(source.path) + " " +
                                 (!result && !modeType(formal) && genericData(formal)
                                      ? "dependent"
                                      : std::string(permissionName(mode))));
        }
    }

    Sources sequence(const Nodes& body) {
        Sources result;
        for (auto& e : body)
            result = eval(e);
        return result;
    }

    Sources call(const Node& e) {
        const bool apply = e->op == Op::Apply;
        std::string name;
        std::optional<Signature> sig;
        if (apply) {
            auto callable = eval(e->args[0]);
            auto type = base(e->args[0]->type);
            if (type->kind == K::Fun && !type->args.empty())
                sig = Signature{e->loc, Types(type->args.begin(), type->args.end() - 1),
                                type->args.back()};
            for (auto& source : callable)
                if (source.callable)
                    name += (name.empty() ? "" : "|") + source.origin;
            name += ".call";
        } else if (e->target) {
            sig = e->target->sig;
            auto f = e->target->instanceOf ? e->target->instanceOf : e->target;
            name = f->name();
        } else {
            name = e->module + ":" + e->text + "/" + std::to_string(e->args.size());
            if (e->abstractCall)
                sig = *e->abstractCall;
            else
                sig = memorySignature(e);
        }
        for (size_t i = apply; i < e->args.size(); ++i) {
            auto value = eval(e->args[i]);
            if (!apply && !e->target && i == 1 && e->text == "element" &&
                (e->module.empty() || e->module == "erlang") && e->args[0]->type &&
                e->args[0]->type->kind == K::Integer) {
                auto index = lower(e->args[0]->type);
                if (index && *index > 0 && index->fits_uint_p())
                    return field(value, index->get_ui() - 1);
            }
            auto pos = i - apply;
            if (sig && pos < sig->inputs.size())
                demand(value, sig->inputs[pos], false, name + ".arg" + std::to_string(pos + 1));
        }
        return {};
    }

    Sources eval(const Node& e) {
        if (!e || e->erased)
            return {};
        auto& args = e->args;
        if (e->op == Op::Var)
            return bindings[e->binding];
        if (e->op == Op::Ref)
            return {};
        if (e->op == Op::Match) {
            auto value = eval(args[1]);
            bind(args[0], value);
            return value;
        }
        if (e->op == Op::Call || e->op == Op::Apply)
            return call(e);
        if (e->op == Op::Block)
            return sequence(args);
        Sources result;
        if (e->op == Op::Tuple) {
            auto discriminant = tag(e->type);
            if (!args.empty() && args[0]->op == Op::Atom)
                discriminant = args[0]->text;
            for (unsigned i = 0; i < args.size(); ++i)
                for (auto source : eval(args[i])) {
                    source.path.insert(source.path.begin(),
                                       {i, static_cast<unsigned>(args.size()), discriminant});
                    result.insert(std::move(source));
                }
            return result;
        }
        Sources input;
        for (size_t i = 0; i < args.size(); ++i) {
            auto value = eval(args[i]);
            if (!i)
                input = value;
            // A try returns the protected expression (or an of clause)
            // and catch results. The after block contributes effects only.
            if (e->op == Op::Try && (i == 1 || (!i && e->clauses.empty())))
                merge(result, value);
        }
        if (e->op == Op::Lambda)
            environments.emplace_back();
        for (auto& row : e->clauses) {
            if ((e->op == Op::Case || e->op == Op::Try) && !row.patterns.empty())
                bind(row.patterns.front(), input);
            for (auto& guard : row.guards)
                sequence(guard);
            auto value = sequence(row.body);
            if (e->op == Op::Lambda) {
                auto type = base(e->type);
                if (type->kind == K::Fun && !type->args.empty())
                    demand(value, type->args.back(), true, "closure.result");
            } else
                merge(result, value);
        }
        // A nested reader uses a shared loan when invoked locally. If the
        // reader is delivered instead, its argument must outlive this call.
        if (e->op == Op::Lambda) {
            result = std::move(environments.back());
            environments.pop_back();
        }
        for (auto& join : e->merges)
            for (auto& [_, source] : join.inputs)
                merge(bindings[join.binding], bindings[source]);
        return result;
    }

    void check(const Clauses& clauses, const Types& inputs, const Ty& output) {
        for (auto& row : clauses) {
            for (size_t i = 0; i < row.patterns.size(); ++i) {
                Sources value;
                collect(value, i, inputs.at(i));
                bind(row.patterns[i], value);
            }
            for (auto& guard : row.guards)
                sequence(guard);
            demand(sequence(row.body), output, true, "result");
        }
    }
};

bool refineInputs(const Clauses& clauses, Types& inputs, const Ty& output,
                  const Types& parameters) {
    Requirements requirements(inputs.size(), false);
    requirements.check(clauses, inputs, output);
    bool changed = false;
    for (size_t i = 0; i < inputs.size(); ++i) {
        if (!parameters[i] || requirements.needs[i] <= convention(inputs[i]))
            continue;
        auto refined = requireMode(parameters[i], requirements.needs[i]);
        if (refined != inputs[i]) {
            inputs[i] = std::move(refined);
            changed = true;
        }
    }
    return changed;
}
} // namespace

Subst callbackModes(const Node& call, const Signature& sig, const Types& concrete) {
    Subst result;
    if (call->op != Op::Call || call->args.size() != concrete.size())
        return result;
    for (size_t i = 0; i < concrete.size(); ++i) {
        auto input = specialize(sig.inputs[i], concrete[i], call->args[i]->type);
        if (input != concrete[i])
            result.emplace(std::to_string(i), std::move(input));
    }
    return result;
}

Types inferPayloadModes(const Clauses& clauses, Types& inputs, const Ty& output,
                        const Types* generic) {
    Types parameters;
    for (size_t i = 0; i < inputs.size(); ++i) {
        if (!resourceType(inputs[i]) || modeType(inputs[i]) ||
            (generic && (i >= generic->size() || !genericData(generic->at(i)))))
            continue;
        if (parameters.empty())
            parameters.resize(inputs.size());
        parameters[i] = inputs[i];
    }
    if (!parameters.empty())
        refineInputs(clauses, inputs, output, parameters);
    return parameters;
}

// A recursive instance can see its callee before the latter's body has
// been checked. Propagate requirements back through the concrete call
// graph, including permutations of arguments and mutually recursive calls.
// Only the originally unannotated inputs can rise, from Read to Write to Own.
void propagatePayloadModes(std::map<Function*, Types>& parameters) {
    std::map<Function*, std::set<Function*>> callers;
    std::set<Function*> pending;
    for (auto& [caller, _] : parameters)
        for (auto* callee : caller->calls)
            if (parameters.contains(callee)) {
                callers[callee].insert(caller);
                pending.insert(caller);
            }
    while (!pending.empty()) {
        auto* f = pending.extract(pending.begin()).value();
        if (refineInputs(f->clauses, f->sig->inputs, f->sig->output, parameters.at(f))) {
            auto& users = callers[f];
            pending.insert(users.begin(), users.end());
        }
    }
    parameters.clear();
}

std::set<std::string> permissionRelations(const Function& f) {
    if (f.instanceOf || f.external || !f.sig || !std::ranges::any_of(f.sig->inputs, genericData))
        return {};
    Requirements requirements(f.sig->inputs.size(), true);
    requirements.check(f.clauses, f.sig->inputs, f.sig->output);
    return std::move(requirements.relations);
}
} // namespace ebi
