#include "record_reuse.hpp"
#include "ebi/contracts.hpp"
#include "ebi/numbers.hpp"
#include "integer_domain.hpp"
#include "lower.hpp"
#include "runtime_visit.hpp"

#include <algorithm>

namespace ebi::aot {
static bool machineInteger(const Ty& t) {
    return t && t->kind == K::Range && t->module == "ebi" && machineName(t->name) &&
           t->usageLimit == UsageLimit::None;
}

bool flatIntegerRecord(const Ty& t) {
    return t && record(t) && t->usageLimit == UsageLimit::None && t->layout &&
           t->layout->mode == "native" && !t->layout->alignment && t->layout->key.second < 0 &&
           !t->layout->fieldStorage.empty() &&
           t->layout->fieldStorage.size() + 1 == t->args.size() &&
           t->layout->fieldNames.size() == t->layout->fieldStorage.size() &&
           std::ranges::all_of(t->layout->fieldStorage, machineInteger) &&
           std::all_of(
               t->args.begin() + 1, t->args.end(),
               [](const Ty& domain) {
                   return domain && domain->usageLimit == UsageLimit::None && integerDomain(domain);
               });
}

namespace {
using Functions = std::set<SuspensionMap::key_type>;
using Roots = std::set<const RuntimeExpr*>;

LogicalRef value(const RuntimeExpr& node) {
    return {LogicalRef::Value, node.valueId};
}

// A constructor can have narrower logical fields than its destination.
// Compare the declaration's storage independently of these refinements.
bool fitsRecord(const Ty& actual, const Ty& destination) {
    return flatIntegerRecord(actual) && sameTypeHead(actual, destination) &&
           actual->layout->fieldNames == destination->layout->fieldNames &&
           std::ranges::equal(actual->layout->fieldStorage, destination->layout->fieldStorage,
                              sameNativeType) &&
           subtype(actual, destination);
}

bool ordinaryCall(const RuntimeExpr& x, const Functions& ordinary) {
    return x.op == Op::Call && x.target && !x.target->external &&
           ordinary.contains({x.target->module, x.target->key});
}

// Each checked value, binding and pending outcome names a set of possible
// producers. Use all the incoming definitions at joins, even if the emitter
// eventually chooses an SSA copy for one of them. Complex patterns and
// composite values retain every possible alias of their contents.
class Sources {
    std::map<LogicalRef, Roots> roots;

public:
    std::map<const RuntimeExpr*, PointId> calls;
    Roots escaped;

    const Roots& get(LogicalRef ref) const {
        static const Roots empty;
        auto it = roots.find(ref);
        return it == roots.end() ? empty : it->second;
    }

    const RuntimeExpr* single(const RuntimeExpr& x) const {
        const auto& sources = get(value(x));
        return sources.size() == 1 ? *sources.begin() : nullptr;
    }

    Sources(const RuntimeFunction& fn, const Functions& ordinary) {
        std::map<unsigned, const RuntimeExpr*> nodes;
        bool unique = true;
        visitTerms(fn.clauses, [&](const RuntimeNode& x) {
            unique &= nodes.emplace(x->valueId, x.get()).second;
        });
        if (!unique)
            return;
        for (const auto& row : fn.clauses)
            for (const auto& param : row.patterns)
                if (param->binding)
                    roots[{LogicalRef::Binding, param->binding}].insert(param.get());

        const auto& graph = *fn.flow;
        std::vector<PointId> work{graph.entries.front()};
        std::set<PointId> seen;
        std::map<LogicalRef, LogicalRefs> users;
        LogicalRefs escapes;
        while (!work.empty()) {
            auto id = work.back();
            work.pop_back();
            if (!seen.insert(id).second)
                continue;
            const auto& p = graph.points[id];
            for (auto& edge : p.edges)
                work.push_back(edge.destination);
            if (p.writes.empty())
                continue;
            if (p.step == Step::Evaluate) {
                auto node = nodes.find(p.value);
                if (node == nodes.end()) {
                    calls.clear();
                    roots.clear();
                    return;
                }
                const auto& x = *node->second;
                if (x.op == Op::Call && x.target)
                    calls.emplace(&x, id);
                const bool direct = ordinaryCall(x, ordinary);
                if (x.op == Op::Lambda || x.op == Op::Apply || (x.target && !direct))
                    escapes.insert(p.reads.begin(), p.reads.end());
                if (x.op != Op::Var) {
                    roots[value(x)].insert(&x);
                    // A scalar projection is independent as soon as it has
                    // been read. Each materialized record result is a fresh
                    // logical version, even when it later shares storage.
                    if ((x.type && integerDomain(x.type)) ||
                        (flatIntegerRecord(x.type) && (x.op == Op::Tuple || direct)))
                        continue;
                }
            }
            // Pattern inputs at function entry and exception handlers may
            // have no source value. Keep unknown inputs distinct at joins,
            // otherwise one known arm could appear to be the only origin.
            if (p.reads.empty()) {
                for (auto ref : p.writes)
                    if (!roots.contains(ref) && ref.kind != LogicalRef::Pending)
                        roots[ref].insert(nullptr);
            }
            for (auto read : p.reads)
                for (auto write : p.writes) {
                    // A branch can publish bindings alongside its result.
                    // Keep the result independent of those aliases.
                    if (p.step == Step::Result && read.kind != write.kind)
                        continue;
                    users[read].insert(write);
                }
        }

        // In particular a pending result flows into the after continuation
        // and then back to the value delivered by the try expression.
        // Coalesce updates before forwarding a join's full producer set.
        LogicalRefs changed;
        for (const auto& [ref, _] : roots)
            changed.insert(ref);
        while (!changed.empty()) {
            auto ref = *changed.begin();
            changed.erase(changed.begin());
            const auto& produced = roots.at(ref);
            for (auto user : users[ref]) {
                if (ref == user)
                    continue;
                auto& dest = roots[user];
                auto size = dest.size();
                dest.insert(produced.begin(), produced.end());
                if (size != dest.size())
                    changed.insert(user);
            }
        }
        for (auto ref : escapes)
            escaped.insert(get(ref).begin(), get(ref).end());
    }
};

// Record projections include the literal tag at logical index one. Only
// the resolved intrinsic can supply evidence for an omitted field store.
std::optional<unsigned> projection(const Sources& origins, const RuntimeExpr& field,
                                   const RuntimeExpr& input) {
    auto* x = origins.single(field);
    if (!x || x->op != Op::Call || x->target || (!x->module.empty() && x->module != "erlang") ||
        x->text != "element" || x->args.size() != 2 || x->args[0]->op != Op::Int ||
        origins.single(*x->args[1]) != &input)
        return {};
    mpz_class index(x->args[0]->text);
    if (index < 2 || index > input.type->args.size())
        return {};
    return index.get_ui() - 2;
}

struct Update {
    unsigned input;
    std::set<unsigned> writes;
    std::string reason;
};

Update summarize(const RuntimeFunction& fn, unsigned input, const Functions& ordinary) {
    Update result{input};
    auto reject = [&](std::string reason) {
        result.reason = std::move(reason);
        return result;
    };
    if (fn.exported || fn.checkedExport || fn.requested)
        return reject("not an ordinary private implementation");
    if (!flatIntegerRecord(fn.output) || !fitsRecord(fn.inputs[input], fn.output) ||
        !sameNativeType(fn.inputs[input], fn.output))
        return reject("different record declaration, storage or domains");
    for (unsigned i = 0; i < fn.inputs.size(); ++i)
        if (i != input && !machineInteger(fn.inputs[i]))
            return reject("additional non-scalar argument");
    if (!fn.flow || fn.flow->entries.size() != 1)
        return reject("missing control flow or nested closure");

    // A single implementation must be correct at all its normal exits.
    // An opaque field calculation therefore forces a write on every arm.
    Sources sources(fn, ordinary);
    bool returns = false;
    for (const auto& row : fn.clauses) {
        if (row.body.empty() || row.patterns.size() != fn.inputs.size())
            return reject("missing result or parameter");
        const auto& last = *row.body.back();
        if (last.type && last.type->kind == K::Bottom)
            continue;
        const auto& base = *row.patterns[input];
        if (base.op != Op::Var || !base.binding || !base.type)
            return reject("unresolved update base");
        const auto& outcomes = sources.get(value(last));
        if (outcomes.empty())
            return reject("unknown successful result");
        for (const auto* tuple : outcomes) {
            if (!tuple || tuple->op != Op::Tuple || tuple->stack || tuple->gc ||
                !fitsRecord(tuple->type, fn.output) || tuple->args.size() != fn.output->args.size())
                return reject("result is not a local record construction");
            bool fromInput = false;
            for (unsigned i = 1; i < tuple->args.size(); ++i) {
                const auto source = projection(sources, *tuple->args[i], base);
                fromInput |= source.has_value();
                if (source != i - 1)
                    result.writes.insert(i - 1);
            }
            if (!fromInput)
                return reject("no field from the update base");
            returns = true;
        }
    }
    if (!returns || result.writes.empty())
        return reject("no changed result fields");
    return result;
}

bool independent(const RuntimeFunction& fn) {
    const auto& c = fn.contract;
    return c && !c->validateResult && !c->directForward && !c->update && c->events.empty() &&
           c->cleanups.empty() && c->boundCleanups.empty() && c->pendingCleanups.empty() &&
           c->argumentCleanups.empty() && c->forwardDrops.empty() && c->initializedCalls.empty();
}

std::string effects(const SuspensionMap& summaries, const std::string& module,
                    const RuntimeFunction& fn) {
    auto found = summaries.find({module, fn.key});
    if (found == summaries.end())
        return "missing suspension evidence";
    if (!found->second.noSuspend)
        return "possible suspension: " + found->second.reason;
    if (!found->second.work)
        return "unknown work bound";
    if (!independent(fn))
        return "unverified cleanup or transfer";
    return {};
}
} // namespace

RecordReusePlan planRecordReuse(const RuntimeProgram& program, const RuntimeModule& owner,
                                const Functions& ordinary, const SuspensionMap& suspension) {
    RecordReusePlan plan;
    std::map<Key, const RuntimeFunction*> functions;
    std::map<Key, Update> updates;
    for (const auto& fn : owner.functions) {
        functions.emplace(fn.key, &fn);
        if (!flatIntegerRecord(fn.output) || !ordinary.contains({owner.name, fn.key}))
            continue;
        auto arg = std::ranges::find_if(fn.inputs, flatIntegerRecord);
        if (arg != fn.inputs.end())
            updates.emplace(fn.key, summarize(fn, arg - fn.inputs.begin(), ordinary));
    }
    if (updates.empty())
        return plan;
    const bool contextual = needsContext(program);
    for (const auto& caller : owner.functions) {
        if (!caller.flow || caller.flow->entries.empty() ||
            !ordinary.contains({owner.name, caller.key}))
            continue;
        Sources sources(caller, ordinary);
        std::vector<LogicalRefs> live;
        for (const auto& [x, point] : sources.calls) {
            const auto& target = *x->target;
            if (target.external || target.module != owner.name || !updates.contains(target.key))
                continue;
            const auto& update = updates.at(target.key);
            const auto& callee = *functions.at(target.key);
            auto& site = plan[x];
            site.caller = &caller;
            site.callee = &callee;
            site.input = update.input;
            site.point = point;
            site.writes = update.writes;
            if (x->args.size() != callee.inputs.size()) {
                site.reason = "unverified argument list";
                continue;
            }
            const auto& input = *x->args[site.input];
            site.version = sources.single(input);
            auto local = [&](const RuntimeExpr& source) {
                if (source.op == Op::Tuple)
                    return true;
                if (!ordinaryCall(source, ordinary) || source.target->module != owner.name ||
                    source.target->checked || source.tail)
                    return false;
                auto it = functions.find(source.target->key);
                return it != functions.end() && !it->second->exported &&
                       !it->second->checkedExport && fitsRecord(it->second->output, callee.output);
            };
            if (!site.version || site.version->stack || site.version->gc ||
                !fitsRecord(input.type, callee.output) ||
                !fitsRecord(site.version->type, callee.output) || !local(*site.version)) {
                site.reason = "no unique writable local origin";
                continue;
            }
            site.origin = site.version;
            if (live.empty())
                live = caller.flow->liveIn();
            for (const auto& edge : caller.flow->points[point].edges) {
                auto& aliases = site.byEdge[edge.kind];
                for (auto ref : live.at(edge.destination))
                    if (sources.get(ref).contains(site.version))
                        aliases.insert(ref);
                site.liveAliases.insert(aliases.begin(), aliases.end());
            }
            site.reason = update.reason;
            for (unsigned i = 0; i < x->args.size(); ++i)
                if (i != site.input && sources.get(value(*x->args[i])).contains(site.version))
                    site.reason = "overlapping arguments";
            if (!site.liveAliases.empty())
                site.reason = "old value live on successor";
            else if (sources.escaped.contains(site.version))
                site.reason = "escaped storage";
            else if (contextual || target.checked || x->tail || x->stack || x->gc ||
                     caller.flow->entries.size() != 1)
                site.reason = "unsupported call boundary";
            if (site.reason.empty())
                site.reason = effects(suspension, owner.name, caller);
            if (site.reason.empty())
                site.reason = effects(suspension, owner.name, callee);
        }
    }
    bindRecordOrigins(plan);
    return plan;
}

// Follow selected producers from the logical version, never a prior plan's
// physical address. A call kept separate by an IR check starts a new chain.
void bindRecordOrigins(RecordReusePlan& plan) {
    // Resolve a long chain once per pass. A rejected or cyclic predecessor
    // can change the next walk, so only cache paths with a proven root.
    std::map<const RuntimeExpr*, const RuntimeExpr*> resolved;
    for (auto& [_, site] : plan) {
        if (!site.origin && !site.reason.empty())
            continue;
        site.origin = site.version;
        Roots path;
        for (auto it = plan.find(site.origin); it != plan.end() && it->second.reason.empty();
             it = plan.find(site.origin)) {
            if (auto root = resolved.find(site.origin); root != resolved.end()) {
                site.origin = root->second;
                break;
            }
            if (!path.insert(site.origin).second) {
                site.origin = nullptr;
                break;
            }
            site.origin = it->second.version;
        }
        if (!site.origin)
            site.reason = "cyclic or missing storage origin";
        else
            for (auto* version : path)
                resolved.emplace(version, site.origin);
    }
}
} // namespace ebi::aot
