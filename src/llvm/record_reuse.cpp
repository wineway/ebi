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

bool flatIntegerTuple(const Ty& t) {
    return t && t->kind == K::Product && !record(t) && !t->layout &&
           t->usageLimit == UsageLimit::None && !t->args.empty() &&
           std::ranges::all_of(t->args, machineInteger);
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
using Bodies = std::map<Key, const RuntimeFunction*>;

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
    std::map<unsigned, const RuntimeExpr*> assignments;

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

    // A join has multiple origins, but an immutable binding to the join
    // still identifies its exact source operation and branch selector.
    const RuntimeExpr* assigned(const RuntimeExpr& x) const {
        const auto* node = &x;
        Roots seen;
        while (node && node->op == Op::Var && assignments.contains(node->binding)) {
            if (!seen.insert(node).second)
                return nullptr;
            node = assignments.at(node->binding);
        }
        return node;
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
            if (p.step == Step::Match && nodes.contains(p.value)) {
                const auto& match = *nodes.at(p.value);
                if (match.op == Op::Match && match.args.size() == 2) {
                    const auto& lhs = *match.args.front();
                    if (lhs.op == Op::Var && lhs.binding &&
                        p.writes.contains({LogicalRef::Binding, lhs.binding})) {
                        auto [it, fresh] =
                            assignments.emplace(lhs.binding, match.args.back().get());
                        if (!fresh)
                            it->second = nullptr;
                    }
                }
            }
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
                    if (integerDomain(x.type) || (direct && flatIntegerTuple(x.type)) ||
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
struct Projection {
    const RuntimeExpr* base;
    unsigned field;
};

std::optional<Projection> projection(const Sources& origins, const RuntimeExpr& field) {
    auto* x = origins.single(field);
    if (!x || x->op != Op::Call || x->target || (!x->module.empty() && x->module != "erlang") ||
        x->text != "element" || x->args.size() != 2 || x->args[0]->op != Op::Int)
        return {};
    auto* input = origins.single(*x->args[1]);
    if (!input || !input->type || !record(input->type))
        return {};
    mpz_class index(x->args[0]->text);
    if (index < 2 || index > input->type->args.size())
        return {};
    return Projection{input, static_cast<unsigned>(index.get_ui() - 2)};
}

// A direct call can commit its enclosing update only when the successful
// result flows straight out and the failure unwinds without observing input.
bool terminalCommit(const RuntimeFunction& fn, const Sources& sources, const RuntimeExpr& input,
                    const RuntimeExpr& call) {
    if (!sources.calls.contains(&call) || sources.escaped.contains(&input))
        return false;
    const auto& graph = *fn.flow;
    const auto& point = graph.points.at(sources.calls.at(&call));
    if (!point.tail || point.value != call.valueId)
        return false;
    const auto live = graph.liveIn();
    bool returns = false;
    for (auto edge : point.edges) {
        for (auto ref : live.at(edge.destination))
            if (sources.get(ref).contains(&input))
                return false;
        auto* target = &graph.points.at(edge.destination);
        if (edge.kind == Edge::Exception) {
            if (target->step != Step::Unwind)
                return false;
            continue;
        }
        if (returns || (edge.kind != Edge::Next && edge.kind != Edge::Resume))
            return false;
        auto result = value(call);
        LogicalRefs seen;
        while (target->step == Step::Result) {
            if (!seen.insert(result).second || !target->reads.contains(result) ||
                target->edges.size() != 1 || target->edges.front().kind != Edge::Next)
                return false;
            result = {LogicalRef::Value, target->value};
            if (!target->writes.contains(result))
                return false;
            target = &graph.points.at(target->edges.front().destination);
        }
        if (target->step != Step::Return || !target->reads.contains(result))
            return false;
        returns = true;
    }
    return returns;
}

bool booleanSelector(const Ty& t) {
    return t && t->usageLimit == UsageLimit::None && equal(t, boolean());
}

bool sameBinding(const Sources& sources, const RuntimeExpr& a, const RuntimeExpr& b) {
    auto* x = sources.assigned(a);
    auto* y = sources.assigned(b);
    return x && y &&
           (x == y ||
            (x->op == Op::Var && y->op == Op::Var && x->binding && x->binding == y->binding));
}

// A separately evaluated comparison needs the same checked operation,
// binding versions and literals. Two fields bound from a single tuple
// still have distinct identities even if they share a possible producer.
bool sameSelector(const Sources& sources, const RuntimeExpr& a, const RuntimeExpr& b) {
    auto* x = sources.assigned(a);
    auto* y = sources.assigned(b);
    if (!x || !y || !booleanSelector(x->type) || !booleanSelector(y->type))
        return false;
    if (sameBinding(sources, *x, *y))
        return true;
    if (x->op != Op::BinaryOp || y->op != x->op || y->text != x->text || x->args.size() != 2 ||
        y->args.size() != 2)
        return false;
    bool bound = false;
    for (unsigned i = 0; i < 2; ++i) {
        const auto& l = *x->args[i];
        const auto& r = *y->args[i];
        if (l.op != r.op || !integerDomain(l.type) || !sameNativeType(l.type, r.type))
            return false;
        if (l.op == Op::Var && sameBinding(sources, l, r))
            bound = true;
        else if (l.op != Op::Int || l.text != r.text)
            return false;
    }
    return bound;
}

// Keep literal labels independent of clause order. A guard or a catch-all
// cannot serve as the identity of one of the two selections.
using Alternatives = std::array<const RuntimeClause*, 2>;

bool split(const RuntimeClauses& rows, unsigned arity, unsigned selector, Alternatives& out) {
    if (rows.size() != out.size())
        return false;
    for (const auto& row : rows) {
        if (row.patterns.size() != arity || !row.guards.empty() || row.body.empty())
            return false;
        const auto& label = *row.patterns.at(selector);
        if (label.op != Op::Atom || (label.text != "true" && label.text != "false") ||
            !equal(label.type, atom(label.text)))
            return false;
        auto& arm = out[label.text == "true"];
        if (arm)
            return false;
        for (unsigned i = 0; i < arity; ++i)
            if (i != selector && (row.patterns[i]->op != Op::Var || !row.patterns[i]->binding))
                return false;
        arm = &row;
    }
    return true;
}

const RuntimeExpr* construction(const RuntimeClause& row, const Sources& sources, const Ty& dest) {
    auto* tuple = sources.single(*row.body.back());
    if (!tuple || tuple->op != Op::Tuple || tuple->stack || tuple->gc ||
        !fitsRecord(tuple->type, dest) || tuple->args.size() != dest->args.size())
        return nullptr;
    return tuple;
}

bool sameRecord(const Ty& actual, const Ty& type) {
    return fitsRecord(actual, type) && sameNativeType(actual, type);
}

bool sameStorage(const Ty& a, unsigned i, const Ty& b, unsigned j) {
    return sameNativeType(a->layout->fieldStorage.at(i), b->layout->fieldStorage.at(j));
}

// Identify the checked formal roles without relying on argument order.
bool parameters(const RuntimeFunction& fn, const Ty& recordType, unsigned& input,
                unsigned& selector, unsigned* payload = nullptr) {
    if (fn.inputs.size() != (payload ? 3 : 2))
        return false;
    auto base =
        std::ranges::find_if(fn.inputs, [&](const Ty& t) { return sameRecord(t, recordType); });
    auto flag = std::ranges::find_if(fn.inputs, booleanSelector);
    if (base == fn.inputs.end() || flag == fn.inputs.end())
        return false;
    input = base - fn.inputs.begin();
    selector = flag - fn.inputs.begin();
    if (payload) {
        for (unsigned i = 0; i < fn.inputs.size(); ++i)
            if (i != input && i != selector)
                *payload = i;
        if (!flatIntegerRecord(fn.inputs[*payload]) ||
            sameTypeHead(fn.inputs[*payload], recordType))
            return false;
    }
    return true;
}

using FieldMap = std::vector<std::optional<unsigned>>;

// Each choice arm either prepares a new field or inherits a projection
// from a specific private call. Retain that call's identity across aliases.
bool choiceFields(RecordReuseChain& chain, const Sources& sources, const Ty& payload,
                  std::array<FieldMap, 2>& inherited) {
    const auto& arg = *chain.call->args[chain.payload];
    chain.choice = sources.assigned(arg);
    auto* choice = chain.choice;
    Alternatives arms{};
    if (!choice || choice->op != Op::Case || choice->args.size() != 1 ||
        !booleanSelector(choice->args.front()->type) || !fitsRecord(arg.type, payload) ||
        !fitsRecord(choice->type, payload) || !split(choice->clauses, 1, 0, arms))
        return false;
    Roots results;
    for (unsigned arm = 0; arm < arms.size(); ++arm) {
        auto* tuple = construction(*arms[arm], sources, payload);
        if (!tuple)
            return false;
        results.insert(tuple);
        auto& fields = inherited[arm];
        for (unsigned i = 1; i < tuple->args.size(); ++i) {
            auto from = projection(sources, *tuple->args[i]);
            if (!from || from->base->op != Op::Call ||
                (chain.project != from->base && !sameRecord(from->base->type, payload))) {
                fields.emplace_back();
                continue;
            }
            if (chain.project && chain.project != from->base)
                return false;
            chain.project = from->base;
            if (sameStorage(payload, i - 1, payload, from->field))
                fields.emplace_back(from->field);
            else
                fields.emplace_back();
        }
    }
    return chain.project && results == sources.get(value(arg));
}

// Compose the reader's projection with the payload selected by the case,
// then substitute it into each writer result. The outer base is unchanged
// only when this path returns to the exact original physical field.
std::string compose(RecordReuseChain& chain, const RuntimeFunction& parent, const Sources& sources,
                    const RuntimeExpr& base, const RuntimeExpr& call, const Functions& ordinary,
                    const std::string& module, const Bodies& functions) {
    auto resolve = [&](const RuntimeExpr& site, const Ty& output) -> const RuntimeFunction* {
        if (!ordinaryCall(site, ordinary) || site.target->checked ||
            site.target->module != module || site.stack || site.gc ||
            !functions.contains(site.target->key))
            return nullptr;
        const auto& fn = *functions.at(site.target->key);
        if (&fn == &parent || fn.exported || fn.checkedExport || fn.requested || !fn.flow ||
            fn.flow->entries.size() != 1 || fn.inputs.size() != site.args.size() ||
            !sameRecord(fn.output, output) || !sameRecord(site.type, output))
            return nullptr;
        return &fn;
    };
    if (!call.tail)
        return "writer result is not terminal";
    chain.call = &call;
    const auto& table = parent.output;
    chain.helper = resolve(call, table);
    if (!chain.helper ||
        !parameters(*chain.helper, table, chain.input, chain.selector, &chain.payload))
        return "unsupported private writer";
    if (!fitsRecord(base.type, table) || !fitsRecord(call.args[chain.input]->type, table) ||
        sources.single(*call.args[chain.input]) != &base)
        return "different writer input version";
    if (!terminalCommit(parent, sources, base, call))
        return "writer must commit directly to the enclosing return";
    for (unsigned i = 0; i < call.args.size(); ++i)
        if (i != chain.input && sources.get(value(*call.args[i])).contains(&base))
            return "overlapping writer arguments";

    const auto& payload = chain.helper->inputs[chain.payload];
    std::array<FieldMap, 2> inherited;
    if (!choiceFields(chain, sources, payload, inherited))
        return "unknown payload selection or projection";
    const auto& project = *chain.project;
    chain.reader = resolve(project, payload);
    if (!chain.reader || project.tail || !sources.calls.contains(&project) ||
        !parameters(*chain.reader, table, chain.readerInput, chain.readerSelector))
        return "unsupported private reader";
    if (!fitsRecord(project.args[chain.readerInput]->type, table) ||
        sources.single(*project.args[chain.readerInput]) != &base)
        return "different projection input version";
    if (!sameSelector(sources, *project.args[chain.readerSelector], *call.args[chain.selector]))
        return "uncorrelated reader and writer selectors";

    Alternatives writers{}, readers{};
    if (!split(chain.helper->clauses, chain.helper->inputs.size(), chain.selector, writers) ||
        !split(chain.reader->clauses, chain.reader->inputs.size(), chain.readerSelector, readers))
        return "unknown reader or writer selection";
    Sources written(*chain.helper, ordinary), read(*chain.reader, ordinary);
    bool correlated = false;
    for (unsigned flag = 0; flag < writers.size(); ++flag) {
        const auto& writer = *writers[flag];
        const auto& reader = *readers[flag];
        auto* updated = construction(writer, written, table);
        auto* projected = construction(reader, read, payload);
        if (!updated || !projected || !fitsRecord(writer.patterns[chain.input]->type, table) ||
            !fitsRecord(writer.patterns[chain.payload]->type, payload) ||
            !fitsRecord(reader.patterns[chain.readerInput]->type, table))
            return "unverified reader or writer construction";
        for (unsigned i = 0; i + 1 < updated->args.size(); ++i) {
            auto from = projection(written, *updated->args[i + 1]);
            if (!from)
                return "unknown writer field source";
            if (from->base == writer.patterns[chain.input].get() && from->field == i)
                continue;
            if (from->base != writer.patterns[chain.payload].get())
                return "unexpected writer field source";
            for (unsigned arm = 0; arm < inherited.size(); ++arm) {
                const auto field = inherited[arm].at(from->field);
                if (field && sameStorage(payload, from->field, table, i)) {
                    const auto source = projection(read, *projected->args.at(*field + 1));
                    if (source && source->base == reader.patterns[chain.readerInput].get() &&
                        source->field == i) {
                        correlated = true;
                        continue;
                    }
                }
                chain.writes[arm][flag].insert(i);
            }
        }
        for (const auto& stores : chain.writes)
            if (stores[flag].empty())
                return "empty writer commit";
    }
    if (!correlated)
        return "no inherited projection at the original position";
    return {};
}

struct Update {
    unsigned input;
    std::set<unsigned> writes;
    std::string reason;
    std::shared_ptr<const RecordReuseChain> chain;
};

Update summarize(const RuntimeFunction& fn, unsigned input, const Functions& ordinary,
                 const std::string& module, const Bodies& functions) {
    Update result{input};
    auto reject = [&](std::string reason) {
        result.reason = std::move(reason);
        result.chain.reset();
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
            if (tuple && tuple->op == Op::Call) {
                if (returns || outcomes.size() != 1)
                    return reject("multiple commit sites");
                auto chain = std::make_shared<RecordReuseChain>();
                auto reason =
                    compose(*chain, fn, sources, base, *tuple, ordinary, module, functions);
                if (!reason.empty())
                    return reject(std::move(reason));
                for (auto& arm : chain->writes)
                    for (auto& fields : arm)
                        result.writes.insert(fields.begin(), fields.end());
                result.chain = std::move(chain);
                returns = true;
                continue;
            }
            if (result.chain || !tuple || tuple->op != Op::Tuple || tuple->stack || tuple->gc ||
                !fitsRecord(tuple->type, fn.output) || tuple->args.size() != fn.output->args.size())
                return reject("result is not a local record construction");
            bool fromInput = false;
            for (unsigned i = 1; i < tuple->args.size(); ++i) {
                const auto source = projection(sources, *tuple->args[i]);
                const bool fromBase = source && source->base == &base;
                fromInput |= fromBase;
                if (!fromBase || source->field != i - 1)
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

// Only a proven permutation can be represented by moving pointers alone.
// Substitute each update's input for its result to recover the current
// position. The distinct entry slots then remain distinct by induction.
std::shared_ptr<const RecordReuseLoop>
loopStorage(const RuntimeModule& module, const RuntimeFunction& fn, const Sources& sources,
            const Functions& ordinary, const std::map<Key, Update>& summaries) {
    const auto countdown = recordCountdown(module, fn);
    if (!countdown)
        return {};
    const auto& tail = *countdown->tail;
    const auto& row = fn.clauses.back();
    std::map<const RuntimeExpr*, unsigned> inputs;
    for (unsigned i = 0; i < fn.inputs.size(); ++i)
        if (record(fn.inputs[i])) {
            const auto& param = *row.patterns[i];
            if (!param.binding || !sameRecord(param.type, fn.output) ||
                !terminalCommit(fn, sources, param, tail))
                return {};
            inputs.emplace(&param, i);
        }

    auto loop = std::make_shared<RecordReuseLoop>();
    loop->countdown = *countdown;
    std::set<unsigned> used, updated;
    for (const auto& [_, dest] : inputs) {
        const auto& arg = *tail.args[dest];
        auto* version = sources.single(arg);
        if (!version || !sameRecord(arg.type, fn.output))
            return {};
        auto* origin = version;
        if (ordinaryCall(*version, ordinary) && version->target->module == module.name) {
            auto it = summaries.find(version->target->key);
            if (it == summaries.end() || !it->second.reason.empty() ||
                it->second.input >= version->args.size())
                return {};
            origin = sources.single(*version->args[it->second.input]);
        }
        const auto it = inputs.find(origin);
        if (it == inputs.end() || !used.insert(it->second).second)
            return {};
        loop->moves.emplace(dest, it->second);
        if (origin != version) {
            loop->updates.emplace(version, it->second);
            updated.insert(it->second);
        }
    }
    // Leave independent read-only parameters alone. Each selected orbit
    // must actually require working storage on at least one of its turns.
    std::set<unsigned> carried;
    for (auto i : updated)
        while (carried.insert(i).second)
            i = loop->moves.at(i);
    return !updated.empty() && carried == used ? loop : nullptr;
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

std::optional<RecordCountdown> recordCountdown(const RuntimeModule& module,
                                               const RuntimeFunction& fn) {
    if (!fn.flow || fn.flow->entries.size() != 1 || fn.clauses.size() != 2 ||
        !flatIntegerRecord(fn.output) || !independent(fn))
        return {};
    const auto& zero = fn.clauses.front();
    const auto& step = fn.clauses.back();
    if (!zero.guards.empty() || zero.body.empty() || step.body.empty() ||
        zero.patterns.size() != fn.inputs.size() || step.patterns.size() != fn.inputs.size())
        return {};
    const auto& tail = *step.body.back();
    auto self = [&](const RuntimeExpr& x) {
        return x.target && x.target->module == module.name && x.target->key == fn.key;
    };
    if (!self(tail) || tail.op != Op::Call || tail.target->external || tail.target->checked ||
        !tail.tail || tail.stack || tail.gc || tail.args.size() != fn.inputs.size())
        return {};
    unsigned calls = 0;
    visitTerms(fn.clauses, [&](const RuntimeNode& x) { calls += self(*x); });
    if (calls != 1)
        return {};

    // The zero row must be unconditional for every other argument. The
    // only recursive call takes the predecessor of this precise binding.
    std::optional<RecordCountdown> result;
    std::set<unsigned> bound;
    for (unsigned i = 0; i < fn.inputs.size(); ++i) {
        const auto& type = fn.inputs[i];
        const auto& base = *zero.patterns[i];
        const auto& current = *step.patterns[i];
        if ((!machineInteger(type) && !sameRecord(type, fn.output)) || current.op != Op::Var)
            return {};
        if (base.op == Op::Var) {
            if (base.binding && !bound.insert(base.binding).second)
                return {};
            continue;
        }
        const auto& next = *tail.args[i];
        if (result || base.op != Op::Int || base.text != "0" || !machineInteger(type) ||
            !current.binding || next.op != Op::BinaryOp || next.text != "-" ||
            next.args.size() != 2 || next.args[0]->op != Op::Var ||
            next.args[0]->binding != current.binding || next.args[1]->op != Op::Int ||
            next.args[1]->text != "1" || !subtype(next.type, type))
            return {};
        const auto storage = integerStorage(type, fn.loc);
        if (storage.isSigned || storage.width > 32)
            return {};
        result = RecordCountdown{i, uint64_t(1) << storage.width, &tail};
    }
    return result;
}

std::optional<unsigned> recordZeroReturn(const RuntimeFunction& fn) {
    const auto& zero = fn.clauses.front();
    if (zero.body.size() != 1)
        return {};
    const auto& result = *zero.body.front();
    if (result.op != Op::Var || !result.binding || result.stack || result.gc ||
        !sameRecord(result.type, fn.output) || !equal(result.type, fn.output))
        return {};
    for (unsigned i = 0; i < fn.inputs.size(); ++i) {
        const auto& pattern = *zero.patterns[i];
        if (pattern.op == Op::Var && pattern.binding == result.binding &&
            sameRecord(fn.inputs[i], fn.output) && equal(fn.inputs[i], fn.output))
            return i;
    }
    return {};
}

RecordReusePlan planRecordReuse(const RuntimeProgram& program, const RuntimeModule& owner,
                                const Functions& ordinary, const SuspensionMap& suspension) {
    RecordReusePlan plan;
    Bodies functions;
    std::map<Key, Update> updates;
    for (const auto& fn : owner.functions)
        functions.emplace(fn.key, &fn);
    for (const auto& fn : owner.functions) {
        if (!flatIntegerRecord(fn.output) || !ordinary.contains({owner.name, fn.key}))
            continue;
        auto arg = std::ranges::find_if(fn.inputs, flatIntegerRecord);
        if (arg != fn.inputs.end())
            updates.emplace(
                fn.key, summarize(fn, arg - fn.inputs.begin(), ordinary, owner.name, functions));
    }
    if (updates.empty())
        return plan;
    const bool contextual = needsContext(program);
    for (const auto& caller : owner.functions) {
        if (!caller.flow || caller.flow->entries.empty() ||
            !ordinary.contains({owner.name, caller.key}))
            continue;
        Sources sources(caller, ordinary);
        auto loop = loopStorage(owner, caller, sources, ordinary, updates);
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
            site.chain = update.chain;
            if (x->args.size() != callee.inputs.size()) {
                site.reason = "unverified argument list";
                continue;
            }
            const auto& input = *x->args[site.input];
            site.version = sources.single(input);
            if (loop && loop->updates.contains(x))
                site.loop = loop;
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
                !fitsRecord(site.version->type, callee.output) ||
                (!site.loop && !local(*site.version))) {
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
            if (site.reason.empty() && site.chain)
                site.reason = effects(suspension, owner.name, *site.chain->reader);
            if (site.reason.empty() && site.chain)
                site.reason = effects(suspension, owner.name, *site.chain->helper);
        }
    }
    bindRecordOrigins(plan);
    return plan;
}

// Follow selected producers from the logical version, never a prior plan's
// physical address. A call kept separate by an IR check starts a new chain.
void bindRecordOrigins(RecordReusePlan& plan) {
    // If one update loses its proof, the entire permutation loses the
    // invariant that its returning versions stay in the original slots.
    std::set<const RecordReuseLoop*> seen;
    for (auto& [_, site] : plan) {
        auto* loop = site.loop.get();
        if (!loop || !seen.insert(loop).second)
            continue;
        if (!std::ranges::all_of(loop->updates, [&](const auto& update) {
                auto it = plan.find(update.first);
                return it != plan.end() && it->second.loop.get() == loop &&
                       it->second.reason.empty();
            }))
            for (const auto& [call, input] : loop->updates) {
                auto it = plan.find(call);
                if (it != plan.end() && it->second.reason.empty())
                    it->second.reason = "unverified loop permutation";
            }
    }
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
