#include "ebi/effects.hpp"

#include "ebi/callbacks.hpp"

#include <algorithm>
#include <deque>
#include <sstream>

namespace ebi {
void EffectExpr::add(const std::string& term, const Loc& where, std::string operation,
                     bool exceptionOnly) {
    auto& witness = terms[term];
    if (!witness || (witness->exceptionOnly && !exceptionOnly))
        witness = std::make_shared<EffectOrigin>(where, std::move(operation), nullptr, std::nullopt,
                                                 exceptionOnly);
}

void EffectExpr::unknown(const Loc& where, std::string reason) {
    add("⊤", where, std::move(reason));
}

std::string EffectExpr::str() const {
    if (terms.empty())
        return "∅";
    if (terms.contains("⊤"))
        return "⊤";
    if (terms.size() == 1 && terms.begin()->first.ends_with(".call"))
        return terms.begin()->first;
    std::vector<std::string> names;
    for (auto& [term, _] : terms)
        names.push_back(term);
    return "{" + join(names, ",") + "}";
}

BuiltinEffect builtinEffect(const Expr& e) {
    if (e.op != Op::Call || e.target || e.moduleVariable)
        return BuiltinEffect::Unknown;
    if (e.module == "ebi")
        return BuiltinEffect::Pure;
    if (e.module == "ebi_mem" || e.module == "ebi_heap")
        return BuiltinEffect::Memory;
    if (e.module == "ebi_slice" && (e.text == "checked_sub_mut" || e.text == "put"))
        return BuiltinEffect::Memory;
    auto arity = static_cast<int>(e.args.size());
    auto& n = e.text;
    if (e.module == "io" && n == "format" && (arity == 1 || arity == 2))
        return BuiltinEffect::IO;
    static const std::set<std::pair<std::string, Key>> runtimePure{
        {"ebi_num", {"checked", 2}},      {"ebi_array", {"fill", 2}},
        {"ebi_array", {"from_tuple", 1}}, {"ebi_array", {"length", 1}},
        {"ebi_array", {"get", 2}},        {"ebi_array", {"at", 2}},
        {"ebi_array", {"map", 2}},        {"ebi_array", {"filter", 2}},
        {"ebi_vector", {"sum", 1}},       {"ebi_vector", {"length", 1}},
        {"ebi_vector", {"at", 2}},        {"ebi_slice", {"length", 1}},
        {"ebi_slice", {"get", 2}},        {"ebi_slice", {"at", 2}},
        {"ebi_slice", {"sub", 3}},        {"ebi_slice", {"checked_sub", 3}}};
    if (runtimePure.contains({e.module, {n, arity}}))
        return BuiltinEffect::RuntimeData;
    if (!e.module.empty() && e.module != "erlang")
        return BuiltinEffect::Unknown;
    static const std::set<std::string> pure{"is_atom",
                                            "is_binary",
                                            "is_bitstring",
                                            "is_boolean",
                                            "is_float",
                                            "is_function",
                                            "is_integer",
                                            "is_list",
                                            "is_map",
                                            "is_number",
                                            "is_pid",
                                            "is_port",
                                            "is_reference",
                                            "is_tuple",
                                            "length",
                                            "byte_size",
                                            "bit_size",
                                            "tuple_size",
                                            "size",
                                            "map_size",
                                            "abs",
                                            "min",
                                            "max",
                                            "hd",
                                            "tl",
                                            "element",
                                            "map_get",
                                            "is_map_key",
                                            "round",
                                            "trunc",
                                            "floor",
                                            "ceil",
                                            "throw",
                                            "error",
                                            "list_to_binary",
                                            "iolist_to_binary",
                                            "binary_to_list",
                                            "integer_to_list",
                                            "integer_to_binary",
                                            "binary_to_integer",
                                            "list_to_integer",
                                            "tuple_to_list",
                                            "list_to_tuple"};
    if (pure.contains(n))
        return BuiltinEffect::Pure;
    if (n == "display" && arity == 1)
        return BuiltinEffect::IO;
    if ((arity == 0 && (n == "node" || n == "self" || n == "yield")) ||
        (arity == 1 && n == "whereis") || (arity == 2 && n == "register") ||
        (n == "exit" && (arity == 1 || arity == 2)))
        return BuiltinEffect::Process;
    if (n == "make_ref" && arity == 0)
        return BuiltinEffect::Fresh;
    if (((n == "spawn" || n == "spawn_link") && (arity == 1 || arity == 3)) ||
        (n == "spawn_monitor" && arity == 1))
        return BuiltinEffect::Spawn;
    return BuiltinEffect::Unknown;
}

namespace {
// Each vertex denotes a union. The only transfers are inclusion of the
// effects of a subexpression or of an actually executed callee. A function
// reference and type-level edges in Function::calls do not execute a body.
struct Vertex;
struct Use {
    Vertex* destination;
    const Expr* site{};
    const Expr* supplied{};
    std::string operation;
};
struct Vertex {
    EffectExpr bound;
    std::vector<Use> users;
};

struct Body {
    Vertex *now{}, *child{};
    std::map<unsigned, std::pair<Ty, Vertex*>> expressions;
    std::map<std::string, Vertex*> latent;
    std::vector<size_t> callers;
    std::vector<const std::map<std::string, EffectCall>*> supplied;
    std::set<size_t> suppliers;
};

class Solver {
    const EffectGraph& graph;
    std::deque<Vertex> vertices;
    std::vector<Body> bodies;

    Vertex* vertex() { return &vertices.emplace_back(); }

    // Propagate a new term once per vertex, with at most one refinement:
    // a normal drop is a better witness than an exception-only fallback.
    // This solves recursive components without unrolling call chains.
    void solve() {
        std::deque<std::pair<Vertex*, const std::string*>> pending;
        for (auto& v : vertices)
            for (auto& [term, _] : v.bound.terms)
                pending.emplace_back(&v, &term);
        while (!pending.empty()) {
            auto [from, term] = pending.front();
            pending.pop_front();
            auto& origin = from->bound.terms.at(*term);
            for (auto& use : from->users) {
                auto& target = use.destination->bound.terms;
                auto [it, inserted] = target.try_emplace(*term, origin);
                if (!inserted && (!it->second->exceptionOnly || origin->exceptionOnly))
                    continue;
                auto& witness = it->second;
                witness = origin;
                if (use.supplied && use.supplied != use.site)
                    witness = std::make_shared<EffectOrigin>(use.supplied->loc, "callback argument",
                                                             witness);
                if (use.site)
                    witness = std::make_shared<EffectOrigin>(use.site->loc, use.operation, witness);
                pending.emplace_back(use.destination, &it->first);
            }
        }
    }

    void call(Vertex* now, Vertex* child, const EffectCall& call, const Expr& site) {
        if (!call.unknown.empty())
            now->bound.unknown(site.loc, call.unknown);
        for (auto& [symbol, parameter] : call.symbols)
            now->bound.terms.try_emplace(
                symbol, std::make_shared<EffectOrigin>(site.loc, symbol, nullptr, parameter));
        for (auto& [id, supplied] : call.targets) {
            auto& target = graph.contexts.at(id);
            auto name = target.lambda ? "anonymous callback" : target.function->name();
            bodies.at(id).now->users.push_back({now, &site, supplied, name});
            if (child)
                bodies.at(id).child->users.push_back({child, &site, supplied, name});
        }
    }

    void recordCallers(size_t id, const EffectCall& edge) {
        for (auto& [callee, _] : edge.targets)
            bodies[callee].callers.push_back(id);
    }

    // A supplier gives a callable value to a symbolic callback. Its
    // dependency follows execution edges, but is separate from now. An
    // unused returned closure is not an execution edge of its creator.
    void bindLatent() {
        std::deque<std::pair<size_t, size_t>> pending;
        for (size_t i = 0; i < bodies.size(); ++i)
            if (!bodies[i].supplied.empty())
                pending.emplace_back(i, i);
        while (!pending.empty()) {
            auto [id, supplier] = pending.front();
            pending.pop_front();
            if (bodies[id].suppliers.insert(supplier).second)
                for (auto caller : bodies[id].callers)
                    pending.emplace_back(caller, supplier);
        }
        for (auto& [f, id] : graph.roots) {
            auto& body = bodies[id];
            auto bind = [&](const std::string& path, const EffectCall& target) {
                auto*& now = body.latent[path];
                auto*& child = body.latent[path + ".child"];
                if (!now) {
                    now = vertex();
                    child = vertex();
                }
                call(now, child, target,
                     target.origin ? *target.origin : *f->clauses.front().body.back());
            };
            auto suppliers = body.suppliers;
            for (auto& [path, target] : graph.contexts[id].returned) {
                bind(path, target);
                for (auto& [callee, _] : target.targets) {
                    auto& nested = bodies[callee].suppliers;
                    suppliers.insert(nested.begin(), nested.end());
                }
            }
            for (auto source : suppliers)
                for (auto* arguments : bodies[source].supplied)
                    for (auto& [path, target] : *arguments)
                        bind(path, target);
        }
    }

    void operation(size_t id, Vertex* result, const Node& node) {
        auto& context = graph.contexts[id];
        auto& body = bodies[id];
        auto& e = *node;
        auto& bound = result->bound;
        auto& rows = context.lambda ? context.lambda->clauses : context.function->clauses;
        addResourceEffects(*context.function, rows, node, bound);
        if (e.op == Op::Receive)
            bound.add("receive", e.loc, "receive");
        if (e.op == Op::BinaryOp && e.text == "!")
            bound.add("send", e.loc, "send");
        if (e.op != Op::Apply && e.op != Op::Call)
            return;
        auto edge = context.calls.find(&e);
        if (edge != context.calls.end()) {
            call(result, body.child, edge->second, e);
            recordCallers(id, edge->second);
        }
        if (auto args = context.arguments.find(&e); args != context.arguments.end()) {
            body.supplied.push_back(&args->second);
            for (auto& [_, target] : args->second)
                recordCallers(id, target);
        }
        if (e.op == Op::Apply) {
            if (edge == context.calls.end())
                bound.unknown(e.loc, "unresolved callback");
            return;
        }
        if (e.target) {
            if (e.target->external) {
                bound.unknown(e.loc, "external " + e.target->name());
            } else if (edge == context.calls.end()) {
                bound.unknown(e.loc, "unresolved " + e.target->name());
            }
            return;
        }
        auto name = (e.module.empty() ? "erlang" : e.module) + ":" +
                    label({e.text, static_cast<int>(e.args.size())});
        switch (builtinEffect(e)) {
        case BuiltinEffect::Pure:
            break;
        case BuiltinEffect::RuntimeData:
            if (e.module == "ebi_array" && (e.text == "map" || e.text == "filter") &&
                edge == context.calls.end())
                bound.unknown(e.loc, "unresolved array callback");
            break;
        case BuiltinEffect::Memory:
            // Classified together with ownership and region events above.
            break;
        case BuiltinEffect::IO:
            bound.add("io", e.loc, name);
            break;
        case BuiltinEffect::Process:
            bound.add("process", e.loc, name);
            break;
        case BuiltinEffect::Fresh:
            bound.add("fresh", e.loc, name);
            break;
        case BuiltinEffect::Spawn: {
            bound.add("spawn", e.loc, name);
            if (e.text == "spawn_link" || e.text == "spawn_monitor")
                bound.add("process", e.loc, name);
            if (e.text == "spawn_monitor")
                bound.add("fresh", e.loc, name);
            auto child = context.spawned.find(&e);
            if (child == context.spawned.end())
                body.child->bound.unknown(e.loc, "unresolved process entry");
            else {
                call(body.child, body.child, child->second, e);
                recordCallers(id, child->second);
            }
            break;
        }
        case BuiltinEffect::Unknown:
            bound.unknown(e.loc, "unverified " + name);
            break;
        }
    }

    void expression(size_t id, Vertex* parent, const Node& node) {
        auto& e = *node;
        auto* result = vertex();
        result->users.push_back({parent});
        if (e.valueId)
            bodies[id].expressions.try_emplace(e.valueId, e.type, result);
        if (e.erased || (e.target && e.target->erased())) {
            for (auto& arg : e.args)
                if (arg->preserveEvaluation)
                    expression(id, result, arg);
            return;
        }
        operation(id, result, node);
        // The callee of a reference or a closure body is a separate context.
        if (e.op == Op::Ref || e.op == Op::Lambda)
            return;
        if (e.op == Op::Block) {
            for (auto& item : retainedStatements(e.args))
                expression(id, result, item);
        } else {
            for (size_t i = 0; i < e.args.size(); ++i) {
                if (e.op == Op::Call && e.target && ghost(e.target->sig->inputs.at(i)))
                    continue;
                expression(id, result, e.args[i]);
            }
        }
        clauses(id, result, e.clauses);
    }

    void clauses(size_t id, Vertex* into, const Clauses& rows) {
        for (auto& row : rows) {
            for (auto& pattern : row.patterns)
                expression(id, into, pattern);
            for (auto& guard : row.guards)
                for (auto& test : guard)
                    expression(id, into, test);
            for (auto& statement : retainedStatements(row.body))
                expression(id, into, statement);
        }
    }

public:
    explicit Solver(const EffectGraph& g) : graph(g) {
        for (size_t i = 0; i < graph.contexts.size(); ++i)
            bodies.push_back({vertex(), vertex()});
        for (size_t i = 0; i < bodies.size(); ++i) {
            auto& context = graph.contexts[i];
            auto& body = bodies[i];
            auto& f = *context.function;
            if (!f.erased())
                clauses(i, body.now, context.lambda ? context.lambda->clauses : f.clauses);
        }
        bindLatent();
        solve();
    }

    void verifyPurity() const {
        for (size_t i = 0; i < bodies.size(); ++i) {
            auto& context = graph.contexts[i];
            if (!context.requiresPure)
                continue;
            for (auto& [term, source] : bodies[i].now->bound.terms) {
                auto* operation = source.get();
                while (operation->next)
                    operation = operation->next.get();
                if (auto& param = operation->parameter) {
                    // A free callback variable is a constraint on its owner,
                    // not an assertion that any value of this type is pure.
                    auto required =
                        context.requiresTotal ? CallbackEffect::Total : CallbackEffect::Pure;
                    auto& requirements = param->owner->callbacks->requirements;
                    if (std::ranges::any_of(requirements, [&](const CallbackRequirement& req) {
                            return req.parameter == param->index &&
                                   req.onResult == param->onResult && req.call == operation->loc &&
                                   req.effect >= required;
                        }))
                        continue;
                }
                std::string chain = context.function->name();
                for (auto* step = source.get(); step; step = step->next.get())
                    chain += " -> " + step->operation + " at " + step->loc.str();
                auto reason = "inferred effect " + term + " cannot establish purity";
                auto trace = "\n  effect chain " + chain;
                if (context.called && context.supplied) {
                    auto code = context.requiresTotal ? "E_TOTAL_CALLBACK: " : "E_PURE_CALLBACK: ";
                    fail(context.supplied->loc, code + reason + "\n" + context.called->loc.str() +
                                                    ": callback invoked here" + trace);
                }
                fail(operation->loc, "E_PURE: " + reason + trace);
            }
        }
    }

    void publish(Program& program) const {
        std::map<const Function*, std::shared_ptr<EffectSummary>> summaries;
        for (auto* f : program.order) {
            auto summary = std::make_shared<EffectSummary>();
            summary->iterations = graph.iterations;
            auto& root = bodies.at(graph.roots.at(f));
            for (auto& [path, result] : root.latent) {
                if (path.ends_with(".child") && result->bound.terms.empty() &&
                    !root.latent.at(path.substr(0, path.size() - 6))->bound.terms.contains("spawn"))
                    continue;
                summary->latent[path] = result->bound;
            }
            summaries.emplace(f, std::move(summary));
        }
        for (size_t i = 0; i < bodies.size(); ++i) {
            auto& context = graph.contexts[i];
            auto& summary = *summaries.at(context.function);
            InvocationEffects& invocation =
                i == graph.roots.at(context.function) ? summary : summary.contexts.emplace_back();
            auto& body = bodies[i];
            invocation.lambda = context.lambda ? context.lambda->valueId : 0;
            invocation.now = body.now->bound;
            invocation.child = body.child->bound;
            for (auto& [id, value] : body.expressions)
                invocation.expressions.emplace(id, Computation{value.first, value.second->bound});
        }
        for (auto* f : program.order)
            f->effects = std::move(summaries.at(f));
    }
};
} // namespace

void inferEffects(Program& program, const EffectGraph& graph) {
    Solver solver(graph);
    solver.verifyPurity();
    solver.publish(program);
}

// This projection is also the checked interface. Do not serialize diagnostic
// witnesses, context numbers, temporary value IDs or specialization ordinals.
std::string EffectSummary::normalized() const {
    std::string text = "now=" + now.str();
    for (auto& [path, value] : latent)
        text += " " + path + "=" + value.str();
    return text + " child=" + child.str();
}

std::string dumpEffects(const Function& function) {
    if (!function.effects)
        return {};
    auto& effects = *function.effects;
    std::ostringstream out;
    out << "  effect " << effects.normalized() << '\n';
    auto sources = [&](const std::string& field, const EffectExpr& expr) {
        for (auto& [term, source] : expr.terms) {
            out << "  effect source " << field << " " << term;
            for (auto* step = source.get(); step; step = step->next.get())
                out << " -> " << step->operation << " at " << step->loc.str();
            out << '\n';
        }
    };
    sources("now", effects.now);
    for (auto& [key, value] : effects.latent)
        sources(key, value);
    sources("child", effects.child);
    for (auto& [id, value] : effects.expressions)
        out << "  effect v" << id << " now=" << value.now.str() << '\n';
    out << "  effect analysis contexts=" << effects.contexts.size() + 1
        << " iterations=" << effects.iterations << '\n';
    // The root above always describes the general definition. Concrete
    // invocations report only differing expressions and closure bodies.
    for (size_t i = 0; i < effects.contexts.size(); ++i) {
        auto& ctx = effects.contexts[i];
        out << "  effect context=" << i + 1;
        if (ctx.lambda)
            out << " lambda=v" << ctx.lambda;
        out << " now=" << ctx.now.str();
        if (!ctx.child.terms.empty() || ctx.now.terms.contains("spawn"))
            out << " child=" << ctx.child.str();
        out << '\n';
        for (auto& [id, value] : ctx.expressions) {
            auto root = effects.expressions.find(id);
            if (root == effects.expressions.end() || value.now.str() != root->second.now.str())
                out << "  effect context=" << i + 1 << " v" << id << " now=" << value.now.str()
                    << '\n';
        }
    }
    return out.str();
}
} // namespace ebi
