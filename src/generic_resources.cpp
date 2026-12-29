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

bool supports(const Ty& t, std::string_view capability, bool* inherited = nullptr);

// Permissions are selected at the formal parameter, including nested fields.
// The allocation expression may be unique, but an unannotated A still means
// a read-only argument. An explicit function type has its own fixed contract.
Ty dataType(const Ty& t) {
    if (t->kind == K::Fun || t->kind == K::Pi)
        return t;
    if (modeType(t) && (t->name == "unique" || t->name == "borrow" || t->name == "borrow_mut")) {
        auto data = dataType(t->args.front());
        // Only retain a restriction that the payload does not already
        // enforce. All buffer permissions have the same underlying handle.
        if (t->name != "borrow" && supports(data, "copy"))
            return restrictUsage(data, UsageLimit::NoCopyOrSend);
        return supports(data, "send") ? restrictUsage(data, UsageLimit::NoSend) : data;
    }
    Types fields;
    bool changed = false;
    for (auto& field : t->args) {
        fields.push_back(dataType(field));
        changed |= fields.back() != field;
    }
    if (!changed)
        return t;
    // A borrowed buffer and an owned buffer contribute distinct restrictions
    // at the call. Once these are checked, both supply the same data type to
    // the instance. Preserve named layouts and proof-bearing alternatives.
    if (t->kind == K::Union && !t->application && !t->layout && !dependent(t))
        return unionOf(std::move(fields), t->loc);
    return withArgs(t, std::move(fields));
}

bool supports(const Ty& t, std::string_view capability, bool* inherited) {
    if (!t)
        return true;
    if ((capability == "send" && t->usageLimit != UsageLimit::None) ||
        (capability == "copy" && t->usageLimit == UsageLimit::NoCopyOrSend)) {
        if (inherited)
            *inherited = true;
        return false;
    }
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
    return std::ranges::all_of(t->args,
                               [&](auto& field) { return supports(field, capability, inherited); });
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

    void use(const Node& value, const std::string& capability) {
        record(uses, value->type, capability, value->loc);
        if (!containsRestrictedValue(value->type))
            return;
        // A concrete callback argument can have no type variables left
        // to record. Check the inherited limit at the actual operation.
        // The ownership pass still handles moves of resource handles.
        bool inherited = false;
        if (!supports(dataType(value->type), capability, &inherited) && inherited)
            requireUsage(value, value->type, ty(K::Name, capability, {}, "ebi", value->loc));
    }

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
            use(e, "copy");
        if (e->op == Op::BinaryOp && e->text == "!")
            use(e->args[1], "send");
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
    if (!actual || !formal || actual->kind == K::Fun || !containsRestrictedValue(actual))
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

bool containsRestrictedValue(const Ty& type) {
    if (!type)
        return false;
    if (type->usageLimit != UsageLimit::None || modeType(type) || handle(type))
        return true;
    return std::ranges::any_of(type->args, containsRestrictedValue);
}

Ty preserveUsage(const Ty& source, const Ty& narrowed) {
    if (source == narrowed || narrowed->kind == K::Bottom)
        return narrowed;
    // A test can refine an existing binding to a singleton. It cannot
    // give that binding the permissions of the literal used in the test.
    if (modeType(source) && !modeType(narrowed)) {
        auto data = dataType(source);
        if (data != source)
            return preserveUsage(data, narrowed);
    }
    if (source->kind != K::Union || !containsRestrictedValue(source))
        return restrictUsage(narrowed, source->usageLimit);
    if (narrowed->kind == K::Union) {
        auto arms = narrowed->args;
        for (auto& arm : arms)
            arm = preserveUsage(source, arm);
        return withArgs(narrowed, std::move(arms));
    }
    auto result = narrowed;
    for (auto& arm : source->args)
        if (meet(arm, narrowed)->kind != K::Bottom)
            result = preserveUsage(arm, result);
    return result;
}

bool containsLocalValue(const Ty& type) {
    return findMode(type, "local") != nullptr;
}

bool usageConstraint(const Ty& t) {
    return t && t->kind == K::Name && t->module == "ebi" && t->args.empty() &&
           (t->name == "copy" || t->name == "drop" || t->name == "send");
}

void requireUsage(const Node& at, const Ty& actual, const Ty& bound) {
    bool inherited = false;
    if (supports(actual, bound->name, &inherited))
        return;
    auto code = bound->name == "copy" ? "E_COPY" : bound->name == "drop" ? "E_DROP" : "E_SEND";
    auto detail = inherited ? " with inherited permission restrictions" : "";
    auto reason = at->loc == bound->loc ? "" : "\n" + bound->loc.str() + ": required here";
    fail(at->loc, std::string(code) + ": " + show(actual) + detail + " does not satisfy " +
                      capabilityName(bound->name) + reason);
}

void GenericUsage::add(Function* caller, const Node& call, const Subst& types) {
    if (!call->target || call->abstractCall || types.empty())
        return;
    Subst relevant;
    for (auto& [name, type] : types)
        if (contains(type, K::Var) || containsRestrictedValue(type))
            relevant.emplace(name, type);
    if (!relevant.empty())
        sites.push_back({caller, call->target, call, std::move(relevant)});
}

void GenericUsage::resolve(Program& program) const {
    for (auto* f : program.order)
        f->usage = inferUsage(*f);
    // Every step adds a previously unseen (parameter, capability) pair.
    // Follow the substitutions recorded before selecting an instance, so
    // a recursive cycle cannot hide a requirement or keep growing a type.
    bool changed;
    do {
        changed = false;
        for (auto& site : sites) {
            if (!site.caller)
                continue;
            auto& uses = site.caller->usage;
            auto size = uses.size();
            for (auto& [key, loc] : site.target->usage)
                if (auto it = site.types.find(key.first); it != site.types.end())
                    record(uses, it->second, key.second, loc);
            changed |= size != uses.size();
        }
    } while (changed);
    for (auto& site : sites) {
        for (auto& [key, loc] : site.target->usage) {
            auto it = site.types.find(key.first);
            if (it == site.types.end())
                continue;
            try {
                requireUsage(site.call, it->second, ty(K::Name, key.second, {}, "ebi", loc));
            } catch (const Error& error) {
                if (site.caller)
                    throw;
                fail(site.call->loc, "E_SPECIALIZE: " + std::string(error.what()) + " for " +
                                         site.target->name() + "\n" + site.target->sig->loc.str() +
                                         ": declaration here");
            }
        }
    }
}

InstanceNeed instanceNeed(const Node& call, const Signature& signature, const Subst& types) {
    if (!call->target || call->abstractCall)
        return InstanceNeed::Optional;
    bool restricted =
        std::ranges::any_of(types, containsRestrictedValue, &Subst::value_type::second);
    if (restricted) {
        if (call->target->external)
            fail(call->loc,
                 "E_RESOURCE_ESCAPE: external generic call cannot hide a restricted value"
                 "\n" +
                     signature.loc.str() + ": external signature here");
        for (auto& [key, loc] : inferUsage(*call->target)) {
            if (auto it = types.find(key.first); it != types.end())
                requireUsage(call, it->second, ty(K::Name, key.second, {}, "ebi", loc));
        }
    }
    // A forwarding call can fix an element format while retaining a
    // symbolic length. The enclosing template carries that obligation.
    const auto& cells = call->target->cellConstraints;
    if (std::ranges::any_of(
            cells, [&](const Ty& payload) { return heapTemplate(substitute(payload, types)); }))
        return InstanceNeed::PendingStorage;
    return restricted || !cells.empty() ? InstanceNeed::Required : InstanceNeed::Optional;
}

Subst instanceArguments(const Subst& types) {
    Subst result = types;
    for (auto& [_, type] : result)
        if (containsRestrictedValue(type))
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
    for (auto& [key, _] : f.usage)
        requirements.emplace_back(key.first, capabilityName(key.second));
    return requirements;
}

std::string dumpGenericUsage(const Function& f) {
    std::ostringstream out;
    for (auto& [key, loc] : f.usage)
        out << "  usage " << key.first << " requires " << capabilityName(key.second) << " at "
            << loc.str() << '\n';
    return out.str();
}
} // namespace ebi
