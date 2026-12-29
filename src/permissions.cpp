#include "permissions.hpp"
#include "ebi/contracts.hpp"
#include "ebi/generic_resources.hpp"
#include "owner_origins.hpp"
#include "projections.hpp"

#include <algorithm>

namespace ebi {
Permission permissionQualifier(const Ty& t) {
    if (modeType(t)) {
        if (t->name == "borrow")
            return Permission::Read;
        if (t->name == "borrow_mut")
            return Permission::Write;
        if (t->name == "unique")
            return Permission::Own;
    }
    return Permission::Value;
}

PositionMode stripModes(Ty& type, PositionMode mode) {
    for (; modeType(type); type = type->args.front()) {
        mode.local |= type->name == "local";
        auto qualifier = permissionQualifier(type);
        if (qualifier == Permission::Value)
            continue;
        if (mode.explicitMode != Permission::Value && mode.explicitMode != qualifier &&
            (resourceType(type) || contains(type, K::Fun) || contains(type, K::Var) ||
             contains(type, K::Hkt)))
            fail(type->loc, "E_PERMISSION: conflicting permissions on one resource path: " +
                                std::string(permissionName(mode.explicitMode)) + " and " +
                                std::string(permissionName(qualifier)));
        mode.explicitMode = qualifier;
    }
    return mode;
}

void validatePositionModes(const Ty& type) {
    auto check = [](auto&& self, Ty t, PositionMode mode) -> void {
        mode = stripModes(t, mode);
        // Each callback has its own calling convention. A wrapper on
        // the containing tuple cannot reach through the call boundary.
        if (t->kind == K::Fun || t->kind == K::Pi)
            mode = {};
        for (const auto& child : t->args)
            self(self, child, mode);
    };
    check(check, type, {});
}

std::vector<Path> argumentPositions(const Ty& formal, const Path& path) {
    if (std::ranges::all_of(path, [](const Projection& step) { return step.tags.size() == 1; }))
        return {path};
    Path matched;
    std::vector<Path> result;
    visitPosition(
        formal, path,
        [&](const Ty&, PositionMode) {
            auto slot = path;
            for (size_t i = 0; i < matched.size(); ++i)
                narrowProjection(slot[i], matched[i]);
            if (!std::ranges::contains(result, slot))
                result.push_back(std::move(slot));
        },
        {}, &matched);
    for (size_t i = 0; i < result.size(); ++i)
        for (size_t j = 0; j < i; ++j)
            if (!exclusive(result[i], result[j]))
                return {path};
    return result.empty() ? std::vector<Path>{path} : result;
}

namespace {
using enum Permission;

bool genericData(const Ty& t) {
    if (!t || t->kind == K::Pi)
        return false;
    if (t->kind == K::Fun)
        return contains(t, K::Var);
    return t->kind == K::Var || t->kind == K::Hkt || std::ranges::any_of(t->args, genericData);
}

Ty requireMode(const Ty& type, Permission mode) {
    if (mode <= Read || modeType(type) || containsLocalValue(type))
        return type;
    return ty(K::Name, std::string(permissionName(mode)), {type}, "ebi", type->loc);
}

Permission at(const Ty& formal, const Path& path, Permission fallback) {
    Permission result = Value;
    visitPosition(formal, path, [&](const Ty&, PositionMode mode) {
        result = std::max(result, mode.permission(mode.local ? Read : fallback));
    });
    return result;
}

// An unannotated generic field can acquire a requirement from its uses.
// A concrete sibling or an explicit annotation stays fixed. Every
// compatible declaration must allow inference at the selected position.
bool openPosition(const Ty& declared, const Path& path) {
    if (!declared)
        return true; // An anonymous parameter with no declaration.
    bool open = false, fixed = false;
    visitPosition(declared, path, [&](const Ty& type, PositionMode mode) {
        if (mode.local || mode.explicitMode != Value || !genericData(type))
            fixed = true;
        else
            open = true;
    });
    return open && !fixed;
}

// Keep an aggregate annotation when all its handles have the same
// convention. Otherwise materialize only the individual field modes.
Ty refinePositions(const Ty& type, const Ty& declared, auto requirement) {
    std::optional<Permission> common;
    bool uniform = true;
    Path path;
    auto visit = [&](auto&& self, const Ty& t) -> Ty {
        if (!resourceType(t))
            return t;
        if (modeType(t)) {
            uniform = false;
            return t;
        }
        if (t->kind == K::Product || t->kind == K::Union) {
            auto fields = t->args;
            for (unsigned i = 0; i < fields.size(); ++i) {
                if (t->kind == K::Product)
                    path.push_back(tuplePosition(t, i));
                fields[i] = self(self, fields[i]);
                if (t->kind == K::Product)
                    path.pop_back();
            }
            return withArgs(t, std::move(fields));
        }
        if (!openPosition(declared, path)) {
            uniform = false;
            return t;
        }
        auto need = requirement(path);
        if (common && *common != need)
            uniform = false;
        common = need;
        return requireMode(t, need);
    };
    auto fields = visit(visit, type);
    return uniform && common ? requireMode(type, *common) : fields;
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
    // A union is a set of possible arguments. Its source order need not
    // match the declaration, and a single actual arm can supply the whole
    // argument. Only compatible alternatives can contribute to this slot.
    if (offered->kind == K::Union && concrete->kind != K::Union) {
        Ty selected;
        for (const auto& arm : offered->args) {
            if (!subtype(arm, concrete))
                continue;
            auto candidate = specialize(generic, concrete, arm);
            if (selected && !equal(selected, candidate))
                return concrete; // checkCallback checks every reaching target
            selected = candidate;
        }
        return selected ? selected : concrete;
    }
    auto fields = concrete->args;
    bool changed = false;
    if (generic->kind == K::Fun && offered->kind == K::Fun &&
        generic->args.size() == fields.size() && fields.size() == offered->args.size()) {
        for (size_t i = 0; i + 1 < fields.size(); ++i) {
            if (!resourceType(fields[i]) || !genericData(generic->args[i]))
                continue;
            fields[i] = refinePositions(fields[i], generic->args[i], [&](const Path& path) {
                return at(offered->args[i], path, Read);
            });
            changed |= fields[i] != concrete->args[i];
        }
    } else if (generic->kind == K::Union || generic->kind == K::Product) {
        if (generic->args.size() != fields.size())
            return concrete;
        for (size_t i = 0; i < fields.size(); ++i) {
            Ty field;
            if (generic->kind == K::Union) {
                if (offered->kind == K::Union || subtype(offered, fields[i]))
                    field = offered;
            } else if (offered->kind == K::Product && offered->args.size() == fields.size())
                field = offered->args[i];
            fields[i] = specialize(generic->args[i], fields[i], field);
            changed |= fields[i] != concrete->args[i];
        }
    }
    return changed ? withArgs(concrete, std::move(fields)) : concrete;
}

// Constraints refer to a formal position, never to a variable spelling.
// Bindings retain the original position through destructuring and repacking.
// The ownership pass subsequently validates order, aliasing and all exits.
struct Source {
    size_t parameter;
    Path origin;
    Path path;
    bool callable;
    auto operator<=>(const Source&) const = default;

    std::string name() const {
        return "arg" + std::to_string(parameter + 1) + ownerPosition(origin);
    }
};
using Sources = std::set<Source>;
void merge(Sources& into, const Sources& other) {
    into.insert(other.begin(), other.end());
}
Sources field(const Sources& value, const Projection& position) {
    Sources result;
    for (auto item : value) {
        if (item.path.empty())
            continue;
        auto& step = item.path.front();
        if (!compatibleProjections(step, position))
            continue;
        item.path.erase(item.path.begin());
        result.insert(std::move(item));
    }
    return result;
}

struct Requirements {
    std::vector<std::map<Path, Permission>> needs;
    std::map<unsigned, Sources> bindings;
    std::set<std::string> relations;
    std::vector<Sources> environments;
    bool symbolic;

    Requirements(size_t size, bool inferRelations) : needs(size), symbolic(inferRelations) {}

    void collect(Sources& result, size_t i, const Ty& type, Path path = {}) const {
        if (modeType(type))
            return collect(result, i, type->args[0], std::move(path));
        if (type->kind == K::Product || type->kind == K::Union) {
            for (unsigned n = 0; n < type->args.size(); ++n) {
                auto next = path;
                if (type->kind == K::Product)
                    next.push_back(tuplePosition(type, n));
                collect(result, i, type->args[n], std::move(next));
            }
            return;
        }
        if (resourceType(type) || (symbolic && (genericData(type) || type->kind == K::Fun))) {
            result.insert({i, path, std::move(path), type->kind == K::Fun});
        }
    }

    void bind(const Node& pattern, const Sources& value) {
        if (pattern->op == Op::Var && pattern->binding)
            merge(bindings[pattern->binding], value);
        else if (pattern->op == Op::Match)
            for (auto& child : pattern->args)
                bind(child, value);
        else if (pattern->op == Op::Tuple) {
            for (unsigned i = 0; i < pattern->args.size(); ++i)
                bind(pattern->args[i], field(value, tuplePosition(*pattern, i)));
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
            auto& need = needs[source.parameter][source.origin];
            need = std::max(need, mode);
            if (symbolic && mode != Value)
                relations.insert(source.name() + " -> " + dest + ownerPosition(source.path) + " " +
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
                    name += (name.empty() ? "" : "|") + source.name();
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
                    return field(value, {static_cast<unsigned>(index->get_ui() - 1)});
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
        if (e->op == Op::Var) {
            Sources value;
            for (auto source : bindings[e->binding])
                if (refinePath(e->type, source.path))
                    value.insert(std::move(source));
            return value;
        }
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
            for (unsigned i = 0; i < args.size(); ++i)
                for (auto source : eval(args[i])) {
                    source.path.insert(source.path.begin(), tuplePosition(*e, i));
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

bool refineInputs(const Clauses& clauses, Types& inputs, const Ty& output, const Types& parameters,
                  const Types* generic) {
    Requirements requirements(inputs.size(), false);
    requirements.check(clauses, inputs, output);
    bool changed = false;
    for (size_t i = 0; i < inputs.size(); ++i) {
        if (!parameters[i] || requirements.needs[i].empty())
            continue;
        auto declared = generic ? generic->at(i) : Ty{};
        auto refined = refinePositions(parameters[i], declared, [&](const Path& path) {
            // Propagation through a recursive group is monotone per path.
            auto prior = at(inputs[i], path, Read);
            auto it = requirements.needs[i].find(path);
            return it == requirements.needs[i].end() ? prior : std::max(prior, it->second);
        });
        if (!equal(refined, inputs[i])) {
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
        refineInputs(clauses, inputs, output, parameters, generic);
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
        if (refineInputs(f->clauses, f->sig->inputs, f->sig->output, parameters.at(f),
                         &f->instanceOf->sig->inputs)) {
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
