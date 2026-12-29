#include "ebi/arrays.hpp"
#include "ebi/callbacks.hpp"
#include "ebi/contracts.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/heap.hpp"
#include "ebi/records.hpp"
#include "guard_effects.hpp"
#include "owner_origins.hpp"
#include "parameter_names.hpp"
#include "permissions.hpp"
#include "projections.hpp"

#include <algorithm>
#include <ranges>
#include <span>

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

// Binding IDs and source projections are stable across ownership passes.
// A binding can contain multiple captures (including nested closures).
// Distinguish their original acquisitions even at the same callable slot.
struct CaptureSite {
    unsigned lambda;
    std::pair<unsigned, Path> slot;
    unsigned acquisition;
    Path origin;
    auto operator<=>(const CaptureSite&) const = default;
};
using CaptureMoves = std::set<CaptureSite>;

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
    // For a closure field, permission describes the stored value and
    // invocation describes the access needed on each call.
    Permission invocation{};
    Path sourcePath;
    size_t parameter{};
    // Only loans created on a single arm acquire that arm's constraint.
    // Reborrowing the loan preserves the same execution path.
    std::map<unsigned, size_t> arms;
    // An owner can be dead at the join but alive on every edge that
    // produced this loan. This exemption is specific to that holder.
    Id movedElsewhere{};
    const CaptureSite* captureLoan{};
    unsigned acquisition{};
};
struct State {
    std::map<std::string, Value> vars;
    std::map<Id, Loc> moved, invalidated;
    std::set<Id> conditional;
    std::map<Id, std::pair<Permission, Loc>> reserved;
    std::map<Id, std::set<Id>> localBorrows;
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
    return resourceHandle(t) || builtin(t, "ebi_mem", "arena");
}
bool containsHandle(const Ty& t) {
    if (!t) return false;
    return isHandle(t) || std::ranges::any_of(t->args, containsHandle);
}
bool plainField(const Ty& t) {
    return t && !resourceType(t) && !containsSlice(t) && !containsLocalValue(t);
}
// A catch-all pattern may already be narrowed to the unhandled tags.
// Distinguish paths even when more than one tag carries a handle.
bool possiblePath(const Ty& t, const Path& path, size_t depth) {
    if (!t || t->kind == K::Any || t->kind == K::Var || t->kind == K::Meta)
        return true;
    if (modeType(t))
        return possiblePath(t->args[0], path, depth);
    if (t->kind == K::Union)
        return std::ranges::any_of(t->args,
                                   [&](const Ty& alt) { return possiblePath(alt, path, depth); });
    if (depth == path.size() || t->kind != K::Product)
        return containsHandle(t) || contains(t, K::Fun);
    const auto& step = path[depth];
    if (!matchesProjection(t, step))
        return false;
    return possiblePath(t->args[step.field], path, depth + 1);
}
bool fits(const Ref& ref, const Node& p, size_t depth = 0) {
    if (p->op == Op::Match)
        return fits(ref, p->args[0], depth) && fits(ref, p->args[1], depth);
    if (p->op == Op::Var)
        return possiblePath(p->type, ref.path, depth);
    // An opaque handle has no source-level destructuring pattern. For an
    // aggregate, follow every enclosing tuple, not just the outermost tag.
    if (p->op != Op::Tuple || depth == ref.path.size()) return false;
    auto& step = ref.path[depth];
    if (step.field >= p->args.size() || !compatibleShapes(step, tuplePosition(*p, step.field)))
        return false;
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
        if (e->op == Op::Block && (e->args.empty() || !e->args.back()->recordField ||
                                   e->args.back()->op != Op::Call || !e->args.back()->target)) {
            auto inner = statements(e->args);
            result.insert(result.end(), inner.begin(), inner.end());
        } else {
            result.push_back(e);
        }
    }
    return result;
}

std::optional<Path> callablePath(const Ty& t, std::span<const Projection> fields) {
    if (!t)
        return {};
    if (modeType(t))
        return callablePath(t->args[0], fields);
    if (t->kind == K::Union) {
        std::optional<Path> result;
        for (auto& arm : t->args) {
            if (auto path = callablePath(arm, fields)) {
                if (result && *result != *path)
                    return {};
                result = std::move(path);
            }
        }
        return result;
    }
    if (fields.empty()) {
        if (t->kind == K::Fun)
            return Path{};
        return {};
    }
    const auto& step = fields.front();
    if (!matchesProjection(t, step))
        return {};
    auto position = tuplePosition(t, step.field);
    narrowProjection(position, step);
    auto rest = callablePath(t->args[step.field], fields.subspan(1));
    if (rest)
        rest->insert(rest->begin(), std::move(position));
    return rest;
}

class Ownership {
    const Function& fn;
    FunctionContract& contract;
    OwnerFlow& flow;
    const LocalResults& locals;
    const bool trackOwners;
    const CallbackCreations* instantiation;
    CaptureMoves& requiredMoves;
    CaptureMoves loans;
    // One stable identity can pass through multiple ownership bindings.
    // The old binding is dead after a move, even if the callee returns it.
    std::vector<Resource> resources{{}};
    // Only a fresh binding to a static projection can stand for an
    // intermediate record in an update. Bindings distinguish snapshots
    // even when the two tuples happen to contain identical owners.
    std::map<unsigned, Node> fieldSources;
    // Receipts for the checked field continuation, keyed by its version
    // statement. Its payload is bound only after the old owner left.
    std::map<const Expr*, Path> deliveredFields;
    std::vector<std::vector<Anchor>> scopes;
    std::set<unsigned> usedBindings;
    struct Environment {
        const State& outer;
        size_t firstLocal;
        bool escapes;
        std::map<Id, Permission> required;
        std::map<Id, std::set<std::pair<unsigned, Path>>> positions;
    };
    std::vector<Environment*> environments;
    std::map<unsigned, Value> closureValues;

    void requireCapture(Id id, Permission mode) {
        if (environments.empty() || id >= environments.back()->firstLocal)
            return;
        auto& need = environments.back()->required[id];
        need = std::max(need, mode);
    }

    // A use can occur in an enclosing expression (for example the next
    // argument of a call) or in a later statement. Only actual references
    // to the checked join binding count. Walk outer joins before their
    // inputs to propagate uses through nested selections.
    void collectUses() {
        std::vector<const BindingMerge*> joins;
        walk(fn.clauses, [&](const Node& term) {
            if (term->op == Op::Var && term->binding && !term->erased)
                usedBindings.insert(term->binding);
            for (const auto& join : term->merges)
                joins.push_back(&join);
        });
        for (const auto* join : joins)
            if (usedBindings.contains(join->binding))
                for (const auto& [_, input] : join->inputs)
                    usedBindings.insert(input);
    }

    unsigned loan{}, nextJoin{};

    bool separate(Id a, Id b) const {
        auto& other = resources[b].arms;
        for (auto& [join, arm] : resources[a].arms)
            if (auto it = other.find(join); it != other.end() && it->second != arm)
                return true;
        return false;
    }

    [[noreturn]] void reject(const Node& site, Id id, const std::string& reason) const {
        auto& resource = resources.at(id);
        fail(site->loc, reason + " in " + fn.name() + "\n" + resource.loc.str() +
                            ": resource acquired from " + resource.source);
    }

    void event(Action action, Id id, const Node& e, const std::string& source = {}) {
        if (action == Action::Acquire && resources.at(id).identity == id)
            resources[id].acquisition = e->valueId;
        auto borrow = action == Action::Read || action == Action::Write;
        if (borrow || action == Action::Move || action == Action::Return)
            requireCapture(id, borrow ? (action == Action::Read ? read : write) : own);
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

    // A loan returned by a branch can outlive its owner without escaping
    // the whole function. Only a chain of closure captures may acquire
    // ownership this way. Local views and borrowed parameters stay loans.
    bool requireCaptureMove(Id id) {
        if (!resources[id].captureLoan)
            return false;
        for (auto item = id; resources[item].borrowedFrom; item = resources[item].borrowedFrom)
            if (!resources[item].captureLoan)
                return false;
        while (resources[id].borrowedFrom) {
            requiredMoves.insert(*resources[id].captureLoan);
            id = resources[id].borrowedFrom;
        }
        return true;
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
        if (modeType(type)) {
            auto inner = type;
            auto position = stripModes(inner);
            return create(inner, e, position.permission(mode), source, region, std::move(path),
                          local || position.local, inputs);
        }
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
                resources.push_back({e->loc,
                                     region ? write : mode,
                                     source,
                                     region != 0 || arena || local,
                                     arena,
                                     identity,
                                     area,
                                     {},
                                     local,
                                     parent,
                                     {},
                                     path});
                if (parent) {
                    resources.back().arms = resources[parent].arms;
                    resources.back().movedElsewhere = resources[parent].movedElsewhere;
                }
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
                field.push_back(tuplePosition(type, i));
            merge(result, create(type->args[i], e, mode, source, region, std::move(field), local,
                                 inputs));
        }
        return result;
    }

    const Loc* movedAt(Id id, const State& state) const {
        auto previous = state.moved.contains(id) ? id : holder(id);
        auto it = state.moved.find(previous);
        if (it == state.moved.end() ||
            (previous != id && previous == resources[id].movedElsewhere))
            return nullptr;
        return &it->second;
    }

    void live(const Ref& ref, const State& state, const Node& at) const {
        auto owner = holder(ref.id);
        if (auto moved = movedAt(ref.id, state)) {
            auto message = "E_USE_AFTER_MOVE: resource was consumed at " + moved->str();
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

    // Only alternatives of the same argument can be disjoint. Reserve
    // each use against earlier arguments immediately. Within the argument
    // compare only paths that can coexist, for data and captures alike.
    struct Reservation {
        Ref ref;
        Permission mode;
        bool transfer;
    };
    using Reservations = std::vector<Reservation>;

    void reserve(Reservations& pending, State& state, const Node& arg, const Ref& ref,
                 Permission mode, bool transfer, const std::string& target) {
        live(ref, state, arg);
        conflict(ref.id, mode, arg, state);
        bool seen = false;
        for (auto& use : pending) {
            auto prior = use.ref.id;
            if (ref.id == prior) {
                if (transfer != use.transfer)
                    state.conditional.insert(ref.id);
                seen |= transfer == use.transfer && mode == use.mode;
            }
            if ((mode != read || use.mode != read) && holder(ref.id) == holder(prior) &&
                !separate(ref.id, prior) && !exclusive(ref.path, use.ref.path))
                reject(arg, ref.id, "E_BORROW_CONFLICT: overlapping access within argument");
        }
        pending.push_back({ref, mode, transfer});
        if (!seen)
            event(transfer ? Action::Move : mode == write ? Action::Write : Action::Read,
                  ref.id, arg, target);
    }

    static void commitReservations(const Reservations& pending, State& state, const Node& arg) {
        for (const auto& use : pending) {
            auto& entry = state.reserved.try_emplace(use.ref.id, use.mode, arg->loc).first->second;
            entry.first = std::max(entry.first, use.mode);
        }
    }

    Permission reserveData(Reservations& pending, State& state, const Node& arg, const Ref& ref,
                           const Ty& type, const std::string& target) {
        auto access = resourceAccess(type, ref.path);
        auto mode = access.permission;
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
        if (access.conditional)
            state.conditional.insert(ref.id);
        reserve(pending, state, arg, ref, mode, mode == own, target);
        return mode;
    }

    // Record interference now but diagnose it only if the earlier alias
    // really is used again. Its last use ends the loan, without annotations.
    void invalidate(Id id, Permission mode, const Loc& where, State& state) const {
        auto aliases = state.localBorrows.find(holder(id));
        if (aliases == state.localBorrows.end())
            return;
        for (Id alias : aliases->second) {
            if (separate(id, alias))
                continue;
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
        bool delivered = has(result, ref.id) && !exit.conditional.contains(ref.id);
        std::vector<Path> forwarded;
        const auto origin = resources[ref.id].identity;
        for (auto& value : result) {
            const auto& candidate = resources[value.id];
            // A local pair {Reader, Owner} can carry the loan alongside
            // its owner. Uses outside the arm still need a live holder.
            if (!published && candidate.borrowedFrom && holder(value.id) == ref.id &&
                !(delivered && candidate.captureLoan) && !requireCaptureMove(value.id))
                reject(expr, value.id, "E_LOCAL_ESCAPE: borrowed owner is destroyed at scope exit");
            if ((!binding.empty() || candidate.identity == origin || candidate.transferred.contains(origin)) &&
                std::ranges::find(forwarded, value.path) == forwarded.end())
                forwarded.push_back(value.path);
        }
        // A plain pass-through returns the existing object directly. No
        // destructor record, boxing, move call or ownership flag is generated.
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
            if (repeated(seen, ref) && (r.invocation == Permission::Value || r.permission != read))
                reject(site, ref.id, "E_DUPLICATE_OWNER: the same resource occurs in multiple fields");
            seen.push_back(ref);
            if (r.invocation != Permission::Value) {
                if (!callablePath(resultType, ref.path))
                    reject(site, ref.id, "E_RESOURCE_CAPTURE: cannot hide a closure environment");
                if (r.borrowedFrom && !environments.empty() &&
                    holder(ref.id) < environments.back()->firstLocal) {
                    // A local factory can return a loan from its enclosing
                    // scope. The resulting closure must keep the same loan.
                    event(r.permission == read ? Action::Read : Action::Write, ref.id, site,
                          "returned closure borrow");
                    continue;
                }
                if (r.permission != own || r.borrowedFrom)
                    reject(site, ref.id, "E_RESOURCE_CAPTURE: captured borrow outlives its source");
                event(Action::Return, ref.id, site, r.source);
                if (environments.empty())
                    contract.closureResults.insert(
                        {ref.path, r.invocation, r.source, r.parameter, r.sourcePath});
                continue;
            }
            auto resultAccess = resourceAccess(resultType, ref.path);
            if (resultAccess.local && (r.local || (!r.region && r.permission != own))) {
                if (r.parentRegion)
                    reject(site, ref.id, "E_REGION_ESCAPE: borrowed result outlives its Arena");
                if (r.borrowedFrom && resources[holder(ref.id)].permission == own)
                    reject(site, ref.id, "E_LOCAL_ESCAPE: a local result would outlive its owner");
                if (resultAccess.permission > r.permission)
                    reject(site, ref.id, "E_PERMISSION: cannot upgrade a local buffer result");
                event(Action::Return, ref.id, site, r.source);
                // The local result summary retains the precise input field.
                continue;
            }
            if (r.region) reject(site, ref.id, "E_REGION_ESCAPE: a regional handle cannot be returned");
            if (resultAccess.local)
                reject(site, ref.id, "E_PERMISSION: a local result cannot hide an independent owner");
            if (r.permission != own)
                reject(site, ref.id, "E_PERMISSION: cannot return a borrowed resource as an owner");
            if (resultAccess.permission == Permission::Value)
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
        scopes.push_back(std::move(anchors));
        Value result;
        for (size_t i = 0; i < body.size(); ++i) {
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
                    scopes.back().push_back(std::move(held));
                }
            }
        }
        ExitPlan plan{std::move(scopes.back())};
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

    void joinBorrows(const std::vector<Branch>& branches, State& state,
                     const std::map<Id, Id>& replacements) {
        if (branches.size() < 2)
            return;
        std::map<Id, size_t> arm;
        for (size_t i = 0; i < branches.size(); ++i)
            for (auto& [_, aliases] : branches[i].state.localBorrows)
                for (Id alias : aliases)
                    if (!arm.try_emplace(alias, i).second)
                        arm[alias] = branches.size();
        // Two closures can reserve the same cell exclusively if they
        // could never coexist. A loan entering the selection is shared by
        // all arms and still conflicts with every overlapping access.
        auto join = ++nextJoin;
        state.localBorrows.clear();
        for (auto [alias, branch] : arm) {
            auto owner = holder(alias);
            auto& borrowed = resources[alias];
            if (branch != branches.size()) {
                borrowed.arms.emplace(join, branch);
                if (state.moved.contains(owner) && !branches[branch].state.moved.contains(owner)) {
                    // If the same arm also hands its owner out at another
                    // position, future uses must follow that new holder.
                    if (auto it = replacements.find(owner); it != replacements.end())
                        borrowed.borrowedFrom = owner = it->second;
                    else
                        borrowed.movedElsewhere = owner;
                }
            }
            state.localBorrows[owner].insert(alias);
        }
    }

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
                            auto& value = resources[other.id];
                            auto& old = resources[previous];
                            return !state.moved.contains(other.id) && other.path == ref.path &&
                                   value.identity == old.identity &&
                                   value.permission == old.permission &&
                                   value.invocation == old.invocation &&
                                   value.borrowedFrom == old.borrowedFrom;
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
        joinBorrows(branches, state, replacements);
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
        std::set<std::string> live;
        for (const auto& join : control->merges)
            if (usedBindings.contains(join.binding))
                live.insert(join.name);
        auto leaves = [&](const std::string& name) {
            return control->op == Op::Block || live.contains(name);
        };
        // An exported local borrow also keeps its named owner in scope.
        // An owner held only in an individual branch cannot be referenced
        // after the join and must not leave a dangling borrow there.
        std::map<Id, Id> needed;
        for (auto& [name, refs] : state.vars) {
            if (refs.empty() || !leaves(name)) continue;
            for (auto& ref : refs) {
                auto owner = holder(ref.id);
                if (owner != ref.id && owner >= firstNew && resources[owner].permission == own)
                    needed.emplace(owner, ref.id);
            }
        }
        std::map<Id, Anchor> outgoing;
        for (auto& [name, refs] : state.vars) {
            if (refs.empty()) continue;
            if (!leaves(name) &&
                std::ranges::none_of(refs, [&](const Ref& ref) { return needed.contains(ref.id); }))
                continue;
            for (auto& ref : refs) {
                auto& resource = resources[ref.id];
                if (ref.id < firstNew || has(result, ref.id) || state.moved.contains(ref.id) ||
                    resource.permission != own || resource.region) continue;
                if (std::ranges::any_of(scopes.back(), [&](const Anchor& a) {
                        return a.ref.id == ref.id;
                    })) continue;
                outgoing.try_emplace(ref.id, Anchor{control, ref, false, true, name,
                                                     existing(ref, refs, firstNew, state)});
            }
        }
        for (auto& [owner, alias] : needed)
            if (!outgoing.contains(owner) && !has(result, owner) && !state.moved.contains(owner) &&
                std::ranges::none_of(scopes.back(),
                                     [&](auto& a) { return a.ref.id == owner; }) &&
                !requireCaptureMove(alias))
                reject(control, alias, "E_LOCAL_ESCAPE: a local borrow outlives its branch owner at " +
                                       resources[owner].loc.str());
        for (auto& [id, owner] : outgoing) {
            published.insert(id);
            scopes.back().push_back(std::move(owner));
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

    Value variable(const Node& e, const State& state) {
        auto it = state.vars.find(e->text);
        if (it == state.vars.end())
            return {};
        Value result;
        for (auto ref : it->second) {
            if (!refinePath(e->type, ref.path))
                continue;
            result.push_back(ref);
            live(ref, state, e);
            // The use is in the body, not at closure creation. Even a
            // pattern or discarded alias needs its operand to remain live.
            requireCapture(ref.id, read);
            for (auto* environment : environments) {
                if (ref.id >= environment->firstLocal)
                    continue;
                auto& names = environment->outer.vars;
                auto outer = names.find(e->text);
                if (outer != names.end() && has(outer->second, ref.id))
                    environment->positions[ref.id].emplace(e->binding, ref.path);
            }
        }
        return result;
    }

    // Only source record projections have a checked literal index at
    // every step and can be viewed as a single path. Passing an enclosing
    // record, projecting another owner or using element/2 still needs the
    // entire operand to be live. A computed base must be evaluated normally.
    bool plainProjection(const Node& source, const State& state) const {
        if (!source->recordField || !plainField(source->type))
            return false;
        auto e = source;
        Path path;
        while (e->op == Op::Call && e->recordField && !e->target && e->module == "erlang" &&
               e->text == "element" && e->args.size() == 2 && e->args[0]->op == Op::Int &&
               e->args[0]->text == std::to_string(e->recordField->slot + 1)) {
            const auto& field = *e->recordField;
            path.push_back({field.slot, field.arity, {field.record}});
            e = e->args[1];
        }
        if (path.empty() || e->op != Op::Var)
            return false;
        std::ranges::reverse(path);
        // Function types can hide owned or borrowed captures. Prove
        // separation from every actual holder before skipping the root.
        auto root = state.vars.find(e->text);
        if (root == state.vars.end())
            return false;
        bool disjoint = std::ranges::all_of(root->second, [&](const Ref& ref) {
            auto [field, held] = std::ranges::mismatch(path, ref.path);
            return field != path.end() && held != ref.path.end() && field->tags.size() == 1 &&
                   held->tags == field->tags && held->arity == field->arity &&
                   held->field != field->field;
        });
        if (!disjoint)
            return false;
        // A receiver may know only the function type, while the caller
        // supplies the environment. Require a plain field only when the
        // projection relies on skipping an unavailable root or its loan.
        if (contains(source->type, K::Fun) &&
            std::ranges::any_of(root->second, [&](const Ref& ref) {
                return movedAt(ref.id, state) || state.invalidated.contains(ref.id) ||
                       (!environments.empty() && ref.id < environments.back()->firstLocal);
            }))
            contract.plainProjections.emplace(source->valueId, source->loc);
        return true;
    }

    void conflict(Id id, Permission mode, const Node& at, const State& state) const {
        for (auto& [alias, prior] : state.reserved)
            if ((mode != read || prior.first != read) && holder(alias) == holder(id) &&
                !separate(id, alias))
                reject(at, id,
                       "E_BORROW_CONFLICT: overlapping access, reserved at " + prior.second.str());
    }

    Value closure(const Node& e, State& state) {
        // Check every body in its own state. Only the inferred acquisition
        // below takes place now. The body can still be skipped entirely.
        const bool returned = !environments.empty() && contract.callbacks &&
                              contract.callbacks->returnedByLambda.contains(e->valueId);
        const bool escapes =
            (contract.callbacks && contract.callbacks->escapingLambdas.contains(e->valueId)) ||
            (returned && environments.back()->escapes);
        Environment frame{state, resources.size(), escapes};
        environments.push_back(&frame);
        auto type = base(e->type);
        for (auto& row : e->clauses) {
            auto inner = state;
            inner.reserved.clear();
            std::vector<Anchor> anchors;
            for (const auto& name : parameterNames(row.patterns))
                inner.vars.erase(name);
            for (size_t i = 0; i < row.patterns.size(); ++i) {
                auto& p = row.patterns[i];
                auto args =
                    create(type->args.at(i), p, read, "lambda argument " + std::to_string(i + 1));
                auto input = matching(args, p);
                bind(p, input, inner);
                for (auto& r : input)
                    anchors.push_back({p, r});
            }
            for (auto& guard : row.guards) {
                auto condition = inner;
                for (auto& g : guard)
                    eval(g, condition);
            }
            auto result = sequence(row.body, inner, std::move(anchors), nullptr, false, &row);
            if (inner.reachable)
                deliver(result, inner, row.body.back(), type->args.back());
        }
        environments.pop_back();
        if (!frame.required.empty() && contract.callbacks &&
            contract.callbacks->uncheckedLambdas.contains(e->valueId))
            reject(e, frame.required.begin()->first,
                   "E_RESOURCE_CAPTURE: resource captured by an unchecked callback");
        Value result;
        for (auto& [id, invocation] : frame.required) {
            live({id}, state, e);
            auto& slots = frame.positions[id];
            if (slots.empty())
                reject(e, id, "E_RESOURCE_CAPTURE: cannot establish the captured binding");
            const bool local = returned && holder(id) >= environments.back()->firstLocal;
            auto capture = resources[id];
            const auto& origin = resources[capture.identity];
            CaptureSite site{e->valueId, *slots.begin(), origin.acquisition, origin.sourcePath};
            auto storage = escapes || local || requiredMoves.contains(site) ? own : invocation;
            if (storage > capture.permission || (storage == own && capture.region))
                reject(e, id,
                       "E_RESOURCE_CAPTURE: a returned closure requires ownership of its capture");
            conflict(id, storage, e, state);
            for (auto& [binding, path] : slots)
                contract.captures[e->valueId].push_back(
                    {binding, path, storage, invocation, capture.identity});
            event(storage == own     ? Action::Move
                  : storage == write ? Action::Write
                                     : Action::Read,
                  id, e, "capture for " + std::string(permissionName(invocation)));
            invalidate(id, storage, e->loc, state);
            auto next = static_cast<Id>(resources.size());
            if (storage == own) {
                state.moved[id] = e->loc;
                capture.captureLoan = nullptr;
            } else {
                state.localBorrows[holder(id)].insert(next);
                capture.borrowedFrom = id;
                capture.captureLoan = &*loans.insert(std::move(site)).first;
            }
            capture.loc = e->loc;
            capture.permission = storage;
            capture.invocation = invocation;
            resources.push_back(std::move(capture));
            event(Action::Acquire, next, e, "closure " + std::string(permissionName(storage)));
            result.push_back({next});
        }
        if (!result.empty())
            closureValues[e->valueId] = result;
        return result;
    }

    struct Reception {
        std::vector<Ref> consuming;
        std::vector<std::pair<Id, Permission>> borrowed;
        Value result;
    };

    bool receive(const Node& e, const Node& arg, const Ref& ref, State& state, Reception& action,
                 Reservations& pending, const Function* target = nullptr, size_t index = 0, Ty formal = {}) {
        auto r = resources[ref.id];
        auto invocation = r.invocation;
        unsigned calls = 1;
        std::set<Path> results;
        std::set<CallbackAccess> requirements;
        if (formal) {
            CallbackSlot slot{index, ref.path};
            auto* summary = target && !target->external ? target->callbacks.get() : nullptr;
            auto actual = contract.callbacks ? contract.callbacks->use(e->valueId, slot, summary)
                                             : std::nullopt;
            if (!actual)
                reject(arg, ref.id, "E_RESOURCE_CAPTURE: unverified receiver may retain a closure");
            calls = actual->calls;
            requirements = std::move(actual->access);
            for (auto& path : actual->retained) {
                auto dest = callablePath(e->type, path.fields);
                if (!dest)
                    reject(arg, ref.id, "E_RESOURCE_CAPTURE: result hides a captured resource");
                results.insert(*dest);
            }
            if (calls && invocation == own && (calls > 1 || !results.empty()))
                reject(arg, ref.id, "E_ONCE: callback may consume its capture more than once");
            if (r.permission != read &&
                (results.size() > 1 || requirements.contains(CallbackAccess::Copy)))
                reject(arg, ref.id, "E_COPY: cannot duplicate an owning or exclusive closure");
        }
        // A write-only invocation can borrow even a closure which owns
        // storage. Retention can transfer it without invoking it at all.
        auto access = calls ? invocation : read;
        if (requirements.contains(CallbackAccess::Exclusive))
            access = std::max(access, write);
        bool transfer = access == own ||
                        (r.permission != read &&
                         (!results.empty() || requirements.contains(CallbackAccess::Transfer)));
        if ((access > read && requirements.contains(CallbackAccess::ReadOnly)) ||
            (access == own && requirements.contains(CallbackAccess::Borrowed)))
            reject(arg, ref.id,
                   "E_PERMISSION: receiver cannot invoke this closure through a borrow");
        receiverModes(formal, ref.path, [&](Permission fixed) {
            if ((transfer && fixed != own) || access > fixed)
                reject(arg, ref.id,
                       "E_PERMISSION: receiver cannot use this closure through a borrow");
            if (fixed == own && r.permission != read)
                transfer = true;
            if (fixed == write)
                access = write;
        });
        reserve(pending, state, arg, ref, transfer ? r.permission : access, transfer,
                formal ? target ? "callback to " + target->name() : "callback argument"
                       : "invoke closure");
        if (transfer)
            action.consuming.push_back(ref);
        else
            action.borrowed.emplace_back(ref.id, access);
        for (auto& path : results) {
            auto fresh = ref.id;
            if (transfer) {
                fresh = static_cast<Id>(resources.size());
                r.loc = e->loc;
                resources.push_back(r);
                if (r.borrowedFrom)
                    state.localBorrows[holder(fresh)].insert(fresh);
                event(Action::Acquire, fresh, e, "returned closure");
            }
            action.result.push_back({fresh, path});
        }
        return transfer;
    }

    // Reify the capture obligations of a freshly produced callable on each
    // application. A second factory call may return a different owner. The
    // original closure's captures, if any, are checked by receive().
    void createdClosures(const Node& e, Value& result, State& state) {
        if (!contract.callbacks || !contains(e->type, K::Fun))
            return;
        const auto& created = instantiation && instantiation->contains(e->valueId)
                                  ? *instantiation
                                  : contract.callbacks->created;
        auto found = created.find(e->valueId);
        if (found == created.end())
            return;
        for (const auto& item : found->second) {
            auto acquire = [&](Resource capture) {
                auto path = callablePath(e->type, item.fields);
                if (!path)
                    fail(e->loc, "E_RESOURCE_CAPTURE: result hides a produced closure");
                auto id = static_cast<Id>(resources.size());
                capture.loc = e->loc;
                if (capture.borrowedFrom) {
                    capture.arms = resources[capture.borrowedFrom].arms;
                    state.localBorrows[holder(capture.borrowedFrom)].insert(id);
                } else {
                    capture.identity = id;
                }
                resources.push_back(std::move(capture));
                event(Action::Acquire, id, e, "closure from callback");
                result.push_back({id, *path});
            };
            if (item.owner == &fn) {
                if (auto it = closureValues.find(item.lambda); it != closureValues.end())
                    for (auto& ref : it->second)
                        acquire(resources[ref.id]);
                continue;
            }
            const auto& producer = item.owner->contract;
            if (!producer)
                continue;
            auto captures = producer->captures.find(item.lambda);
            if (captures == producer->captures.end())
                continue;
            std::set<Id> seen;
            for (auto& field : captures->second) {
                if (!seen.insert(field.resource).second)
                    continue;
                // During replay the caller has already checked each loan.
                // The generic body sees a copyable shared reference or a
                // non-copyable token for an owner or exclusive reference.
                if (instantiation && field.storage == read)
                    continue;
                if (!instantiation && field.storage != own)
                    fail(e->loc, "E_RESOURCE_CAPTURE: missing source of a produced closure borrow");
                Resource capture{e->loc, own, item.owner->name()};
                capture.invocation = field.invocation;
                acquire(std::move(capture));
            }
        }
    }

    Value call(const Node& e, State& state, const Value& replacing = {}) {
        if (plainProjection(e, state))
            return {};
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
        auto saved = state.reserved;
        Reception action;
        // An unnamed argument remains the caller's responsibility until
        // entry. A loan ends on return, including a skipped callback.
        auto argument = [&](const Node& arg, const Value& refs, const Ref& ref, size_t start,
                            bool moves) {
            if (ref.id < start || resources[ref.id].permission != own)
                return;
            auto earlier = existing(ref, refs, start, state);
            if (retained(state, ref.id)) {
                if (scopes.empty())
                    reject(arg, ref.id, "E_RESOURCE_ESCAPE: owner binding outside a body");
                scopes.back().push_back({arg, ref, false, true, {}, std::move(earlier)});
                return;
            }
            contract.argumentCleanups[arg->valueId].push_back(
                {resources[ref.id].identity, ref.path, {}, false, moves, {}, std::move(earlier)});
            event(Action::Drop, ref.id, arg, moves ? "before-entry exception" : "argument");
        };
        const Function* receiver = e->target;
        if (e->op == Op::Apply) {
            auto& callable = e->args[0];
            auto start = resources.size();
            auto captures = eval(callable, state);
            Reservations pending;
            for (auto& ref : captures) {
                auto moves = receive(e, callable, ref, state, action, pending);
                argument(callable, captures, ref, start, moves);
            }
            commitReservations(pending, state, callable);
            if (auto named = genericReference(fn, callable))
                receiver = named->target;
            auto t = base(callable->type);
            if (t->kind == K::Fun && !t->args.empty())
                sig = Signature{e->loc, Types(t->args.begin(), t->args.end() - 1), t->args.back()};
            offset = 1;
        }
        auto name = e->target ? e->target->name() : e->module + ":" + e->text;
        auto& consuming = action.consuming;
        auto& borrowed = action.borrowed;
        const bool returnsClosure =
            receiver && receiver->contract && !receiver->contract->closureResults.empty();
        std::vector<Value> supplied(returnsClosure ? e->args.size() - offset : 0);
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
            auto refs = eval(arg, state);
            if (refs.empty()) continue;
            if (element) {
                if (start < resources.size())
                    reject(arg, refs.front().id, "E_RESOURCE_ESCAPE: bind an owning result before projection");
                return project(refs, field - 1);
            }
            if (!sig || (e->target && e->target->external)) {
                for (auto& ref : refs)
                    if (resources[ref.id].invocation != Permission::Value)
                        reject(arg, ref.id,
                               "E_RESOURCE_CAPTURE: resource captured by an unchecked callback");
                reject(arg, refs.front().id, "E_RESOURCE_ESCAPE: unchecked call or exception may retain a resource");
            }
            const auto& formal = sig->inputs.at(i - offset);
            if (returnsClosure)
                supplied[i - offset] = refs;
            Reservations pending;
            for (auto& ref : refs) {
                if (resources[ref.id].invocation == Permission::Value)
                    continue;
                for (auto& position : argumentPositions(formal, ref.path)) {
                    Ref item{ref.id, std::move(position)};
                    auto moves = receive(e, arg, item, state, action, pending, receiver, i - offset, formal);
                    argument(arg, refs, item, start, moves);
                }
            }
            std::erase_if(refs, [&](const Ref& ref) {
                return resources[ref.id].invocation != Permission::Value;
            });
            if (returnsLocal) inputs.arguments[i - offset] = refs;
            if (regional && i == 0) {
                if (refs.size() != 1 || !resources[refs.front().id].arena)
                    reject(arg, refs.front().id, "E_REGION_ESCAPE: allocation needs one live Arena");
                parentRegion = refs.front().id;
            }
            if (direct && i == *direct) forwarded = refs;
            for (auto& ref : refs) {
                auto mode = reserveData(pending, state, arg, ref, formal, name);
                bool moves = mode == own;
                if (moves) {
                    consuming.push_back(ref);
                    if (trace && transfer.target && !direct)
                        transfer.arguments.push_back({i + 1 - offset, {resources[ref.id].identity, ref.path}});
                } else borrowed.emplace_back(ref.id, mode);
                argument(arg, refs, ref, start, moves);
                if (ref.id >= start && resources[ref.id].permission == own &&
                    !retained(state, ref.id)) {
                    if (returnsLocal) inputs.temporary.insert(ref.id);
                    if (containsSlice(e->type))
                        reject(arg, ref.id, "E_SLICE_ESCAPE: a returned view may outlive an unnamed buffer argument");
                }
            }
            commitReservations(pending, state, arg);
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
        auto source = e->target && e->target->instanceOf ? e->target->instanceOf->name() : name;
        auto result = create(e->type, e, own, source, parentRegion, {}, false,
                             returnsLocal ? &inputs : nullptr);
        for (auto& output : result) {
            auto& resource = resources[output.id];
            if (resource.borrowedFrom)
                state.localBorrows[holder(output.id)].insert(output.id);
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
        merge(result, action.result);
        if (!returnsClosure)
            createdClosures(e, result, state);
        if (returnsClosure) {
            for (auto& output : receiver->contract->closureResults) {
                auto acquire = [&](Resource capture) {
                    auto id = static_cast<Id>(resources.size());
                    capture.loc = e->loc;
                    capture.invocation = output.invocation;
                    resources.push_back(std::move(capture));
                    result.push_back({id, output.path});
                    event(Action::Acquire, id, e, "closure from " + receiver->name());
                };
                if (output.parameter) {
                    for (auto& ref : supplied.at(output.parameter - 1))
                        if (ref.path == output.sourcePath)
                            acquire(resources[ref.id]);
                } else {
                    auto id = static_cast<Id>(resources.size());
                    acquire({e->loc,
                             own,
                             output.source,
                             false,
                             false,
                             id,
                             0,
                             {},
                             false,
                             {},
                             output.invocation,
                             output.sourcePath});
                }
            }
        }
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
                  const State& state, Id old, bool& alias, bool wrapped = false) const {
        if (call->op != Op::Call || !call->target || call->target->external || !call->target->sig ||
            (!wrapped && !isHandle(base(call->type))) || containsLocalValue(call->type))
            return false;
        for (size_t i = 0; i < call->args.size(); ++i) {
            if (resourceAccess(call->target->sig->inputs.at(i), {}).permission != own)
                continue;
            const auto& arg = call->args[i];
            if (arg->op == Op::Var && state.vars.contains(arg->text))
                alias |= has(state.vars.at(arg->text), old);
            if (arg->op == Op::Call && arg->recordField && *arg->recordField == field &&
                arg->args[1]->op == Op::Var && arg->args[1]->binding == source->binding)
                return true;
            if (receives(arg, source, field, state, old, alias))
                return true;
        }
        return false;
    }

    // The prefix saves the base and inherited projections before E. Check
    // the old field here, while it is live. The version statement inside
    // the continuation checks the delivered replacement and saved siblings.
    void checkFieldBind(const Node& block, const State& state) {
        if (block->args.size() < 2)
            return;
        auto& bind = block->args.back();
        if (bind->op != Op::Call || !bind->recordField || bind->args.size() != 2 ||
            !bind->args[1]->continuation)
            return;
        auto& field = *bind->recordField;
        auto& row = bind->args[1]->clauses.front();
        auto& version = row.body.front();
        auto names = state.vars.find(version->versionOf);
        if (names == state.vars.end() || names->second.empty())
            return;
        auto& base = block->args.front()->args[1];
        Path path{{field.slot, field.arity, {field.record}}};
        auto old = std::ranges::find(names->second, path, &Ref::path);
        if (old == names->second.end())
            return;
        bool alias = false;
        if (base->op != Op::Var || base->text != version->versionOf ||
            !receives(bind->args[0], base, field, state, old->id, alias, true))
            reject(bind, old->id,
                   "E_RESOURCE_VERSION: #" + field.record + "." + field.field +
                       " must transfer the previous field directly");
        auto& tuple = version->args[1];
        if (tuple->op != Op::Tuple || tuple->args.size() != field.arity ||
            tuple->args[field.slot]->binding != row.patterns.front()->binding)
            reject(version, old->id, "E_RESOURCE_VERSION: field must use the delivered payload");
        deliveredFields.emplace(version.get(), std::move(path));
    }

    // A join can contribute several possible holders to one field. A
    // checked call may return one new holder for all of them, or preserve
    // the alternatives. Check each source and destination independently.
    void checkReplacement(const Node& e, const Path& path, const Value& previous,
                          const Value& result, const State& state,
                          std::optional<size_t> firstNew = {}) const {
        for (auto& old : previous) {
            if (old.path == path) {
                if (!state.moved.contains(old.id))
                    reject(e, old.id,
                           "E_RESOURCE_VERSION: field step did not transfer the old owner");
            } else {
                live(old, state, e);
                if (!std::ranges::contains(result, old))
                    reject(e, old.id, "E_RESOURCE_VERSION: must preserve the other fields");
            }
        }
        bool replaced = false;
        for (auto& next : result) {
            if (next.path != path) {
                if (!std::ranges::contains(previous, next))
                    reject(e, next.id, "E_RESOURCE_VERSION: unexpected sibling owner");
                continue;
            }
            replaced = true;
            live(next, state, e);
            const auto& r = resources[next.id];
            if (has(previous, next.id) ||
                (firstNew && (next.id < *firstNew || r.permission != own || r.region)))
                reject(e, next.id, "E_RESOURCE_VERSION: invalid replacement owner");
        }
        if (!replaced)
            reject(e, previous.front().id, "E_RESOURCE_VERSION: missing delivered field");
    }

    Value recordVersion(const Node& e, const Value& previous, State& state) {
        auto block = e->args[1];
        auto issue = [&](const RecordFieldAccess& field, const std::string& why) {
            reject(e, previous.front().id,
                   "E_RESOURCE_VERSION: #" + field.record + "." + field.field + " " + why);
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
            path.push_back({field.slot, field.arity, {field.record}});
            const auto& tuple = block->args.back();
            if (tuple->op != Op::Tuple || tuple->args.size() != field.arity ||
                block->args.size() != field.arity + 1)
                issue(field, "invalid record reconstruction");
            // Each level saves the base, inherited fields (in declaration
            // order), and finally the explicit result, before rebuilding.
            size_t retained = 1;
            for (size_t i = 1; i < tuple->args.size(); ++i) {
                if (i == field.slot)
                    continue;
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
            if (old == previous.end())
                issue(field, "must identify a previous resource at the updated path");
            bool alias = false;
            if (!receives(step, source, field, state, old->id, alias))
                issue(field, alias ? "must be passed explicitly instead of an alias"
                                   : "call must consume the previous field directly");

            auto start = resources.size();
            auto result = eval(e->args[1], state);
            checkReplacement(e, path, previous, result, state, start);
            return result;
        }
    }

    Value eval(const Node& e, State& state) {
        if (e->erased) return {};
        auto& xs = e->args;
        switch (e->op) {
        case Op::Var:
            return variable(e, state);
        case Op::Match: {
            Value previous;
            if (!e->versionOf.empty() && state.vars.contains(e->versionOf)) {
                previous = state.vars.at(e->versionOf);
                if (!deliveredFields.contains(e.get()))
                    for (auto& ref : previous)
                        live(ref, state, e);
            }
            auto& rhs = xs[1];
            auto error = "E_RESOURCE_VERSION: a direct call must consume the old owner and return an owner";
            Value refs;
            if (previous.empty()) {
                refs = eval(rhs, state);
                if (!e->versionOf.empty() && !refs.empty())
                    fail(e->loc, error);
            } else if (auto it = deliveredFields.find(e.get()); it != deliveredFields.end()) {
                refs = eval(rhs, state);
                checkReplacement(e, it->second, previous, refs, state);
            } else if (rhs->op == Op::Block && rhs->recordField) {
                refs = recordVersion(e, previous, state);
            } else {
                if (rhs->op != Op::Call || !rhs->target || !isHandle(base(rhs->type)) ||
                    containsLocalValue(rhs->type))
                    fail(e->loc, error);
                refs = call(rhs, state, previous);
                if (refs.empty())
                    fail(e->loc, error);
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
                    ref.path.insert(ref.path.begin(), tuplePosition(*e, i));
                    if (repeated(fields, ref) &&
                        (resources[ref.id].invocation == Permission::Value ||
                         resources[ref.id].permission != read))
                        reject(e, ref.id, "E_DUPLICATE_OWNER: duplicate resource field");
                    fields.push_back(std::move(ref));
                }
            }
            for (auto& ref : fields) live(ref, state, e);
            return fields;
        }
        case Op::Call: case Op::Apply: return call(e, state);
        case Op::Block: {
            checkFieldBind(e, state);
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
                    scopes.back().push_back({xs.front(), ref, false, true, {},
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
        case Op::Lambda:
            return closure(e, state);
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
    Ownership(const Function& f, OwnerFlow& owners, const LocalResults& results,
              const CallbackCreations* context, CaptureMoves& moves)
        : fn(f), contract(*owners.contract), flow(owners), locals(results),
          trackOwners(resourceType(f.sig->output)), instantiation(context), requiredMoves(moves) {}
    void check(bool onlyAliases) {
        collectUses();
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
                    resources[ref.id].parameter = i + 1;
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
                if (r.permission == own && !r.region && r.invocation == Permission::Value)
                    flow.results.push_back({r.identity, ref.path});
            }
        }
    }
};

// The normal pass also discovers which local captures cannot remain
// loans. Replay only when an additional capture needs ownership. A move
// takes effect at construction, so later aliases, errors and cleanup must
// all be checked again. Never publish events from a provisional pass.
void checkWithCaptures(const Function& fn, OwnerFlow& flow, const LocalResults& locals,
                       bool onlyAliases, const CallbackCreations* context = nullptr) {
    CaptureMoves moves;
    auto initial = *flow.contract;
    for (;;) {
        auto before = moves.size();
        Ownership(fn, flow, locals, context, moves).check(onlyAliases);
        if (moves.size() == before)
            return;
        *flow.contract = initial;
        flow = OwnerFlow{flow.contract};
    }
}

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

ResourceAccess resourceAccess(const Ty& type, std::span<const Projection> path) {
    ResourceAccess result;
    visitPosition(type, path, [&](const Ty& field, PositionMode mode) {
        if (!isHandle(field))
            return;
        if (result.permission != Permission::Value && result.local != mode.local)
            fail(type->loc, "E_PERMISSION: resource path has incompatible lifetimes");
        result.local = mode.local;
        auto required = mode.permission(Permission::Read);
        if (result.permission != Permission::Value &&
            (required == Permission::Own) != (result.permission == Permission::Own))
            result.conditional = true;
        result.permission = std::max(result.permission, required);
    });
    return result;
}


void checkCallbackResults(const Function& f, const LocalResults& locals) {
    if (!f.callbacks)
        return;
    for (const auto& [_, context] : f.callbacks->instantiated) {
        bool needed = std::ranges::any_of(context, [](const auto& site) {
            return std::ranges::any_of(site.second, [](const CallbackCreation& item) {
                const auto& source = item.owner->contract;
                return source && source->captures.contains(item.lambda);
            });
        });
        if (needed) {
            // Reuse branch, alias, return and exception checks. No event or
            // cleanup from one instantiation is published for other callers.
            OwnerFlow flow{std::make_shared<FunctionContract>()};
            flow.contract->callbacks = f.callbacks;
            checkWithCaptures(f, flow, locals, false, &context);
        }
    }
}

void checkOwnership(const Function& f, OwnerFlow& flow, const LocalResults& locals) {
    bool relevant = containsHandle(f.sig->output) || std::ranges::any_of(f.sig->inputs, containsHandle);
    relevant |= f.callbacks && !f.callbacks->created.empty();
    walk(f.clauses, [&](const Node& e) {
        relevant |=
            e->module == "ebi_mem" || e->module == "ebi_heap" || containsHandle(e->type) ||
            (e->target && e->target->contract && !e->target->contract->closureResults.empty());
    });
    if (!relevant) return;
    auto input = directInput(f);
    checkWithCaptures(f, flow, locals, input.has_value());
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
