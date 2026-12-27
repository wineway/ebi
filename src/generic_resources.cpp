#include "ebi/generic_resources.hpp"
#include "ebi/contracts.hpp"
#include "ebi/heap.hpp"

#include <algorithm>
#include <sstream>

namespace ebi {
namespace {
bool handle(const Ty& t) {
    return t->kind == K::Name &&
           (heapCell(t) || (t->module == "ebi_mem" && (t->name == "buffer" || t->name == "arena")) ||
            (t->module == "ebi" && (t->name == "buffer" || t->name == "slice")));
}

bool constrained(const Ty& type) {
    if (!type)
        return false;
    if (modeType(type) || handle(type))
        return true;
    return std::ranges::any_of(type->args, constrained);
}

const Type* findMode(const Ty& type, std::string_view mode) {
    if (!type || type->kind == K::Fun || type->kind == K::Pi)
        return nullptr;
    if (modeType(type) && type->name == mode)
        return type.get();
    for (auto& child : type->args)
        if (auto field = findMode(child, mode))
            return field;
    return nullptr;
}

bool localHere(Ty t) {
    for (; modeType(t); t = t->args[0])
        if (t->name == "local")
            return true;
    return false;
}

// Permissions are selected at the formal parameter, including nested fields.
// The allocation expression may be unique, but an unannotated A still means
// a read-only argument. An explicit function type has its own fixed contract.
Ty dataType(const Ty& t) {
    if (t->kind == K::Fun || t->kind == K::Pi)
        return t;
    if (modeType(t) && (t->name == "unique" || t->name == "borrow" || t->name == "borrow_mut"))
        return dataType(t->args.front());
    Types fields;
    bool changed = false;
    for (auto& field : t->args) {
        fields.push_back(dataType(field));
        changed |= fields.back() != field;
    }
    return changed ? withArgs(t, std::move(fields)) : t;
}

bool supports(const Ty& t, std::string_view capability) {
    if (!t)
        return true;
    // The signature of a function does not describe its captures. Those are
    // checked on the closure and at its uses by the flow and ownership passes.
    if (t->kind == K::Fun || t->kind == K::Pi)
        return true;
    if (capability == "drop") {
        // Only tracked fields may need finalization. GC values and borrows
        // need no destructor. The ownership pass inserts the actual drops.
        if (resourceType(t) && !handle(t) && !modeType(t) && t->kind != K::Product &&
            t->kind != K::Union)
            return false;
    } else {
        if (handle(t))
            return false;
        if (modeType(t) && (t->name == "once" || t->name == "unique" || t->name == "borrow_mut" ||
                            (capability == "send" && (t->name == "local" || t->name == "borrow"))))
            return false;
    }
    return std::ranges::all_of(t->args, [&](auto& field) { return supports(field, capability); });
}

std::string capabilityName(std::string_view name) {
    if (name == "copy")
        return "Copy";
    if (name == "drop")
        return "Drop";
    return "Send";
}

// Source-level usage is reported separately from the concrete permission and
// cleanup decisions. A constraint on A never grants ownership of an A.
using Usage = std::map<std::pair<std::string, std::string>, Loc>;
void record(Usage& uses, const Ty& t, const std::string& capability, const Loc& loc) {
    if (!t || t->kind == K::Fun || t->kind == K::Pi)
        return;
    if (t->kind == K::Var)
        uses.try_emplace({t->name, capability}, loc);
    for (auto& field : t->args)
        record(uses, field, capability, loc);
}

void acquired(Usage& uses, const Ty& t) {
    if (t->kind == K::Fun || t->kind == K::Pi)
        return;
    if (modeType(t) && t->name == "unique")
        record(uses, t, "drop", t->loc);
    for (auto& field : t->args)
        acquired(uses, field);
}

bool aggregate(const Node& e) {
    return e->op == Op::Tuple || e->op == Op::Map || e->op == Op::Field || e->op == Op::Cons;
}

// Only simultaneous storage is duplication. Repeated reads, aliases and
// branch alternatives do not duplicate an owner. Never treat a repeated
// pattern variable (a test for equality) as a second stored value.
struct UsageInference {
    Usage uses;
    std::map<unsigned, unsigned> aliases;

    unsigned identity(unsigned id) const {
        auto it = aliases.find(id);
        return it == aliases.end() ? id : it->second;
    }
    void visit(const Node& e, std::set<unsigned>* fields = nullptr) {
        if (e->op == Op::Match || e->op == Op::Generate) {
            auto& pattern = e->args[0];
            auto& value = e->args[1];
            visit(value, fields);
            if (pattern->op == Op::Var && value->op == Op::Var && pattern->binding)
                aliases[pattern->binding] = identity(value->binding);
            return;
        }
        if (e->op == Op::Var && fields && e->binding &&
            !fields->insert(identity(e->binding)).second)
            record(uses, e->type, "copy", e->loc);
        if (e->op == Op::BinaryOp && e->text == "!")
            record(uses, e->args[1]->type, "send", e->loc);
        std::set<unsigned> nested;
        auto slots = aggregate(e) ? (fields ? fields : &nested) : nullptr;
        for (auto& arg : e->args)
            visit(arg, slots);
        visit(e->clauses);
    }
    void visit(const Clauses& clauses) {
        for (auto& row : clauses)
            for (auto& body : row.body)
                visit(body);
    }
};

Usage inferUsage(const Function& f) {
    UsageInference result;
    for (auto& t : f.sig->inputs)
        acquired(result.uses, t);
    for (auto& [name, bound] : f.sig->constraints)
        if (usageConstraint(bound))
            result.uses[{name, bound->name}] = bound->loc;
    result.visit(f.clauses);
    return std::move(result.uses);
}

// Validate the representation at boundaries where a structural conversion
// could drop the last mention of a restricted field. A mode on term() does
// not supply the missing field paths needed to finalize an aggregate.
void transfer(const Node& at, Ty actual, Ty formal, const Loc& declaration) {
    if (!actual || !formal || actual->kind == K::Fun || !constrained(actual))
        return;
    if (actual->kind == K::Union) {
        for (auto& arm : actual->args)
            transfer(at, arm, formal, declaration);
        return;
    }
    if (formal->kind == K::Union) {
        bool compatible = false;
        for (auto& arm : formal->args) {
            if (!subtype(actual, arm))
                continue;
            transfer(at, actual, arm, declaration);
            compatible = true;
        }
        if (compatible)
            return;
    }
    if (auto local = findMode(actual, "local");
        local && (!findMode(formal, "local") || (localHere(actual) && !localHere(formal))))
        fail(at->loc, "E_LOCAL_ESCAPE: result or parameter cannot hide a local value"
                      "\n" +
                          local->loc.str() +
                          ": local value originates here"
                          "\n" +
                          declaration.str() + ": unqualified contract here");
    if (resourceType(actual) && !resourceType(formal))
        fail(at->loc, "E_RESOURCE_ESCAPE: cannot hide " + show(actual) + " in " + show(formal) +
                          "\n" + declaration.str() + ": parameter or result declared here");
    if (modeType(actual) || modeType(formal)) {
        // Qualifying the outer object cannot vouch for a field which was
        // itself local. Recheck the underlying shape after removing modes.
        while (modeType(actual))
            actual = actual->args[0];
        while (modeType(formal))
            formal = formal->args[0];
        return transfer(at, actual, formal, declaration);
    }
    if (actual->kind == K::Product && formal->kind == K::Product &&
        actual->args.size() == formal->args.size()) {
        for (size_t i = 0; i < actual->args.size(); ++i)
            transfer(at, actual->args[i], formal->args[i], declaration);
    } else if (actual->kind == K::Map && formal->kind == K::Map) {
        for (auto& field : actual->args) {
            auto matching = std::ranges::find_if(formal->args, [&](auto& expected) {
                return equal(field->args[0], expected->args[0]);
            });
            transfer(at, field, matching == formal->args.end() ? ty(K::Any) : *matching,
                     declaration);
        }
    } else if (formal->kind == K::List && actual->kind == K::List) {
        transfer(at, actual->args[0], formal->args[0], declaration);
    } else if (formal->kind == K::List && actual->kind == K::Cons) {
        transfer(at, actual->args[0], formal->args[0], declaration);
        transfer(at, actual->args[1], formal, declaration);
    }
}

void checkNode(const Node& e) {
    if (e->op == Op::Catch && !e->args.empty() && containsLocalValue(e->args.front()->type))
        fail(e->loc, "E_LOCAL_ESCAPE: catch cannot preserve the lifetime of a local value");
    if (e->op == Op::Field && e->args.size() == 2) {
        auto& key = e->args.front()->type;
        if (key && key->kind != K::Literal && key->kind != K::Integer &&
            (containsLocalValue(key) || containsLocalValue(e->args.back()->type)))
            fail(e->loc, "E_LOCAL_ESCAPE: a computed map key would hide a local field");
    }
    if (e->op == Op::BinaryOp && e->text == "!") {
        const auto& value = e->args[1];
        if (findMode(value->type, "local") || findMode(value->type, "once"))
            fail(value->loc, "E_SEND: a message cannot carry a local or single-use value");
    }
    if (e->op == Op::Call && e->target && e->target->sig) {
        const auto& sig = *e->target->sig;
        for (size_t i = 0; i < e->args.size(); ++i)
            transfer(e->args[i], e->args[i]->type, sig.inputs[i], sig.loc);
    } else if (e->op == Op::Apply) {
        const auto& fn = e->args.front();
        auto type = base(fn->type);
        if (type->kind == K::Fun && type->args.size() == e->args.size())
            for (size_t i = 1; i < e->args.size(); ++i)
                transfer(e->args[i], e->args[i]->type, type->args[i - 1], fn->loc);
    } else if (e->op == Op::Call && !e->target) {
        for (auto& arg : e->args) {
            if (!containsLocalValue(arg->type))
                continue;
            if (e->text == "throw" || e->text == "error" || e->text == "exit" ||
                e->text.starts_with("spawn") || e->text == "display" || e->module == "io")
                fail(arg->loc, "E_LOCAL_ESCAPE: a local value cannot cross " + e->text);
            if (!containsLocalValue(base(arg->type)))
                continue;
            bool dynamic = (e->text == "element" || e->text == "map_get") &&
                           e->args.front()->type->kind != K::Integer &&
                           e->args.front()->type->kind != K::Literal;
            bool imprecise =
                (e->text == "element" || e->text == "map_get") && e->type->kind == K::Any;
            if (dynamic || imprecise || e->text == "tuple_to_list" || e->text == "list_to_tuple")
                fail(arg->loc, "E_LOCAL_ESCAPE: " + e->text + " would hide a local field");
        }
    }
}
} // namespace

bool containsLocalValue(const Ty& type) {
    return findMode(type, "local") != nullptr;
}

bool usageConstraint(const Ty& t) {
    return t && t->kind == K::Name && t->module == "ebi" && t->args.empty() &&
           (t->name == "copy" || t->name == "drop" || t->name == "send");
}

void requireUsage(const Node& at, const Ty& actual, const Ty& bound) {
    if (supports(actual, bound->name))
        return;
    auto code = bound->name == "copy" ? "E_COPY" : bound->name == "drop" ? "E_DROP" : "E_SEND";
    fail(at->loc, std::string(code) + ": " + show(actual) + " does not satisfy " +
                      capabilityName(bound->name) + "\n" + bound->loc.str() + ": required here");
}

bool requiresResourceInstance(const Node& call, const Signature& signature, const Subst& types) {
    if (!call->target || call->abstractCall ||
        !std::ranges::any_of(types, [](const auto& pair) { return constrained(pair.second); }))
        return false;
    if (call->target->external)
        fail(call->loc, "E_RESOURCE_ESCAPE: external generic call cannot hide a restricted value"
                        "\n" +
                            signature.loc.str() + ": external signature here");
    for (auto& [key, loc] : inferUsage(*call->target)) {
        if (auto it = types.find(key.first); it != types.end())
            requireUsage(call, it->second, ty(K::Name, key.second, {}, "ebi", loc));
    }
    return true;
}

Subst instanceArguments(const Subst& types) {
    Subst result = types;
    for (auto& [_, type] : result)
        if (constrained(type))
            type = dataType(type);
    return result;
}

Node genericReference(const Function& caller, Node value) {
    // Binding identities are unique across scopes. Do not infer a target
    // through a join, a destructuring operation or an unchecked call.
    std::map<unsigned, Node> aliases;
    if (value->op == Op::Var) {
        walk(caller.clauses, [&](const Node& e) {
            if (e->op != Op::Match || e->args[0]->op != Op::Var)
                return;
            auto id = e->args[0]->binding;
            if (!id)
                return;
            if (!aliases.try_emplace(id, e->args[1]).second)
                aliases[id].reset();
        });
        std::set<unsigned> visited;
        while (value && value->op == Op::Var && visited.insert(value->binding).second) {
            auto it = aliases.find(value->binding);
            if (it == aliases.end())
                return {};
            value = it->second;
        }
    }
    if (value && value->op == Op::Ref && value->target && !value->target->external)
        return value;
    return {};
}

void checkGenericUsage(Program& program) {
    for (auto f : program.order) {
        std::set<unsigned> enclosing;
        walk(f->clauses, [&](const Node& e) {
            if (e->op == Op::Var && e->binding)
                enclosing.insert(e->binding);
            for (auto& join : e->merges)
                enclosing.insert(join.binding);
            if (e->op == Op::Lambda) {
                // Binding IDs distinguish a shadowing lambda argument from an
                // equality pattern that refers back to a surrounding local.
                walk(e->clauses, [&](const Node& v) {
                    if (v->op == Op::Var && enclosing.contains(v->binding)) {
                        if (auto local = findMode(v->type, "local"))
                            fail(
                                v->loc,
                                "E_LOCAL_ESCAPE: captured local requires a tracked closure lifetime"
                                "\n" +
                                    local->loc.str() +
                                    ": local value originates here"
                                    "\n" +
                                    e->loc.str() + ": closure created here");
                    }
                });
            }
            checkNode(e);
        });
        for (auto& row : f->clauses) {
            auto& result = row.body.back();
            transfer(result, result->type, f->sig->output, f->sig->loc);
        }
    }
}

std::vector<std::pair<std::string, std::string>> usageRequirements(const Function& f) {
    std::vector<std::pair<std::string, std::string>> requirements;
    for (auto& [key, _] : inferUsage(f))
        requirements.emplace_back(key.first, capabilityName(key.second));
    return requirements;
}

std::string dumpGenericUsage(const Function& f) {
    std::ostringstream out;
    for (auto& [key, loc] : inferUsage(f))
        out << "  usage " << key.first << " requires " << capabilityName(key.second) << " at "
            << loc.str() << '\n';
    return out.str();
}
} // namespace ebi
