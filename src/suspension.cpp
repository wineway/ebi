#include "ebi/suspension.hpp"
#include "ebi/contracts.hpp"
#include "ebi/flow.hpp"
#include "ebi/numbers.hpp"

#include <algorithm>
#include <deque>
#include <limits>

namespace ebi {
namespace {
using Id = SuspensionMap::key_type;

std::string qualified(const Id& id) {
    return id.first + ":" + label(id.second);
}

struct Call {
    Id target;
    Loc loc;
    std::string context;
};

struct Body {
    SuspensionSummary summary{true, 1};
    std::vector<Call> calls;
    size_t pending{};
    std::optional<size_t> firstLocal;
    SuspensionFacts::Countdown countdown;

    void unbounded(const Loc& loc, const std::string& reason) {
        if (!summary.work)
            return;
        summary.work.reset();
        if (summary.noSuspend) {
            summary.reason = reason;
            summary.location = loc;
        }
    }

    void add(const Loc& loc, uint64_t amount = 1) {
        if (!summary.work)
            return;
        if (amount > std::numeric_limits<uint64_t>::max() - *summary.work)
            unbounded(loc, "logical work bound overflow");
        else
            *summary.work += amount;
    }

    void repeat() {
        if (!countdown.tail || !summary.work)
            return;
        if (*summary.work > std::numeric_limits<uint64_t>::max() / countdown.iterations)
            unbounded(countdown.tail->loc, "logical work bound overflow");
        else
            *summary.work *= countdown.iterations;
    }

    void suspend(const Loc& loc, const std::string& reason) {
        if (summary.noSuspend) {
            firstLocal = calls.size();
            summary.noSuspend = false;
            summary.reason = reason;
            summary.location = loc;
        }
    }
};
using Bodies = std::map<Id, Body>;

// Only skip operations already disconnected in the checked runtime CFG.
// A callee may be unreachable even though some of its argument evaluations
// still execute. Do not prune a whole subtree from the parent's reachability.
std::set<unsigned> unreachable(const ControlFlow& graph) {
    if (graph.entries.empty())
        return {};
    std::vector<bool> seen(graph.points.size());
    std::vector<PointId> work{graph.entries.front()};
    while (!work.empty()) {
        auto point = work.back();
        work.pop_back();
        if (seen.at(point))
            continue;
        seen[point] = true;
        for (auto& edge : graph.points[point].edges)
            work.push_back(edge.destination);
    }
    std::set<unsigned> dead;
    for (size_t i = 0; i < graph.points.size(); ++i) {
        auto& p = graph.points[i];
        if (!seen[i] && p.value &&
            (p.step == Step::Evaluate || p.step == Step::Receive || p.step == Step::Yield))
            dead.insert(p.value);
    }
    return dead;
}

bool fixedScalar(const Ty& input) {
    if (!input)
        return false;
    auto t = base(input);
    if (t->kind == K::Union)
        return std::ranges::all_of(t->args, fixedScalar);
    if (t->kind == K::Float || t->kind == K::Literal || t->kind == K::Atom ||
        t->kind == K::Bottom || t->kind == K::Nil)
        return true;
    auto lo = lower(t), hi = upper(t);
    return lo && hi && mpz_sizeinbase(lo->get_mpz_t(), 2) <= 128 &&
           mpz_sizeinbase(hi->get_mpz_t(), 2) <= 128;
}

bool boundedOperation(const RuntimeExpr& e) {
    auto fixed = [](const RuntimeNode& x) {
        return fixedScalar(x->type);
    };
    if (e.op == Op::Unary)
        return (e.text == "+" || e.text == "-" || e.text == "bnot" || e.text == "not") &&
               fixedScalar(e.type) && std::ranges::all_of(e.args, fixed);
    if (e.text == "andalso" || e.text == "orelse" || e.text == "and" || e.text == "or" ||
        e.text == "xor")
        return true;
    static const std::set<std::string> comparisons{"==", "=:=", "/=", "=/=", "<", "=<", ">", ">="};
    if (comparisons.contains(e.text)) {
        // Integer comparisons against a fixed-width value inspect at most
        // that many limbs. A differing magnitude length already decides.
        if (std::ranges::all_of(e.args, fixed))
            return true;
        return std::ranges::any_of(e.args, fixed) &&
               std::ranges::all_of(e.args, [](const RuntimeNode& arg) {
                   return arg->type && simpleInt(base(arg->type));
               });
    }
    static const std::set<std::string> arithmetic{"+",    "-",   "*",    "/",   "div", "rem",
                                                  "band", "bor", "bxor", "bsl", "bsr"};
    return arithmetic.contains(e.text) && fixedScalar(e.type) && std::ranges::all_of(e.args, fixed);
}

// An opted-in target promises that the checked, fixed local representation
// can be accessed directly. Slices, heap arrays and dynamic lengths still
// need their own storage, lifetime and helper-path verification.
Ty fixedArray(const Ty& t) {
    if (!modeType(t) || t->name != "local")
        return {};
    auto array = base(t);
    if (array->kind != K::Name || array->module != "ebi" || array->name != "array" ||
        array->args.size() != 2 || array->args.front()->kind != K::Integer)
        return {};
    auto& item = array->args.back();
    auto count = lower(array->args.front());
    if (!count || *count < 0 || !count->fits_ulong_p() || item->module != "ebi" ||
        !machineName(item->name) || (item->kind != K::Range && item->kind != K::Float))
        return {};
    return array;
}

bool directStores(const RuntimeExpr& e) {
    if (e.op != Op::Call || e.target || !e.stack || e.module != "ebi_array" ||
        e.text != "from_tuple" || e.args.size() != 1)
        return false;
    auto& fields = e.args.front();
    auto array = fixedArray(e.type);
    return array && fields->op == Op::Tuple && !fields->stack &&
           *lower(array->args.front()) == fields->args.size() &&
           std::ranges::all_of(fields->args, [&](const RuntimeNode& field) {
               return field->type && subtype(field->type, array->args.back());
           });
}

bool directLoad(const RuntimeExpr& e) {
    if (e.module != "ebi_array" || e.args.empty())
        return false;
    auto array = fixedArray(e.args.front()->type);
    if (!array)
        return false;
    if (e.text == "length" && e.args.size() == 1)
        return true;
    if (e.text != "get" || e.args.size() != 2 || !e.args.back()->type)
        return false;
    auto index = base(e.args.back()->type);
    auto lo = lower(index), hi = upper(index);
    return lo && hi && *lo >= 0 && *hi < *lower(array->args.front());
}

// Logical work counts one entry per invocation, every clause and guard
// conjunction, and every retained expression and pattern. Sum all alternatives
// (including exceptions) and each occurrence of a direct call. This deliberately
// overcounts branches. Dynamic loops must prove a bound separately.
class Scan {
    Body& body;
    const Id& owner;
    const Bodies& targets;
    const SuspensionFacts& facts;
    const RuntimeFunction* function{};

    bool known(const SuspensionFacts::Sites& sites, const RuntimeExpr& e) const {
        auto it = sites.find(function);
        return it != sites.end() && it->second.contains(&e);
    }

    std::map<unsigned, Loc> locations;
    std::set<unsigned> skipped;
    std::set<unsigned> bindings;

    void unknown(const Loc& loc, const std::string& reason) {
        body.suspend(loc, reason);
        body.unbounded(loc, reason);
    }

    void call(const RuntimeExpr& e, const std::string& context, bool stores) {
        // A resolved declaration wins over a builtin with the same spelling.
        if (e.target) {
            Id id{e.target->module, e.target->key};
            if (e.target->external)
                unknown(e.loc, context + "external call " + qualified(id));
            else if (!targets.contains(id))
                unknown(e.loc, context + "missing target " + qualified(id));
            else if (auto it = facts.countdowns.find(function);
                     it != facts.countdowns.end() && it->second.tail == &e &&
                     it->second.iterations && e.tail && id == owner && !body.countdown.tail)
                // The operands and the tail expression were charged above.
                // Only this exact self edge becomes a repetition. Another
                // recursive edge leaves the work bound unknown as before.
                body.countdown = it->second;
            else
                body.calls.push_back({id, e.loc, context + (e.tail ? "tail " : "")});
            return;
        }
        Key key{e.text, static_cast<int>(e.args.size())};
        if (e.module.empty() || e.module == "erlang") {
            static const std::set<Key> intrinsics{
                {"is_integer", 1}, {"is_float", 1},     {"is_number", 1},   {"is_atom", 1},
                {"is_boolean", 1}, {"is_pid", 1},       {"is_port", 1},     {"is_reference", 1},
                {"is_binary", 1},  {"is_bitstring", 1}, {"is_function", 1}, {"is_tuple", 1},
                {"is_map", 1},     {"is_list", 1},      {"tuple_size", 1},  {"map_size", 1},
                {"element", 2}};
            if (intrinsics.contains(key))
                return;
            if ((key == Key{"abs", 1} || key == Key{"max", 2} || key == Key{"min", 2}) &&
                fixedScalar(e.type) && std::ranges::all_of(e.args, [](const RuntimeNode& x) {
                    return fixedScalar(x->type);
                }))
                return;
            if (key == Key{"error", 1} && !e.stack && !e.gc && e.type &&
                e.type->kind == K::Bottom && e.args.front()->op == Op::Atom &&
                known(facts.directErrors, e))
                return;
            if (key == Key{"yield", 0}) {
                // A yield separates two turns on the same system fiber.
                body.suspend(e.loc, context + "erlang:yield/0");
                return;
            }
        }
        if (facts.fixedArrayLoads && directLoad(e))
            return;
        if (stores) {
            body.add(*e.stack, e.args.front()->args.size());
            return;
        }
        if (e.stack && e.module == "ebi_array" && key == Key{"fill", 2}) {
            auto array = fixedArray(e.type);
            if (array && equal(e.args.front()->type, array->args.front()) && e.args.back()->type &&
                subtype(e.args.back()->type, array->args.back())) {
                body.add(*e.stack, lower(array->args.front())->get_ui());
                return;
            }
        }
        if (e.stack && e.module == "ebi_mem" && key == Key{"buffer", 1}) {
            auto size = e.args.front()->type;
            if (size && size->kind == K::Integer) {
                mpz_class count(size->name);
                if (count >= 0 && count.fits_ulong_p()) {
                    body.add(*e.stack, count.get_ui());
                    return;
                }
            }
        }
        auto name = e.module.empty() ? label(key) : e.module + ":" + label(key);
        unknown(e.loc, context + "unknown call or runtime slow path " + name);
    }

    void term(const RuntimeExpr& e, const std::string& context, bool pattern = false,
              bool directTuple = false) {
        locations.emplace(e.valueId, e.loc);
        body.add(e.loc);
        if (e.stack)
            body.add(*e.stack); // logical reservation, in addition to construction
        if (e.op == Op::Match && e.args.size() == 2) {
            term(*e.args[1], context);
            term(*e.args[0], context, true);
            return;
        }
        if (e.op == Op::Try && e.args.size() >= 2) {
            term(*e.args[0], context);
            clauses(e.clauses, context);
            term(*e.args[1], context + "catch ");
            if (e.args.size() == 3)
                term(*e.args[2], context + "after ");
            return;
        }
        if (e.op == Op::Receive) {
            if (!e.args.empty())
                term(*e.args.front(), context);
            if (!skipped.contains(e.valueId))
                unknown(e.loc, context + "receive may wait");
            clauses(e.clauses, context);
            if (e.args.size() == 2)
                term(*e.args.back(), context + "timeout ");
            return;
        }
        if (e.maySuspend && e.op != Op::Receive && e.op != Op::Call && e.op != Op::Apply &&
            !skipped.contains(e.valueId))
            unknown(e.loc, context + "unverified suspension point");
        if (e.op == Op::Ref)
            return; // a literal reference does not execute its target
        bool stores = facts.stackArrayTupleStores && directStores(e);
        for (auto& arg : e.args)
            term(*arg, context, pattern, stores);
        if (e.op != Op::Lambda)
            clauses(e.clauses, context);
        if (skipped.contains(e.valueId))
            return;
        switch (e.op) {
        case Op::Var:
            if (pattern && e.binding && !bindings.insert(e.binding).second && !fixedScalar(e.type))
                unknown(e.loc, context + "unbounded pattern comparison");
            break;
        case Op::Int:
        case Op::Float:
        case Op::Atom:
        case Op::Nil:
        case Op::Block:
        case Op::Case:
        case Op::If:
        case Op::Catch:
        case Op::Receive:
        case Op::Ref:
        case Op::Field:
        case Op::Segment:
            break;
        case Op::String:
            body.add(e.loc, e.text.size());
            break;
        case Op::Unary:
        case Op::BinaryOp:
            if (!boundedOperation(e))
                unknown(e.loc, context + "unverified operator slow path " + e.text);
            break;
        case Op::Call:
            call(e, context, stores);
            break;
        case Op::Apply:
            unknown(e.loc, context + "indirect callback application");
            break;
        case Op::Tuple:
            if (!pattern && !directTuple && !e.stack && !e.args.empty()) {
                // Operands, including exceptional paths, were scanned above.
                if (!e.gc && e.type && e.type->kind == K::Product && e.type->layout &&
                    e.type->name.starts_with('#') && known(facts.fixedRecords, e))
                    body.add(e.loc, e.args.size() - 1);
                else if (!e.gc && e.type && e.type->kind == K::Product && !e.type->layout &&
                         !e.type->name.starts_with('#') && known(facts.fixedTuples, e))
                    body.add(e.loc, e.args.size());
                else
                    unknown(e.loc, context + "tuple allocation slow path");
            }
            break;
        case Op::Lambda:
            unknown(e.loc, context + "closure allocation slow path");
            break;
        case Op::Cons:
        case Op::Map:
        case Op::Binary:
            if (!pattern || e.op != Op::Cons)
                unknown(e.loc, context + "aggregate allocation or matching slow path");
            break;
        case Op::Generate:
        case Op::Comprehension:
            unknown(e.loc, context + "iteration or allocation slow path");
            break;
        case Op::Match:
        case Op::Try:
            unknown(e.loc, context + "unknown control form");
            break;
        }
    }

    void clauses(const RuntimeClauses& rows, const std::string& context) {
        for (auto& row : rows) {
            body.add(row.loc);
            for (auto& p : row.patterns)
                term(*p, context, true);
            for (auto& guard : row.guards) {
                body.add(row.loc);
                for (auto& g : guard)
                    term(*g, context + "guard ");
            }
            for (auto& expr : row.body)
                term(*expr, context);
        }
    }

public:
    Scan(Body& result, const Id& id, const Bodies& index, const SuspensionFacts& targetFacts)
        : body(result), owner(id), targets(index), facts(targetFacts) {}

    void run(const RuntimeFunction& f) {
        function = &f;
        if (f.clauses.empty())
            unknown(f.loc, "missing implementation");
        if (f.flow)
            skipped = unreachable(*f.flow);
        clauses(f.clauses, {});
        if (auto& c = f.contract) {
            for (auto plans :
                 {&c->cleanups, &c->boundCleanups, &c->argumentCleanups, &c->pendingCleanups})
                for (auto& [id, actions] : *plans)
                    if (!actions.empty())
                        unknown(locations.contains(id) ? locations.at(id) : f.loc,
                                "resource cleanup slow path");
            if (!c->forwardDrops.empty())
                unknown(f.loc, "forwarded resource cleanup slow path");
            if (c->validateResult)
                unknown(f.loc, "unchecked result validation slow path");
        }
        body.pending = body.calls.size();
    }
};

// A later local allocation must not mask an earlier blocking call. Follow
// blocked callees in evaluation order, ignoring repeated edges in a cycle.
// Keep the terminal source site, not the enclosing wrapper declaration.
void explain(const Bodies& bodies, const Id& root, SuspensionSummary& summary) {
    struct Frame {
        const Body* body;
        size_t next{}, prefix{};
    };
    std::string path = qualified(root) + " -> ";
    std::set<Id> seen{root};
    std::vector<Frame> stack{{&bodies.at(root)}};
    while (!stack.empty()) {
        auto& frame = stack.back();
        auto& b = *frame.body;
        if (frame.next == b.firstLocal.value_or(b.calls.size())) {
            if (b.firstLocal) {
                summary.reason = path + b.summary.reason;
                summary.location = b.summary.location;
                return;
            }
            path.resize(frame.prefix);
            stack.pop_back();
            continue;
        }
        auto& edge = b.calls[frame.next++];
        auto& target = bodies.at(edge.target);
        if (target.summary.noSuspend || !seen.insert(edge.target).second)
            continue;
        stack.push_back({&target, 0, path.size()});
        path += edge.context + qualified(edge.target) + " -> ";
    }
}

void recursion(const Bodies& bodies, const Id& root, SuspensionSummary& summary) {
    std::set<Id> seen{root};
    auto b = &bodies.at(root);
    summary.work.reset();
    summary.reason = qualified(root);
    for (;;) {
        auto edge = std::ranges::find_if(
            b->calls, [&](const Call& call) { return bodies.at(call.target).pending != 0; });
        summary.reason += " -> " + edge->context + qualified(edge->target);
        if (!seen.insert(edge->target).second) {
            summary.reason += " -> recursive work bound unknown";
            summary.location = edge->loc;
            return;
        }
        b = &bodies.at(edge->target);
    }
}
} // namespace

SuspensionMap analyzeSuspension(const RuntimeProgram& program) {
    return analyzeSuspension(program, {});
}

SuspensionMap analyzeSuspension(const RuntimeProgram& program, const SuspensionFacts& facts) {
    Bodies bodies;
    for (auto& module : program.modules)
        for (auto& f : module.functions)
            if (!bodies.try_emplace({module.name, f.key}).second)
                fail(f.loc, "duplicate runtime identity " + qualified({module.name, f.key}));
    std::map<Id, std::vector<std::pair<Id, const Call*>>> callers;
    std::deque<Id> blocked, ready;
    for (auto& module : program.modules)
        for (auto& f : module.functions) {
            Id id{module.name, f.key};
            auto& b = bodies.at(id);
            Scan(b, id, bodies, facts).run(f);
            for (auto& call : b.calls)
                callers[call.target].emplace_back(id, &call);
            if (!b.summary.noSuspend)
                blocked.push_back(id);
            if (!b.pending)
                ready.push_back(id);
        }

    // Propagate suspension backwards. Recursion by itself cannot
    // introduce a suspension. One unknown site blocks its entire caller SCC.
    while (!blocked.empty()) {
        auto id = blocked.front();
        blocked.pop_front();
        for (auto& [parent, _] : callers[id]) {
            auto& caller = bodies.at(parent);
            if (!caller.summary.noSuspend)
                continue;
            caller.summary.noSuspend = false;
            blocked.push_back(parent);
        }
    }

    // Acyclic costs fold once per *call site*, including duplicate targets.
    // The residual graph consists of cycles and their transitive callers.
    while (!ready.empty()) {
        auto id = ready.front();
        ready.pop_front();
        // Charge all child sites, exits and cleanup for every possible turn,
        // including the base case. This cannot establish noSuspend.
        auto& body = bodies.at(id);
        body.repeat();
        auto& child = body.summary;
        for (auto& [parent, site] : callers[id]) {
            auto& caller = bodies.at(parent);
            if (child.work)
                caller.add(site->loc, *child.work);
            else
                caller.unbounded(child.location,
                                 site->context + qualified(id) + " -> " + child.reason);
            if (!--caller.pending)
                ready.push_back(parent);
        }
    }
    SuspensionMap result;
    for (auto& [id, b] : bodies) {
        auto& summary = result.emplace(id, b.summary).first->second;
        if (b.pending)
            summary.work.reset();
        if (!summary.noSuspend)
            explain(bodies, id, summary);
        else if (b.pending)
            recursion(bodies, id, summary);
        else if (!summary.reason.empty())
            summary.reason = qualified(id) + " -> " + summary.reason;
    }
    return result;
}
} // namespace ebi
