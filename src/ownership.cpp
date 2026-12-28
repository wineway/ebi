#include "ebi/contracts.hpp"
#include "ebi/heap.hpp"
#include "ebi/arrays.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/records.hpp"
#include "guard_effects.hpp"
#include "owner_origins.hpp"

#include <algorithm>
#include <ranges>

namespace ebi {
namespace {
using Id = ResourceId;
constexpr auto read = Permission::Read;
constexpr auto write = Permission::Write;
constexpr auto own = Permission::Own;

struct Ref {
    Id id;
    Path path;
    auto operator<=>(const Ref&) const = default;
};
using Value = std::vector<Ref>;

struct Resource {
    Loc loc;
    Permission permission;
    std::string source;
    bool region{};
    bool arena{};
    ResourceId identity{}, parentRegion{};
    // Nontrivial callees can choose an owned argument or a fresh result.
    // Keep the set of possible inputs for conditional cleanup comparisons.
    std::set<ResourceId> transferred;
    bool local{};
    // A local result narrows permission without creating an independent
    // resource. Follow this link to the exact holder valid at the call.
    Id borrowedFrom{};
};
struct State {
    std::map<std::string, Value> vars;
    std::map<Id, Loc> moved, invalidated;
    std::set<Id> conditional;
    std::map<Id, std::pair<Permission, Loc>> reserved;
    bool reachable{true};
};

struct Anchor {
    Node expr;
    Ref ref;
    bool immediate{}, operand{};
    std::string binding;
    std::vector<ExistingOwner> existing;
};

bool builtin(const Ty& t, std::string_view module, std::string_view n) {
    return t && t->kind == K::Name && t->module == module && t->name == n;
}
bool isHandle(const Ty& t) {
    return builtin(t, "ebi_mem", "buffer") || builtin(t, "ebi", "buffer") ||
           builtin(t, "ebi_mem", "arena") || heapCell(t);
}
bool containsHandle(const Ty& t) {
    if (!t) return false;
    return isHandle(t) || std::ranges::any_of(t->args, containsHandle);
}
bool plainField(const Ty& t) {
    return t && !resourceType(t) && !containsSlice(t) && !containsLocalValue(t);
}
Permission use(const Ty& t, Permission fallback) {
    if (!modeType(t)) return fallback;
    if (t->name == "unique") return own;
    if (t->name == "borrow_mut") return write;
    if (t->name == "borrow") return read;
    return use(t->args[0], fallback);
}
std::optional<std::string> tagOf(const Ty& t) {
    if (t && t->kind == K::Product && !t->args.empty() && t->args[0]->kind == K::Literal)
        return t->args.front()->name;
    return {};
}
std::optional<std::string> tagOf(const Node& p) {
    if (p->op == Op::Match) {
        if (auto t = tagOf(p->args[0])) return t;
        return tagOf(p->args[1]);
    }
    if (p->op == Op::Tuple && !p->args.empty() && p->args[0]->op == Op::Atom)
        return p->args.front()->text;
    return tagOf(p->type);
}
// A catch-all pattern may already be narrowed to the unhandled tags.
// Distinguish paths even when more than one tag carries a handle.
bool possiblePath(const Ty& t, const Path& path, size_t depth) {
    if (!t || t->kind == K::Any || t->kind == K::Var || t->kind == K::Meta) return true;
    if (modeType(t)) return possiblePath(t->args[0], path, depth);
    if (t->kind == K::Union)
        return std::ranges::any_of(t->args, [&](const Ty& alt) {
            return possiblePath(alt, path, depth);
        });
    if (depth == path.size() || t->kind != K::Product) return containsHandle(t);
    const auto& step = path[depth];
    if (step.arity != t->args.size()) return false;
    if (auto tag = tagOf(t); tag && step.tag && *tag != *step.tag) return false;
    return possiblePath(t->args[step.field], path, depth + 1);
}
bool fits(const Ref& ref, const Node& p, size_t depth = 0) {
    if (p->op == Op::Match)
        return fits(ref, p->args[0], depth) && fits(ref, p->args[1], depth);
    if (p->op == Op::Var) return possiblePath(p->type, ref.path, depth);
    // An opaque handle has no source-level destructuring pattern. For an
    // aggregate, follow every enclosing tuple, not just the outermost tag.
    if (p->op != Op::Tuple || depth == ref.path.size()) return false;
    auto& step = ref.path[depth];
    if (p->args.size() != step.arity) return false;
    if (auto tag = tagOf(p); tag && step.tag && *tag != *step.tag) return false;
    return fits(ref, p->args[step.field], depth + 1);
}
Value matching(const Value& value, const Node& p) {
    Value result;
    for (auto& ref : value)
        if (fits(ref, p)) result.push_back(ref);
    return result;
}
Value project(const Value& value, size_t pos) {
    Value result;
    for (auto ref : value) {
        if (ref.path.empty() || ref.path.front().field != pos) continue;
        ref.path.erase(ref.path.begin());
        result.push_back(std::move(ref));
    }
    return result;
}
// Two projections are mutually exclusive only when the same enclosing
// value would have to have two incompatible shapes. Different field numbers
// alone do not prove exclusivity: both fields of a tuple exist together.
bool exclusive(const Path& a, const Path& b) {
    for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        if (a[i].arity != b[i].arity || (a[i].tag && b[i].tag && a[i].tag != b[i].tag))
            return true;
        if (a[i].field != b[i].field) break;
    }
    return false;
}
bool repeated(const Value& value, const Ref& ref) {
    return std::ranges::any_of(value, [&](const Ref& item) {
        return item.id == ref.id && !exclusive(item.path, ref.path);
    });
}
bool has(const Value& value, Id id) {
    return std::ranges::any_of(value, [=](auto& ref) { return ref.id == id; });
}
void merge(Value& into, const Value& other) {
    for (auto& ref : other)
        if (std::ranges::find(into, ref) == into.end()) into.push_back(ref);
}
// In "case Flag of true -> fresh(); false -> B end", the temporary
// obligation exists only when the selected value is not the existing B.
// Select a pre-existing name, never an alias of the new result itself.
std::vector<ExistingOwner> existing(const Ref& ref, const Value& choices, size_t firstNew,
                                    const State& state) {
    std::vector<ExistingOwner> result;
    for (auto& other : choices) {
        if (other.id >= firstNew || state.moved.contains(other.id) ||
            exclusive(other.path, ref.path) ||
            !std::ranges::equal(other.path, ref.path, {}, &Projection::field, &Projection::field))
            continue;
        for (auto& [name, aliases] : state.vars) {
            if (std::ranges::any_of(aliases, [=](auto& a) { return a.id >= firstNew; })) continue;
            auto old = std::ranges::find(aliases, other.id, &Ref::id);
            if (old == aliases.end()) continue;
            result.push_back({name, old->path});
            break;
        }
    }
    return result;
}
bool retained(const State& state, Id id) {
    for (auto& [_, value] : state.vars)
        if (has(value, id)) return true;
    return false;
}

// A source begin ... end groups expressions without creating a new Erlang
// binding scope. A block serving as a try body or timeout still has its own
// sequence, since it is not a statement of the surrounding sequence.
Nodes statements(const Nodes& source) {
    Nodes result;
    for (auto& e : retainedStatements(source)) {
        if (e->op == Op::Block) {
            auto inner = statements(e->args);
            result.insert(result.end(), inner.begin(), inner.end());
        } else {
            result.push_back(e);
        }
    }
    return result;
}

// For aggregate values use the permission of the actual field. Wrapping
// an entire tuple with unique/1 explicitly transfers every owned field.
Permission access(const Ty& type, const Path& path, size_t depth = 0) {
    if (!type) return Permission::Value;
    if (modeType(type)) return use(type, access(type->args[0], path, depth));
    if (type->kind == K::Union) {
        Permission result = Permission::Value;
        for (auto& alt : type->args) {
            if (depth < path.size() && tagOf(alt) && path[depth].tag && tagOf(alt) != path[depth].tag)
                continue;
            result = std::max(result, access(alt, path, depth));
        }
        return result;
    }
    if (depth == path.size()) return isHandle(type) ? read : Permission::Value;
    if (type->kind != K::Product || type->args.size() != path[depth].arity) return Permission::Value;
    return access(type->args[path[depth].field], path, depth + 1);
}

// A local return may refer to an input or caller storage. It may never
// convert an Arena child into a result or accept an independent owner.
bool localAt(const Ty& t, const Path& path, size_t depth = 0) {
    if (modeType(t)) return t->name == "local" || localAt(t->args[0], path, depth);
    if (t->kind == K::Union)
        return std::ranges::any_of(t->args, [&](const Ty& alt) {
            if (depth < path.size() && tagOf(alt) && path[depth].tag && tagOf(alt) != path[depth].tag)
                return false;
            return localAt(alt, path, depth);
        });
    if (depth >= path.size() || t->kind != K::Product || t->args.size() != path[depth].arity)
        return false;
    return localAt(t->args[path[depth].field], path, depth + 1);
}

class Ownership {
    const Function& fn;
    FunctionContract& contract;
    OwnerFlow& flow;
    const LocalResults& locals;
    const bool trackOwners;
    // One stable identity can pass through multiple ownership bindings.
    // The old binding is dead after a move, even if the callee returns it.
    std::vector<Resource> resources{{}};
    // Only a fresh binding to a static projection can stand for an
    // intermediate record in an update. Bindings distinguish snapshots
    // even when the two tuples happen to contain identical owners.
    std::map<unsigned, Node> fieldSources;
    struct Scope {
        std::vector<Anchor> anchors;
        const Nodes& body;
        size_t position{};
    };
    std::vector<Scope> scopes;

    bool usedLater(const std::string& name) const {
        for (auto& scope : scopes) {
            for (size_t i = scope.position + 1; i < scope.body.size(); ++i) {
                bool used = false;
                walk(scope.body[i], [&](const Node& x) {
                    used |= x->op == Op::Var && x->text == name;
                });
                if (used) return true;
            }
        }
        return false;
    }
    unsigned loan{};
    std::map<Id, std::vector<Id>> localBorrows;

    [[noreturn]] void reject(const Node& site, Id id, const std::string& reason) const {
        auto& resource = resources.at(id);
        fail(site->loc, reason + " in " + fn.name() + "\n" + resource.loc.str() +
                            ": resource acquired from " + resource.source);
    }

    void event(Action action, Id id, const Node& e, const std::string& source = {}) {
        auto borrow = action == Action::Read || action == Action::Write;
        contract.events.push_back({action, resources.at(id).identity, e->valueId, e->loc, borrow ? ++loan : 0, source});
    }

    static LocalResults::Path fieldPath(const Path& path) {
        LocalResults::Path keys;
        for (auto& projection : path) keys.push_back("." + std::to_string(projection.field + 1));
        return keys;
    }

    Id holder(Id id) const {
        while (resources[id].borrowedFrom) id = resources[id].borrowedFrom;
        return id;
    }

    struct Inputs {
        const LocalResults::Fields* fields{};
        std::vector<Value> arguments;
        std::set<Id> temporary;
        bool callback{};
    };

    std::set<Id> sources(const Path& path, const Inputs& inputs) const {
        std::set<Id> result;
        bool unknown = inputs.callback;
        if (inputs.fields) {
            auto it = inputs.fields->find(fieldPath(path));
            if (it != inputs.fields->end()) {
                unknown = false;
                for (auto& source : it->second) {
                    if (!source.input) {
                        result.insert(0);
                        unknown |= source.callback;
                        continue;
                    }
                    const auto& actual = inputs.arguments.at(source.input - 1);
                    for (auto& ref : actual)
                        if (fieldPath(ref.path) == source.field) result.insert(ref.id);
                }
            }
        }
        // An indirect callback can return any compatible input unless its
        // actual target and result sources have been established.
        if (unknown)
            for (auto& argument : inputs.arguments)
                for (auto& ref : argument) result.insert(ref.id);
        if (result.empty()) result.insert(0);
        return result;
    }

    Value create(const Ty& type, const Node& e, Permission mode, const std::string& source,
                 Id region = 0, Path path = {}, bool local = false, const Inputs* inputs = nullptr) {
        if (!type || type->kind == K::Fun || !containsHandle(type)) return {};
        if (modeType(type))
            return create(type->args[0], e, use(type, mode), source, region, std::move(path),
                          local || type->name == "local", inputs);
        if (isHandle(type)) {
            auto arena = builtin(type, "ebi_mem", "arena");
            if (local && mode == own) mode = e->stack ? write : read;
            Value result;
            auto origins = local && inputs ? sources(path, *inputs) : std::set<Id>{0};
            for (Id parent : origins) {
                if (parent && inputs->temporary.contains(holder(parent)))
                    reject(e, parent, "E_LOCAL_ESCAPE: returned borrow outlives a temporary argument");
                if (parent && resources[parent].permission < mode)
                    reject(e, parent, "E_PERMISSION: cannot upgrade a local borrow");
                Id id = static_cast<Id>(resources.size());
                auto identity = parent ? resources[parent].identity : id;
                auto area = parent ? resources[parent].parentRegion : region;
                resources.push_back({e->loc, region ? write : mode, source, region != 0 || arena || local,
                                     arena, identity, area, {}, local, parent});
                if (parent) localBorrows[holder(parent)].push_back(id);
                event(Action::Acquire, id, e, source);
                result.push_back({id, path});
            }
            return result;
        }
        if (type->kind != K::Product && type->kind != K::Union)
            fail(e->loc, "E_RESOURCE_ESCAPE: this container cannot track owners in " + show(type));
        Value result;
        for (unsigned i = 0; i < type->args.size(); ++i) {
            Path field = path;
            if (type->kind == K::Product)
                field.push_back({i, static_cast<unsigned>(type->args.size()), tagOf(type)});
            merge(result, create(type->args[i], e, mode, source, region, std::move(field), local,
                                 inputs));
        }
        return result;
    }

    void live(const Ref& ref, const State& state, const Node& at) const {
        auto owner = holder(ref.id);
        if (auto it = state.moved.find(owner); it != state.moved.end()) {
            auto message = "E_USE_AFTER_MOVE: resource was consumed at " + it->second.str();
            if (owner != ref.id) message += ", local borrow at " + resources[ref.id].loc.str();
            reject(at, owner, message);
        }
        if (auto it = state.invalidated.find(ref.id); it != state.invalidated.end())
            reject(at, ref.id, "E_BORROW_CONFLICT: local borrow overlaps access at " +
                                   it->second.str() + ", source acquired at " + resources[owner].loc.str());
    }

    void bind(const Node& p, const Value& value, State& state) {
        if (p->op == Op::Match) {
            for (auto& child : p->args) bind(child, matching(value, child), state);
        } else if (p->op == Op::Var) {
            if (p->text == "_") return;
            auto it = state.vars.find(p->text);
            if (it != state.vars.end() && it->second != value && (!it->second.empty() || !value.empty()))
                fail(p->loc, "E_RESOURCE_MATCH: repeated binding does not identify the same resource");
            state.vars[p->text] = value;
        } else if (p->op == Op::Tuple) {
            for (size_t i = 0; i < p->args.size(); ++i)
                bind(p->args[i], project(value, i), state);
        } else if (!value.empty())
            reject(p, value.front().id, "E_RESOURCE_MATCH: pattern may expose a restricted value");
    }

    void reserve(const Node& arg, const Value& refs, const Ty& type, State& state,
                 const std::string& target) {
        Value accepted;
        for (auto& ref : refs) {
            live(ref, state, arg);
            auto mode = access(type, ref.path);
            auto& r = resources[ref.id];
            if (mode == Permission::Value)
                reject(arg, ref.id, "E_RESOURCE_ESCAPE: " + target + " cannot erase storage restrictions");
            if (r.arena && target != "ebi_mem:alloc" && target != "ebi_mem:alloc_uninit" &&
                target != "ebi_mem:__close_arena")
                reject(arg, ref.id, "E_REGION_ESCAPE: an Arena is local to its block");
            if (mode > r.permission)
                reject(arg, ref.id, mode == own
                    ? "E_PERMISSION: ownership required by " + target
                    : "E_PERMISSION: exclusive write access required by " + target);
            auto [it, fresh] = state.reserved.try_emplace(holder(ref.id), mode, arg->loc);
            if (!fresh && it->second.first == mode && has(accepted, ref.id) && !repeated(accepted, ref)) {
                accepted.push_back(ref);
                continue;
            }
            if (!fresh && (mode != read || it->second.first != read))
                reject(arg, ref.id, "E_BORROW_CONFLICT: overlapping access, reserved at " +
                                          it->second.second.str());
            accepted.push_back(ref);
            event(mode == own ? Action::Move : mode == write ? Action::Write : Action::Read,
                  ref.id, arg, target);
        }
    }

    // Record interference now but diagnose it only if the earlier alias
    // really is used again. Its last use ends the loan, without annotations.
    void invalidate(Id id, Permission mode, const Loc& where, State& state) const {
        auto aliases = localBorrows.find(holder(id));
        if (aliases == localBorrows.end()) return;
        for (Id alias : aliases->second) {
            if (mode == read && resources[alias].permission == read) continue;
            Id parent = id;
            while (parent && parent != alias) parent = resources[parent].borrowedFrom;
            if (parent != alias) state.invalidated.try_emplace(alias, where);
        }
    }

    void cleanup(const Anchor& anchor, const State& exit, const Value& result, bool canFail,
                 bool published = false) {
        auto& [expr, ref, immediate, operand, binding, alternatives] = anchor;
        if (resources[ref.id].permission != own || resources[ref.id].region) return;
        auto moved = exit.moved.contains(ref.id) && !exit.conditional.contains(ref.id);
        std::vector<Path> forwarded;
        const auto origin = resources[ref.id].identity;
        for (auto& value : result) {
            const auto& candidate = resources[value.id];
            if (!published && candidate.borrowedFrom && holder(value.id) == ref.id)
                reject(expr, value.id, "E_LOCAL_ESCAPE: borrowed owner is destroyed at scope exit");
            if ((!binding.empty() || candidate.identity == origin || candidate.transferred.contains(origin)) &&
                std::ranges::find(forwarded, value.path) == forwarded.end())
                forwarded.push_back(value.path);
        }
        // A plain pass-through returns the existing object directly. No
        // destructor record, boxing, move call or ownership flag is generated.
        bool delivered = has(result, ref.id) && !exit.conditional.contains(ref.id);
        bool exceptionOnly = delivered || moved || published;
        if (exceptionOnly && !canFail) return;
        event(Action::Drop, ref.id, expr, immediate ? "full-expression" :
              exceptionOnly ? "exception" : "scope-exit");
        auto& plans = operand ? contract.boundCleanups : contract.cleanups;
        plans[expr->valueId].push_back({resources[ref.id].identity, ref.path, forwarded, immediate,
                                        exceptionOnly, binding, alternatives});
    }

    static bool throws(const Nodes& body) {
        bool result = false;
        for (auto& e : body)
            walk(e, [&](const Node& x) {
                if (!x->erased && (x->op == Op::Call || x->op == Op::Apply ||
                    x->op == Op::BinaryOp || x->op == Op::Match || x->op == Op::Try ||
                    x->op == Op::Receive || x->op == Op::Case)) result = true;
            });
        return result;
    }

    void deliver(const Value& value, const State& state, const Node& site, const Ty& resultType) {
        Value seen;
        for (auto& ref : value) {
            live(ref, state, site);
            auto& r = resources[ref.id];
            if (repeated(seen, ref))
                reject(site, ref.id, "E_DUPLICATE_OWNER: the same resource occurs in multiple fields");
            seen.push_back(ref);
            if (localAt(resultType, ref.path) && (r.local || (!r.region && r.permission != own))) {
                if (r.parentRegion)
                    reject(site, ref.id, "E_REGION_ESCAPE: borrowed result outlives its Arena");
                if (r.borrowedFrom && resources[holder(ref.id)].permission == own)
                    reject(site, ref.id, "E_LOCAL_ESCAPE: a local result would outlive its owner");
                if (access(resultType, ref.path) > r.permission)
                    reject(site, ref.id, "E_PERMISSION: cannot upgrade a local buffer result");
                event(Action::Return, ref.id, site, r.source);
                // The local result summary retains the precise input field.
                continue;
            }
            if (r.region) reject(site, ref.id, "E_REGION_ESCAPE: a regional handle cannot be returned");
            if (localAt(resultType, ref.path))
                reject(site, ref.id, "E_PERMISSION: a local result cannot hide an independent owner");
            if (r.permission != own)
                reject(site, ref.id, "E_PERMISSION: cannot return a borrowed resource as an owner");
            if (access(resultType, ref.path) == Permission::Value)
                reject(site, ref.id, "E_RESOURCE_ESCAPE: result type would hide a resource");
            event(Action::Return, ref.id, site, r.source);
            contract.resultSources.insert(r.source);
        }
    }

    struct ExitPlan {
        std::vector<Anchor> anchors;
        bool canFail{};
    };

    void close(const ExitPlan& plan, const State& state, const Value& result,
               const std::set<Id>& published = {}) {
        for (auto& a : plan.anchors)
            cleanup(a, state, result, plan.canFail, published.contains(a.ref.id));
    }

    Value sequence(const Nodes& source, State& state, std::vector<Anchor> anchors = {},
                   ExitPlan* deferred = nullptr, bool onlyAliases = false, const Clause* clause = nullptr) {
        auto body = statements(source);
        scopes.push_back({std::move(anchors), body});
        Value result;
        for (size_t i = 0; i < body.size(); ++i) {
            scopes.back().position = i;
            auto& e = body[i];
            auto start = resources.size();
            result = eval(e, state);
            if (i + 1 == body.size()) break;
            // A discarded temporary expires before the next expression.
            // The alias for the whole RHS, if any, counts as retention.
            for (auto& ref : result) {
                if (ref.id < start || resources[ref.id].permission != own) continue;
                Anchor held{e, ref, !retained(state, ref.id), false, {},
                            existing(ref, result, start, state)};
                if (held.immediate) {
                    cleanup(held, state, {}, false);
                    state.moved[ref.id] = e->loc;
                } else {
                    scopes.back().anchors.push_back(std::move(held));
                }
            }
        }
        ExitPlan plan{std::move(scopes.back().anchors)};
        plan.canFail = !onlyAliases && !plan.anchors.empty() &&
                       (throws(body) || (clause && guardMayThrow(*clause)));
        scopes.pop_back();
        if (deferred) *deferred = std::move(plan);
        else close(plan, state, result);
        return result;
    }

    struct Branch {
        State state;
        Value result;
        ExitPlan plan;
    };
    Value join(const std::vector<Branch>& branches, State& state, const Node& site) {
        if (branches.empty()) {
            state.reachable = false;
            return {};
        }
        Value result;
        std::map<Id, size_t> moves, returns;
        state = branches.front().state;
        for (auto& b : branches) {
            std::erase_if(state.vars, [&](const auto& entry) {
                return !b.state.vars.contains(entry.first);
            });
            for (auto& [id, at] : b.state.moved) {
                ++moves[id];
                state.moved.emplace(id, at);
            }
            state.invalidated.insert(b.state.invalidated.begin(), b.state.invalidated.end());
            state.conditional.insert(b.state.conditional.begin(), b.state.conditional.end());
            merge(result, b.result);
            for (auto& [name, refs] : b.state.vars)
                if (auto it = state.vars.find(name); it != state.vars.end()) merge(it->second, refs);
        }
        // A result selected from pass(B) and B is live on both branches,
        // even though the original name B is dead on one of them. Reuse the
        // forwarded holder if its identity is known. When a callee may have
        // returned a different owner, retain both possible identities. This
        // changes only the static holder, never the runtime representation.
        std::map<Id, Id> replacements;
        auto reconcile = [&](Value& refs, const std::string* name) {
            Value live;
            for (auto ref : refs) {
                auto previous = ref.id;
                bool invalid = state.moved.contains(previous);
                if (invalid && !std::ranges::any_of(branches, [&](const Branch& branch) {
                        auto& source = name ? branch.state.vars.at(*name) : branch.result;
                        return branch.state.moved.contains(previous) && has(source, previous);
                    })) {
                    auto [it, fresh] = replacements.try_emplace(previous);
                    if (fresh) {
                        auto same = std::ranges::find_if(refs, [&](const Ref& other) {
                            return !state.moved.contains(other.id) &&
                                   resources[other.id].identity == resources[previous].identity;
                        });
                        if (same != refs.end()) it->second = same->id;
                        else {
                            it->second = static_cast<Id>(resources.size());
                            auto next = resources[previous];
                            next.loc = site->loc;
                            resources.push_back(std::move(next));
                            event(Action::Acquire, it->second, site, "same owner after branch");
                        }
                    }
                    ref.id = it->second;
                }
                if (std::ranges::find(live, ref) == live.end()) live.push_back(std::move(ref));
            }
            refs = std::move(live);
        };
        if (!moves.empty() && branches.size() > 1) {
            reconcile(result, nullptr);
            for (auto& [name, refs] : state.vars)
                if (!refs.empty()) reconcile(refs, &name);
        }
        for (auto& branch : branches) {
            // Multiple mutually exclusive projections still describe only
            // one path through this branch.
            std::set<Id> delivered;
            for (auto& ref : branch.result) {
                auto it = replacements.find(ref.id);
                delivered.insert(it == replacements.end() ? ref.id : it->second);
            }
            for (auto id : delivered) ++returns[id];
        }
        for (auto& [id, count] : moves)
            if (count != branches.size()) state.conditional.insert(id);
        for (auto& [id, count] : returns)
            if (count != branches.size()) state.conditional.insert(id);
        return result;
    }

    // When a name escapes a subexpression independently of its result, the
    // enclosing body takes responsibility only on success. On failure the
    // inner scope is still responsible. begin groups expressions and does not
    // shorten the lifetime of any name, including a never-read _B.
    std::set<Id> publish(const Node& control, const State& state, size_t firstNew,
                         const Value& result) {
        std::set<Id> published;
        if (!control || !state.reachable || scopes.empty()) return published;
        // An exported local borrow also keeps its named owner in scope.
        // An owner held only in an individual branch cannot be referenced
        // after the join and must not leave a dangling borrow there.
        std::map<Id, Id> needed;
        for (auto& [name, refs] : state.vars) {
            if (refs.empty() || !usedLater(name)) continue;
            for (auto& ref : refs) {
                auto owner = holder(ref.id);
                if (owner != ref.id && owner >= firstNew && resources[owner].permission == own)
                    needed.emplace(owner, ref.id);
            }
        }
        std::map<Id, Anchor> outgoing;
        for (auto& [name, refs] : state.vars) {
            if (refs.empty()) continue;
            if (control->op != Op::Block && !usedLater(name) &&
                std::ranges::none_of(refs, [&](const Ref& ref) { return needed.contains(ref.id); }))
                continue;
            for (auto& ref : refs) {
                auto& resource = resources[ref.id];
                if (ref.id < firstNew || has(result, ref.id) || state.moved.contains(ref.id) ||
                    resource.permission != own || resource.region) continue;
                if (std::ranges::any_of(scopes.back().anchors, [&](const Anchor& a) {
                        return a.ref.id == ref.id;
                    })) continue;
                outgoing.try_emplace(ref.id, Anchor{control, ref, false, true, name,
                                                     existing(ref, refs, firstNew, state)});
            }
        }
        for (auto& [owner, alias] : needed)
            if (!outgoing.contains(owner) && !has(result, owner) && !state.moved.contains(owner) &&
                std::ranges::none_of(scopes.back().anchors, [&](auto& a) { return a.ref.id == owner; }))
                reject(control, alias, "E_LOCAL_ESCAPE: a local borrow outlives its branch owner at " +
                                       resources[owner].loc.str());
        for (auto& [id, owner] : outgoing) {
            published.insert(id);
            scopes.back().anchors.push_back(std::move(owner));
        }
        return published;
    }

    Value branches(const Clauses& cs, const Value& input, State& state, size_t firstNew,
                   const Node& site) {
        auto control = site->op == Op::Case || site->op == Op::If ? site : Node{};
        std::vector<Branch> paths;
        for (auto& c : cs) {
            auto inside = state;
            std::vector<Anchor> anchors;
            for (auto& p : c.patterns) {
                auto refs = matching(input, p);
                bind(p, refs, inside);
                for (auto& ref : refs)
                    if (ref.id >= firstNew && (!control || !retained(state, ref.id)))
                        anchors.push_back({p, ref, false, false, {},
                                           existing(ref, refs, firstNew, state)});
            }
            for (auto& guard : c.guards) {
                auto conditional = inside;
                for (auto& g : guard) eval(g, conditional);
            }
            ExitPlan plan;
            auto value = sequence(c.body, inside, std::move(anchors), &plan, false, &c);
            if (inside.reachable)
                paths.push_back({std::move(inside), std::move(value), std::move(plan)});
            else close(plan, inside, value);
        }
        auto result = join(paths, state, site);
        auto published = publish(control, state, firstNew, result);
        for (auto& path : paths) close(path.plan, path.state, path.result, published);
        return result;
    }

    Value variable(const Node& e, const State& state, const RecordFieldAccess* field = nullptr) const {
        auto it = state.vars.find(e->text);
        if (it == state.vars.end()) return {};
        for (auto& ref : it->second) {
            // A static read of a plain field does not use an owner moved
            // out of a different field. Unknown paths still need the root.
            if (field && state.moved.contains(ref.id) && !ref.path.empty()) {
                auto& first = ref.path.front();
                if (first.tag == field->record && first.arity == field->arity &&
                    first.field != field->slot) continue;
            }
            live(ref, state, e);
        }
        return it->second;
    }

    Value call(const Node& e, State& state, const Value& replacing = {}) {
        auto sig = memorySignature(e);
        if (e->target) sig = e->target->sig;
        if (!e->target && e->op == Op::Call && e->module == "ebi_slice" &&
            (e->text == "checked_sub" || e->text == "checked_sub_mut") &&
            e->args.size() == 3 && e->args[0]->type) {
            auto source = base(e->args[0]->type);
            if (isHandle(source) && !heapCell(source) && !builtin(source, "ebi_mem", "arena")) {
                if (e->text == "checked_sub_mut")
                    source = ty(K::Name, "borrow_mut", {source}, "ebi", e->loc);
                sig = Signature{e->loc, {source, range({}, {}), range({}, {})}, e->type};
            }
        }
        size_t offset = 0;
        if (e->op == Op::Apply) {
            auto& callable = e->args[0];
            eval(callable, state);
            auto t = base(callable->type);
            if (t->kind == K::Fun && !t->args.empty())
                sig = Signature{e->loc, Types(t->args.begin(), t->args.end() - 1), t->args.back()};
            offset = 1;
        }
        auto name = e->target ? e->target->name() : e->module + ":" + e->text;
        auto saved = state.reserved;
        std::vector<Ref> consuming;
        std::vector<std::pair<Id, Permission>> borrowed;
        Inputs inputs;
        OwnerFlow::Call transfer{e->target};
        const bool returnsResource = resourceType(e->type);
        const bool returnsLocal = returnsResource && containsLocalValue(e->type);
        const bool trace = trackOwners && returnsResource;
        if (offset && (returnsLocal || trace)) {
            if (auto ref = genericReference(fn, e->args[0])) transfer.target = ref->target;
        }
        if (returnsLocal) {
            inputs.arguments.resize(e->args.size() - offset);
            inputs.callback = offset != 0;
            if (auto it = locals.fields.find(transfer.target); it != locals.fields.end())
                inputs.fields = &it->second;
        }
        Id parentRegion{};
        const bool regional = e->module == "ebi_mem" && e->args.size() == 2 &&
                              (e->text == "alloc" || e->text == "alloc_uninit");
        Value forwarded;
        auto direct = e->target && e->target->contract ? e->target->contract->directForward
                                                       : std::optional<size_t>{};
        for (size_t i = offset; i < e->args.size(); ++i) {
            auto& arg = e->args[i];
            auto start = resources.size();
            bool element = i == 1 && e->op == Op::Call && !e->target && e->text == "element" &&
                           (e->module.empty() || e->module == "erlang") && e->args.size() == 2 &&
                           e->args[0]->type->kind == K::Integer;
            auto field = element ? lower(e->args[0]->type)->get_ui() : 0;
            bool plain = element && e->recordField && field == e->recordField->slot + 1 &&
                         arg->op == Op::Var && plainField(e->type);
            auto refs = plain ? variable(arg, state, e->recordField.get()) : eval(arg, state);
            if (refs.empty()) continue;
            if (element) {
                if (start < resources.size())
                    reject(arg, refs.front().id, "E_RESOURCE_ESCAPE: bind an owning result before projection");
                return project(refs, field - 1);
            }
            if (!sig || (e->target && e->target->external))
                reject(arg, refs.front().id, "E_RESOURCE_ESCAPE: unchecked call or exception may retain a resource");
            const auto& formal = sig->inputs.at(i - offset);
            reserve(arg, refs, formal, state, name);
            if (returnsLocal) inputs.arguments[i - offset] = refs;
            if (regional && i == 0) {
                if (refs.size() != 1 || !resources[refs.front().id].arena)
                    reject(arg, refs.front().id, "E_REGION_ESCAPE: allocation needs one live Arena");
                parentRegion = refs.front().id;
            }
            if (direct && i == *direct) forwarded = refs;
            for (auto& ref : refs) {
                auto mode = access(formal, ref.path);
                bool moves = mode == own;
                if (moves) {
                    consuming.push_back(ref);
                    if (trace && transfer.target && !direct)
                        transfer.arguments.push_back({i + 1 - offset, {resources[ref.id].identity, ref.path}});
                } else borrowed.emplace_back(ref.id, mode);
                if (ref.id < start || resources[ref.id].permission != own) continue;
                if (retained(state, ref.id)) {
                    if (scopes.empty())
                        reject(arg, ref.id, "E_RESOURCE_ESCAPE: owner binding outside a body");
                    scopes.back().anchors.push_back({arg, ref, false, true, {},
                                                     existing(ref, refs, start, state)});
                } else {
                    if (returnsLocal) inputs.temporary.insert(ref.id);
                    if (containsSlice(e->type))
                        reject(arg, ref.id, "E_SLICE_ESCAPE: a returned view may outlive an unnamed buffer argument");
                    contract.argumentCleanups[arg->valueId].push_back(
                        {resources[ref.id].identity, ref.path, {}, false, moves, {},
                         existing(ref, refs, start, state)});
                    event(Action::Drop, ref.id, arg, moves ? "before-entry exception" : "argument");
                }
            }
        }
        // Reserving earlier arguments does not hand them over if a later
        // argument throws. Only completed calls change the caller's state.
        for (auto& old : replacing)
            if (!old.path.empty() || !has(consuming, old.id))
                reject(e, old.id, "E_RESOURCE_VERSION: direct call must consume the previous owner");
        state.reserved = std::move(saved);
        for (auto& [id, mode] : borrowed) invalidate(id, mode, e->loc, state);
        for (auto& r : consuming) state.moved[r.id] = e->loc;
        if (e->type && e->type->kind == K::Bottom) state.reachable = false;
        if (!forwarded.empty()) {
            for (auto& ref : forwarded) {
                auto next = resources[ref.id];
                next.loc = e->loc;
                ref.id = static_cast<Id>(resources.size());
                resources.push_back(std::move(next));
                event(Action::Acquire, ref.id, e, "same owner via " + name);
            }
            return forwarded;
        }
        if (!parentRegion && regional)
            fail(e->loc, "E_REGION_ESCAPE: allocation needs one live Arena");
        auto result = create(e->type, e, own, name, parentRegion, {}, false,
                             returnsLocal ? &inputs : nullptr);
        for (auto& output : result) {
            auto& resource = resources[output.id];
            if (trace && resource.permission == own && !resource.region) {
                if (transfer.target)
                    transfer.results.push_back({resource.identity, output.path});
                else
                    flow.sources[resource.identity].insert({0, {}, offset ? "callback" : name});
            }
            auto& origins = resource.transferred;
            for (auto& arg : consuming) {
                const auto& input = resources[arg.id];
                origins.insert(input.identity);
                origins.insert(input.transferred.begin(), input.transferred.end());
            }
        }
        if (!transfer.results.empty()) flow.calls.push_back(std::move(transfer));
        return result;
    }

    Value protectedBody(const Node& e, State& state) {
        const auto& xs = e->args;
        auto before = state;
        auto start = resources.size();
        auto result = sequence(xs[0]->args, state);
        if (!e->clauses.empty()) result = branches(e->clauses, result, state, start, e);
        if (!xs[1]->clauses.empty()) {
            auto onError = before;
            onError.moved.insert(state.moved.begin(), state.moved.end());
            onError.invalidated.insert(state.invalidated.begin(), state.invalidated.end());
            for (auto& [id, _] : state.moved)
                if (!before.moved.contains(id)) onError.conditional.insert(id);
            auto caught = branches(xs[1]->clauses, {}, onError, resources.size(), e);
            std::vector<Branch> choices;
            if (state.reachable) choices.push_back({state, result});
            if (onError.reachable) choices.push_back({onError, caught});
            result = join(choices, state, e);
        }
        if (xs.size() == 3) {
            auto after = state;
            auto last = statements(xs[2]->args).back();
            if (last->arenaIntrinsic && last->text == "__close_arena") {
                auto closing = state.vars.find(last->args.front()->text);
                if (closing != state.vars.end()) {
                    for (auto& ref : result) {
                        const auto& r = resources[ref.id];
                        if (has(closing->second, ref.id) || has(closing->second, r.parentRegion))
                            reject(e, ref.id, "E_REGION_ESCAPE: handle outlives its Arena block");
                    }
                }
            }
            for (auto& ref : result) {
                after.reserved[holder(ref.id)] = {own, e->loc};
                if (ref.id >= start && resources[ref.id].permission == own) {
                    contract.pendingCleanups[e->valueId].push_back(
                        {resources[ref.id].identity, ref.path, {}, false, true, {},
                         existing(ref, result, start, state)});
                    event(Action::Drop, ref.id, e, "after exception");
                }
            }
            // Even its last expression is discarded. A new independent
            // owner has to be dropped before delivery of the pending result.
            auto firstAfter = resources.size();
            auto unused = sequence(xs[2]->args, after);
            for (auto& ref : unused)
                if (ref.id >= firstAfter)
                    cleanup({last, ref, true, false, {}, existing(ref, unused, firstAfter, after)},
                            after, {}, false);
            state.moved = std::move(after.moved);
            state.invalidated = std::move(after.invalidated);
        }
        return result;
    }

    // Follow a chain of checked calls only through owning argument
    // positions. A use in an unrelated operand, borrow or ordinary block
    // cannot account for the updated field.
    bool receives(const Node& call, const Node& source, const RecordFieldAccess& field,
                  const State& state, Id old, bool& alias) const {
        if (call->op != Op::Call || !call->target || call->target->external ||
            !call->target->sig || !isHandle(base(call->type)) || containsLocalValue(call->type))
            return false;
        for (size_t i = 0; i < call->args.size(); ++i) {
            if (access(call->target->sig->inputs.at(i), {}) != own) continue;
            const auto& arg = call->args[i];
            if (arg->op == Op::Var && state.vars.contains(arg->text))
                alias |= has(state.vars.at(arg->text), old);
            if (arg->op == Op::Call && arg->recordField && *arg->recordField == field &&
                arg->args[1]->op == Op::Var && arg->args[1]->binding == source->binding)
                return true;
            if (receives(arg, source, field, state, old, alias)) return true;
        }
        return false;
    }

    Value recordVersion(const Node& e, const Value& previous, State& state) {
        auto block = e->args[1];
        auto issue = [&](const RecordFieldAccess& field, const std::string& why) {
            reject(e, previous.front().id, "E_RESOURCE_VERSION: #" + field.record + "." +
                                            field.field + " " + why);
        };
        Path path;
        Node parent;
        while (true) {
            const auto& field = *block->recordField;
            const auto& saved = block->args.front()->args[0];
            const auto& source = block->args.front()->args[1];
            if (source->op != Op::Var || !source->binding ||
                (!parent && source->text != e->versionOf))
                issue(field, "update base must be the previous binding");
            if (parent) {
                auto it = fieldSources.find(source->binding);
                if (it == fieldSources.end() || *it->second->recordField != *parent->recordField ||
                    it->second->args[1]->binding != parent->args.front()->args[1]->binding)
                    issue(field, "intermediate binding must project the previous record path");
            }
            path.push_back({field.slot, field.arity, field.record});
            const auto& tuple = block->args.back();
            if (tuple->op != Op::Tuple || tuple->args.size() != field.arity ||
                block->args.size() != field.arity + 1)
                issue(field, "invalid record reconstruction");
            // Each level saves the base, inherited fields (in declaration
            // order), and finally the explicit result, before rebuilding.
            size_t retained = 1;
            for (size_t i = 1; i < tuple->args.size(); ++i) {
                if (i == field.slot) continue;
                const auto& binding = block->args.at(retained++);
                const auto& value = binding->args[1];
                if (!value->recordField || value->recordField->slot != i ||
                    value->recordField->record != field.record ||
                    value->args[1]->binding != saved->binding ||
                    tuple->args[i]->binding != binding->args[0]->binding)
                    issue(field, "must retain the original sibling fields");
            }
            const auto& returned = block->args.at(retained);
            if (!returned->args[0]->binding ||
                tuple->args[field.slot]->binding != returned->args[0]->binding)
                issue(field, "must be rebuilt from the call result");
            const auto& step = returned->args[1];
            if (step->op == Op::Block && step->recordField) {
                parent = block;
                block = step;
                continue;
            }
            auto old = std::ranges::find(previous, path, &Ref::path);
            if (old == previous.end() || std::ranges::count(previous, path, &Ref::path) != 1)
                issue(field, "must identify one previous resource at the updated path");
            bool alias = false;
            if (!receives(step, source, field, state, old->id, alias))
                issue(field, alias ? "must be passed explicitly instead of an alias"
                                   : "call must consume the previous field directly");

            auto start = resources.size();
            auto result = eval(e->args[1], state);
            auto next = std::ranges::find(result, path, &Ref::path);
            if (!state.moved.contains(old->id) || result.size() != previous.size() ||
                next == result.end() || next->id < start || resources[next->id].permission != own ||
                resources[next->id].region)
                issue(field, "must replace the consumed field with an independent owner");
            for (const auto& ref : previous) {
                if (ref.path == path) continue;
                live(ref, state, e);
                if (!std::ranges::contains(result, ref))
                    issue(field, "must preserve every other owner at its original path");
            }
            return result;
        }
    }

    Value eval(const Node& e, State& state) {
        if (e->erased) return {};
        auto& xs = e->args;
        switch (e->op) {
        case Op::Var: return variable(e, state);
        case Op::Match: {
            Value previous;
            if (!e->versionOf.empty() && state.vars.contains(e->versionOf)) {
                previous = state.vars.at(e->versionOf);
                for (auto& ref : previous) live(ref, state, e);
            }
            auto& rhs = xs[1];
            auto error = "E_RESOURCE_VERSION: a direct call must consume the old owner and return an owner";
            Value refs;
            if (previous.empty()) {
                refs = eval(rhs, state);
                if (!e->versionOf.empty() && !refs.empty()) fail(e->loc, error);
            } else if (rhs->op == Op::Block && rhs->recordField) {
                refs = recordVersion(e, previous, state);
            } else {
                if (rhs->op != Op::Call || !rhs->target ||
                    !isHandle(base(rhs->type)) || containsLocalValue(rhs->type))
                    fail(e->loc, error);
                refs = call(rhs, state, previous);
                if (refs.empty()) fail(e->loc, error);
                for (auto& ref : refs)
                    if (!ref.path.empty() || resources[ref.id].permission != own)
                        reject(e, ref.id, error);
            }
            auto bound = matching(refs, xs[0]);
            if (bound.size() != refs.size())
                reject(e, refs.front().id, "E_RESOURCE_MATCH: badmatch could expose an owner");
            if (!bound.empty() && xs[0]->op == Op::Var && xs[0]->binding &&
                !state.vars.contains(xs[0]->text) && rhs->op == Op::Call && rhs->recordField)
                fieldSources.emplace(xs[0]->binding, rhs);
            bind(xs[0], bound, state);
            return bound;
        }
        case Op::Tuple: {
            Value fields;
            for (unsigned i = 0; i < xs.size(); ++i) {
                auto start = resources.size();
                auto value = eval(xs[i], state);
                for (auto ref : value) {
                    // Before the tuple exists, a later field may throw.
                    // Its predecessors still have their original projections.
                    if (ref.id >= start && resources[ref.id].permission == own) {
                        contract.argumentCleanups[xs[i]->valueId].push_back(
                            {resources[ref.id].identity, ref.path, {}, false, true, {},
                             existing(ref, value, start, state)});
                        event(Action::Drop, ref.id, xs[i], "tuple construction exception");
                    }
                    ref.path.insert(ref.path.begin(), Projection{i, static_cast<unsigned>(xs.size()), tagOf(e)});
                    if (repeated(fields, ref))
                        reject(e, ref.id, "E_DUPLICATE_OWNER: duplicate resource field");
                    fields.push_back(std::move(ref));
                }
            }
            for (auto& ref : fields) live(ref, state, e);
            return fields;
        }
        case Op::Call: case Op::Apply: return call(e, state);
        case Op::Block: {
            auto start = resources.size();
            ExitPlan plan;
            auto result = sequence(xs, state, {}, &plan);
            close(plan, state, result, publish(e, state, start, result));
            return result;
        }
        case Op::Case: {
            auto start = resources.size();
            auto input = eval(xs.front(), state);
            // Binding the scrutinee itself (case B = fresh() of ...) makes
            // the name available in the enclosing body, beyond this case.
            for (auto& ref : input)
                if (ref.id >= start && retained(state, ref.id) && !resources[ref.id].region) {
                    if (scopes.empty())
                        reject(xs.front(), ref.id, "E_RESOURCE_ESCAPE: owner binding outside a body");
                    scopes.back().anchors.push_back({xs.front(), ref, false, true, {},
                                                     existing(ref, input, start, state)});
                }
            return branches(e->clauses, input, state, start, e);
        }
        case Op::If: return branches(e->clauses, {}, state, resources.size(), e);
        case Op::Receive: {
            if (xs.empty()) return branches(e->clauses, {}, state, resources.size(), e);
            eval(xs[0], state);
            auto timeout = state;
            auto other = sequence(xs[1]->args, timeout);
            if (e->clauses.empty()) {
                state = std::move(timeout);
                return other;
            }
            auto value = branches(e->clauses, {}, state, resources.size(), e);
            return join({{state, value}, {timeout, other}}, state, e);
        }
        case Op::Try: return protectedBody(e, state);
        case Op::Comprehension: {
            auto inner = state;
            const auto start = resources.size();
            // The first generator is evaluated once. Subsequent qualifiers
            // and the element expression may execute more than once.
            bool repeated = false;
            for (size_t i = 1; i <= xs.size(); ++i) {
                const auto& part = xs[i == xs.size() ? 0 : i];
                auto generator = part->op == Op::Generate;
                const auto& item = generator ? part->args[1] : part;
                auto first = resources.size();
                auto result = sequence({item}, inner);
                if (!result.empty())
                    reject(item, result.front().id, "E_RESOURCE_ESCAPE: comprehension would hide a resource");
                for (auto& [id, where] : inner.moved) {
                    if (id >= start || state.moved.contains(id)) continue;
                    if (repeated)
                        reject(item, id, "E_RESOURCE_CAPTURE: repeated comprehension may consume an outer owner");
                    state.moved.emplace(id, where);
                    if (i != 1) state.conditional.insert(id);
                }
                state.invalidated.insert(inner.invalidated.begin(), inner.invalidated.end());
                // Fresh bindings made inside one evaluation are destroyed
                // when it finishes. Do not reborrow them on a later path.
                for (Id id = first; id < resources.size(); ++id)
                    if (resources[id].permission == own) inner.moved.emplace(id, item->loc);
                if (generator) {
                    walk(part->args[0], [&](const Node& binding) {
                        if (binding->op == Op::Var) inner.vars.erase(binding->text);
                    });
                    repeated = true;
                }
            }
            return {};
        }
        case Op::Catch: {
            State success = state;
            auto value = sequence({xs.front()}, success);
            if (!value.empty())
                reject(e, value.front().id, "E_RESOURCE_ESCAPE: catch would hide the resource result");
            return join({{state, {}}, {success, {}}}, state, e);
        }
        case Op::Lambda: {
            // Closures need an explicit lifetime contract before they can
            // retain an owner. Callback formals are distinct local bindings.
            for (auto& c : e->clauses) {
                auto inner = state;
                auto t = base(e->type);
                std::vector<Anchor> anchors;
                for (size_t i = 0; i < c.patterns.size(); ++i) {
                    auto& p = c.patterns[i];
                    walk(p, [&](const Node& x) { if (x->op == Op::Var) inner.vars.erase(x->text); });
                    auto args = create(t->args[i], p, read, "lambda argument " + std::to_string(i + 1));
                    bind(p, args, inner);
                    for (auto& r : args) anchors.push_back({p, r});
                }
                for (auto& x : c.body)
                    walk(x, [&](const Node& y) {
                        if (y->op == Op::Var && state.vars.contains(y->text) &&
                            !state.vars.at(y->text).empty() && inner.vars[y->text] == state.vars.at(y->text))
                            reject(y, state.vars.at(y->text).front().id,
                                   "E_RESOURCE_CAPTURE: resource captured without a lifetime contract");
                    });
                auto result = sequence(c.body, inner, std::move(anchors), nullptr, false, &c);
                deliver(result, inner, c.body.back(), t->args.back());
            }
            return {};
        }
        case Op::BinaryOp:
            if (e->text == "andalso" || e->text == "orelse") {
                eval(xs[0], state);
                auto right = state;
                auto result = sequence({xs[1]}, right);
                return join({{state, {}}, {right, result}}, state, e);
            }
            break;
        default: break;
        }

        for (auto& x : xs) {
            auto refs = eval(x, state);
            if (refs.empty()) continue;
            if (e->op == Op::BinaryOp && e->text == "!")
                reject(x, refs.front().id, "E_RESOURCE_SEND: a message cannot carry a resource");
            reject(x, refs.front().id, "E_RESOURCE_ESCAPE: operation cannot preserve resource restrictions");
        }
        return {};
    }

public:
    Ownership(const Function& f, OwnerFlow& owners, const LocalResults& results)
        : fn(f), contract(*owners.contract), flow(owners), locals(results),
          trackOwners(resourceType(f.sig->output)) {}
    void check(bool onlyAliases) {
        for (auto& c : fn.clauses) {
            State state;
            std::vector<Anchor> anchors;
            for (size_t i = 0; i < c.patterns.size(); ++i) {
                auto& p = c.patterns[i];
                auto refs = create(fn.sig->inputs[i], p, read, "argument " + std::to_string(i + 1));
                auto input = matching(refs, p);
                bind(p, input, state);
                for (auto& ref : input) {
                    anchors.push_back({p, ref});
                    const auto& r = resources[ref.id];
                    if (trackOwners && r.permission == own && !r.region)
                        flow.sources[r.identity].insert({i + 1, ref.path, {}});
                }
            }
            for (auto& guard : c.guards) {
                auto branch = state;
                for (auto& g : guard) eval(g, branch);
            }
            auto result = sequence(c.body, state, std::move(anchors), nullptr, onlyAliases, &c);
            if (!state.reachable) continue;
            deliver(result, state, c.body.back(), fn.sig->output);
            for (const auto& ref : result) {
                const auto& r = resources[ref.id];
                if (r.permission == own && !r.region)
                    flow.results.push_back({r.identity, ref.path});
            }
        }
    }
};

// Only variable reads and fresh variable bindings can be erased as direct
// transfers. A repeated variable is a match which can fail, as are patterns.
// Check binding identities independently of the eventual artifact audit.
std::optional<size_t> directInput(const Function& f) {
    if (f.clauses.size() != 1 || containsLocalValue(f.sig->output) || !resourceType(f.sig->output) ||
        f.runtimeKey() != f.key) return {};
    const auto& c = f.clauses.front();
    if (!c.guards.empty()) return {};
    std::map<unsigned, size_t> origins;
    for (size_t i = 0; i < c.patterns.size(); ++i) {
        const auto& p = c.patterns[i];
        if (p->op != Op::Var) return {};
        if (p->text == "_") continue;
        if (!p->binding || !origins.emplace(p->binding, i).second) return {};
    }
    std::optional<size_t> source;
    for (const auto& statement : c.body) {
        bool assign = statement->op == Op::Match;
        const auto& rhs = assign ? statement->args[1] : statement;
        if (rhs->op != Op::Var) return {};
        auto found = origins.find(rhs->binding);
        if (found == origins.end()) return {};
        source = found->second;
        if (assign) {
            const auto& lhs = statement->args[0];
            if (lhs->op != Op::Var || !lhs->binding || !origins.emplace(lhs->binding, *source).second)
                return {};
        }
    }
    return source;
}
} // namespace

void checkOwnership(const Function& f, OwnerFlow& flow, const LocalResults& locals) {
    bool relevant = containsHandle(f.sig->output) || std::ranges::any_of(f.sig->inputs, containsHandle);
    walk(f.clauses, [&](const Node& e) {
        relevant |= e->module == "ebi_mem" || e->module == "ebi_heap" || containsHandle(e->type);
    });
    if (!relevant) return;
    auto input = directInput(f);
    Ownership(f, flow, locals).check(input.has_value());
    if (!input) return;
    auto& contract = *flow.contract;
    auto& c = f.clauses.front();
    std::vector<size_t> drops;
    for (size_t i = 0; i < c.patterns.size(); ++i) {
        auto& p = c.patterns[i];
        if (auto pos = contract.cleanups.find(p->valueId); pos != contract.cleanups.end()) {
            // Destructuring/tag checks need a separate data-flow proof.
            auto& plans = pos->second;
            if (plans.size() != 1 || !plans.front().path.empty() || plans.front().exceptionOnly ||
                plans.front().immediate || !plans.front().forwarded.empty()) return;
            drops.push_back(i);
        }
    }
    if (drops.size() != contract.cleanups.size()) return;
    std::ranges::reverse(drops);
    contract.forwardDrops = std::move(drops);
    contract.directForward = input;
}
} // namespace ebi
