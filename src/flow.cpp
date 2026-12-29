#include "ebi/flow.hpp"
#include "ebi/contracts.hpp"
#include "ebi/runtime_ir.hpp"

#include <algorithm>
#include <deque>
#include <sstream>

namespace ebi {
namespace {
LogicalRef value(unsigned id) { return {LogicalRef::Value, id}; }
LogicalRef binding(unsigned id) { return {LogicalRef::Binding, id}; }
LogicalRef pending(unsigned id) { return {LogicalRef::Pending, id}; }

// Build backward from normal and exceptional continuations. In particular,
// constructing arguments in reverse here yields left-to-right execution.
class Graph {
    ControlFlow flow;
    const FunctionContract* contract;
    std::map<unsigned, unsigned> definitions;
    std::map<unsigned, LogicalRefs> owners;
    using Id = PointId;

    // An owner can have no further user reads and still be required by a
    // destructor on an exceptional continuation. Keep the anchor until its
    // lexical exit. Immediate full-expression drops end before the next term.
    void discover(const RuntimeNode& x, LogicalRefs& active) {
        if (x->binding) definitions.try_emplace(x->binding, x->valueId);
        if (x->op == Op::Receive && !x->args.empty()) {
            discover(x->args.front(), active);
            auto timeout = active;
            discover(x->args.back(), timeout);
        } else if (x->op == Op::Comprehension) {
            auto nested = active;
            for (size_t j = 1; j < x->args.size(); ++j) discover(x->args[j], nested);
            discover(x->args.front(), nested);
        } else if (x->op == Op::Match || x->op == Op::Generate) {
            // A nested match on the RHS may introduce a variable tested on
            // the LHS. Discover definitions in the same order as execution.
            discover(x->args[1], active);
            discover(x->args[0], active);
        } else if (x->op == Op::Try || x->op == Op::Catch) {
            for (auto& y : x->args) {
                auto nested = active;
                discover(y, nested);
            }
        } else {
            for (auto& y : x->args) discover(y, active);
        }
        if (!active.empty() && (x->maySuspend || x->op == Op::Receive))
            owners.emplace(x->valueId, active);
        if (!x->clauses.empty()) {
            if (x->op == Op::Lambda) discover(x->clauses, {});
            else discover(x->clauses, active);
        }
        for (auto& phi : x->merges) definitions.try_emplace(phi.binding, x->valueId);
        if (!contract) return;
        auto keep = [&](const auto& cleanups) {
            auto it = cleanups.find(x->valueId);
            if (it != cleanups.end() && std::ranges::any_of(it->second, [](const Cleanup& c) {
                    return !c.immediate;
                })) active.insert(value(x->valueId));
        };
        keep(contract->cleanups);
        keep(contract->boundCleanups);
    }
    void discover(const RuntimeClauses& rows, const LogicalRefs& outer) {
        for (auto& c : rows) {
            auto active = outer;
            for (auto& p : c.patterns) discover(p, active);
            for (auto& sequence : c.guards)
                for (auto& g : sequence) discover(g, active);
            for (auto& x : c.body) discover(x, active);
        }
    }
    Id add(Step step, const Loc& loc, unsigned id = 0) {
        Id i = static_cast<Id>(flow.points.size());
        flow.points.push_back({step, loc, id});
        return i;
    }
    Id add(Step step, const RuntimeNode& x) { return add(step, x->loc, x->valueId); }
    FlowPoint& point(Id i) { return flow.points.at(i); }
    void edge(Id i, Edge kind, Id dest) { point(i).edges.push_back({kind, dest}); }
    void uses(Id i, const RuntimeNode& x) { point(i).reads.insert(value(x->valueId)); }
    void defines(Id i, const RuntimeNode& x) { point(i).writes.insert(value(x->valueId)); }
    void pattern(Id i, const RuntimeNode& p) {
        if (p->binding) {
            // In {X,X} the second occurrence compares against the first
            // field. Only an X bound before this match is a live input.
            auto ref = binding(p->binding);
            auto& match = point(i);
            if (definitions.at(p->binding) == p->valueId) {
                match.writes.insert(ref);
                match.reads.erase(ref);
            } else if (!match.writes.contains(ref)) {
                match.reads.insert(ref);
            }
        }
        if (contract && contract->cleanups.contains(p->valueId)) defines(i, p);
        for (auto& arg : p->args) pattern(i, arg);
    }

    Id result(const RuntimeNode& x, const RuntimeNode& from, Id next) {
        auto i = add(Step::Result, x);
        uses(i, from);
        defines(i, x);
        edge(i, Edge::Next, next);
        return i;
    }
    Id sequence(const RuntimeNodes& xs, Id next, Id failure, bool discardLast = false) {
        for (size_t j = xs.size(); j-- > 0;) {
            if (discardLast || j + 1 < xs.size()) {
                auto drop = add(Step::Discard, xs[j]);
                uses(drop, xs[j]);
                edge(drop, Edge::Next, next);
                next = drop;
            }
            next = expr(xs[j], next, failure);
        }
        return next;
    }
    Id guards(const RuntimeClause& row, Id body, Id fallback, Id failure) {
        if (row.guards.empty()) return body;
        // Only a normal false result tries the next sequence or clause.
        // Exceptions use the same enclosing handler as the selected body.
        for (auto it = row.guards.rbegin(); it != row.guards.rend(); ++it) {
            auto next = body;
            for (auto g = it->rbegin(); g != it->rend(); ++g) {
                auto test = add(Step::Test, *g);
                uses(test, *g);
                edge(test, Edge::Yes, next);
                edge(test, Edge::No, fallback);
                next = expr(*g, test, failure);
            }
            fallback = next;
        }
        return fallback;
    }

    Id clauses(const RuntimeClauses& rows, const RuntimeNode& target, const RuntimeNode& input,
               Id next, Id failure, Id unmatched) {
        for (size_t j = rows.size(); j-- > 0;) {
            const auto& row = rows[j];
            auto exit = target ? result(target, row.body.back(), next)
                               : add(Step::Return, row.body.back());
            if (target) {
                for (auto& phi : target->merges)
                    if (auto it = phi.inputs.find(j); it != phi.inputs.end()) {
                        point(exit).reads.insert(binding(it->second));
                        point(exit).writes.insert(binding(phi.binding));
                    }
            } else {
                uses(exit, row.body.back());
            }
            auto body = sequence(row.body, exit, failure);
            auto success = guards(row, body, unmatched, failure);
            if (row.patterns.empty()) {
                unmatched = success;
                continue;
            }
            auto test = add(Step::Match, row.patterns.front());
            if (input) uses(test, input);
            for (auto& p : row.patterns) pattern(test, p);
            edge(test, Edge::Success, success);
            edge(test, Edge::Failure, unmatched);
            unmatched = test;
        }
        return unmatched;
    }

    void function(const Loc& loc, const RuntimeClauses& rows, unsigned lambda = 0) {
        auto entry = add(Step::Entry, loc, lambda);
        flow.entries.push_back(entry);
        auto unwind = add(Step::Unwind, loc, lambda);
        auto start = clauses(rows, {}, {}, 0, unwind, unwind);
        edge(entry, Edge::Next, start);
    }

    Id shortCircuit(const RuntimeNode& x, Id next, Id failure) {
        const auto& lhs = x->args[0];
        const auto& rhs = x->args[1];
        auto skip = result(x, lhs, next);
        auto right = expr(rhs, result(x, rhs, next), failure);
        auto test = add(Step::Test, x);
        uses(test, lhs);
        edge(test, Edge::Yes, x->text == "andalso" ? right : skip);
        edge(test, Edge::No, x->text == "andalso" ? skip : right);
        edge(test, Edge::Exception, failure);
        return expr(lhs, test, failure);
    }

    Id protectedBody(const RuntimeNode& x, Id next, Id failure) {
        const auto& xs = x->args;
        auto normal = next;
        auto exceptional = failure;
        if (xs.size() == 3) {
            // Both exits run the same after body. Only successful completion
            // resumes the saved outcome. A new exception replaces that outcome.
            auto resume = add(Step::Resume, x);
            auto saved = pending(x->valueId);
            point(resume).reads.insert(saved);
            defines(resume, x);
            edge(resume, Edge::Deliver, next);
            edge(resume, Edge::Rethrow, failure);
            auto after = sequence(xs[2]->args, resume, failure, true);
            normal = add(Step::Pending, x);
            exceptional = add(Step::Pending, x);
            uses(normal, x);
            point(normal).writes.insert(saved);
            point(exceptional).writes.insert(saved);
            edge(normal, Edge::Success, after);
            edge(exceptional, Edge::Exception, after);
        }
        auto caught = exceptional;
        if (!xs[1]->clauses.empty()) {
            auto handler = clauses(xs[1]->clauses, x, {}, normal, exceptional, exceptional);
            caught = add(Step::Handle, xs[1]);
            edge(caught, Edge::Next, handler);
        }
        // 'of' arms are outside the handler of this try expression.
        auto ok = x->clauses.empty() ? result(x, xs[0], normal)
            : clauses(x->clauses, x, xs[0], normal, exceptional, exceptional);
        return expr(xs[0], ok, caught);
    }

    Id receive(const RuntimeNode& x, Id next, Id failure) {
        auto wait = add(Step::Receive, x);
        point(wait).suspend = true;
        if (!x->clauses.empty()) {
            auto candidate = clauses(x->clauses, x, {}, next, failure, wait);
            edge(wait, Edge::Message, candidate);
        }
        // Registration can fail before a receive parks, even without a
        // timeout. Earlier suspensions must retain the handler's inputs.
        edge(wait, Edge::Exception, failure);
        if (x->args.empty()) return wait;
        const auto& limit = x->args[0];
        const auto& timeout = x->args[1];
        uses(wait, limit);
        auto expire = expr(timeout, result(x, timeout, next), failure);
        edge(wait, Edge::Timeout, expire);
        // A skipped message never re-evaluates the timeout expression.
        return expr(limit, wait, failure);
    }

    Id qualifiers(const RuntimeNode& x, size_t n, Id next, Id failure) {
        if (n == x->args.size()) {
            auto put = add(Step::Append, x);
            uses(put, x->args[0]);
            edge(put, Edge::Next, next);
            edge(put, Edge::Exception, failure);
            return expr(x->args[0], put, failure);
        }
        const auto& q = x->args[n];
        if (q->op == Op::Generate) {
            auto loop = add(Step::Iterate, q);
            uses(loop, q->args[1]);
            auto match = add(Step::Match, q->args[0]);
            pattern(match, q->args[0]);
            auto inner = qualifiers(x, n + 1, loop, failure);
            edge(match, Edge::Success, inner);
            edge(match, Edge::Failure, loop);
            edge(loop, Edge::More, match);
            edge(loop, Edge::Done, next);
            edge(loop, Edge::Exception, failure);
            return expr(q->args[1], loop, failure);
        }
        auto test = add(Step::Test, q);
        uses(test, q);
        auto inner = qualifiers(x, n + 1, next, failure);
        edge(test, Edge::Yes, inner);
        edge(test, Edge::No, next);
        return expr(q, test, failure);
    }

    Id expr(const RuntimeNode& x, Id next, Id failure) {
        auto& args = x->args;
        switch (x->op) {
        case Op::Case: {
            auto start = clauses(x->clauses, x, args[0], next, failure, failure);
            return expr(args[0], start, failure);
        }
        case Op::If: return clauses(x->clauses, x, {}, next, failure, failure);
        case Op::Try: return protectedBody(x, next, failure);
        case Op::Receive: return receive(x, next, failure);
        case Op::Catch: {
            auto caught = add(Step::Handle, x);
            defines(caught, x);
            edge(caught, Edge::Next, next);
            return expr(args[0], result(x, args[0], next), caught);
        }
        case Op::Block:
            if (!args.empty()) return sequence(args, result(x, args.back(), next), failure);
            break;
        case Op::Match: {
            auto test = add(Step::Match, x);
            uses(test, args[1]);
            pattern(test, args[0]);
            defines(test, x);
            edge(test, Edge::Success, next);
            edge(test, Edge::Failure, failure);
            return expr(args[1], test, failure);
        }
        case Op::Comprehension: {
            auto done = add(Step::Result, x);
            defines(done, x);
            edge(done, Edge::Next, next);
            return qualifiers(x, 1, done, failure);
        }
        case Op::BinaryOp:
            if (x->text == "orelse" || x->text == "andalso") return shortCircuit(x, next, failure);
            break;
        case Op::Lambda: function(x->loc, x->clauses, x->valueId); break;
        default: break;
        }
        auto i = add(x->yields() ? Step::Yield : Step::Evaluate, x);
        defines(i, x);
        if (x->binding) point(i).reads.insert(binding(x->binding));
        for (auto b : x->captures) point(i).reads.insert(binding(b));
        point(i).suspend = x->maySuspend;
        point(i).tail = x->tail;
        if (!x->type || x->type->kind != K::Bottom) edge(i, x->maySuspend ? Edge::Resume : Edge::Next, next);
        if (x->mayThrow) edge(i, Edge::Exception, failure);
        if (x->op != Op::Ref) {
            for (auto& arg : args) uses(i, arg);
            for (auto it = args.rbegin(); it != args.rend(); ++it) i = expr(*it, i, failure);
        }
        return i;
    }

    void liveness() {
        auto live = flow.liveIn();
        for (Id i = 0; i < flow.points.size(); ++i) {
            if (!point(i).suspend) continue;
            if (auto it = owners.find(point(i).value); it != owners.end())
                live[i].insert(it->second.begin(), it->second.end());
            flow.live.emplace(i, std::move(live[i]));
        }
    }

public:
    explicit Graph(const RuntimeFunction& f) : contract(f.contract.get()) {
        discover(f.clauses, {});
        function(f.loc, f.clauses);
        liveness();
    }
    ControlFlow take() { return std::move(flow); }
};

std::string refs(const LogicalRefs& names) {
    std::ostringstream out;
    bool first = true;
    for (auto ref : names) {
        if (!first) out << ',';
        first = false;
        out << (ref.kind == LogicalRef::Binding ? 'b' : ref.kind == LogicalRef::Pending ? 'p' : 'v') << ref.id;
    }
    return out.str();
}
} // namespace

std::shared_ptr<const ControlFlow> controlFlow(const RuntimeFunction& function) {
    return std::make_shared<const ControlFlow>(Graph(function).take());
}

// Liveness is a backward fixed point over normal *and* exceptional edges.
// Earlier operands are read by their parent and so remain present while
// evaluating later operands. A saved exception/result also crosses after.
std::vector<LogicalRefs> ControlFlow::liveIn() const {
    std::vector<std::vector<PointId>> previous(points.size());
    std::vector<LogicalRefs> inputs(points.size());
    std::deque<PointId> work;
    std::vector<bool> queued(points.size(), true);
    for (PointId i = 0; i < points.size(); ++i) {
        work.push_back(i);
        for (const auto& dst : points[i].edges) previous.at(dst.destination).push_back(i);
    }
    while (!work.empty()) {
        auto i = work.front();
        work.pop_front();
        queued[i] = false;
        const auto& p = points[i];
        auto n = inputs[i].size();
        inputs[i].insert(p.reads.begin(), p.reads.end());
        for (const auto& dst : p.edges)
            for (auto ref : inputs[dst.destination])
                if (!p.writes.contains(ref)) inputs[i].insert(ref);
        if (n == inputs[i].size()) continue;
        for (auto pred : previous[i])
            if (!queued[pred]) {
                queued[pred] = true;
                work.push_back(pred);
            }
    }
    return inputs;
}

std::string ControlFlow::dump() const {
    constexpr std::string_view steps[] = {"entry", "return", "unwind", "eval", "match", "test",
        "result", "discard", "handle", "pending", "resume", "receive", "yield", "iterate", "append"};
    constexpr std::string_view kinds[] = {"next", "success", "failure", "yes", "no", "exception",
        "resume", "message", "timeout", "more", "done", "deliver", "rethrow"};
    static_assert(std::size(steps) == static_cast<size_t>(Step::Append) + 1);
    static_assert(std::size(kinds) == static_cast<size_t>(Edge::Rethrow) + 1);
    std::ostringstream out;
    for (PointId i = 0; i < points.size(); ++i) {
        const auto& p = points[i];
        out << "    flow " << i << " " << steps[static_cast<size_t>(p.step)];
        if (p.value) out << " v" << p.value;
        if (!p.reads.empty()) out << " read=[" << refs(p.reads) << "]";
        if (!p.writes.empty()) out << " write=[" << refs(p.writes) << "]";
        if (p.tail) out << " tail";
        if (auto it = live.find(i); it != live.end()) out << " live=[" << refs(it->second) << "]";
        for (auto& e : p.edges)
            out << " " << kinds[static_cast<size_t>(e.kind)] << "=" << e.destination;
        out << '\n';
    }
    return out.str();
}
} // namespace ebi
