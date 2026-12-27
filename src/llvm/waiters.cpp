#include "ebi/flow.hpp"
#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {
namespace {
// Follow every edge twice at most, distinguishing paths on which execution
// has already returned to the host. A receive may complete immediately.
// Only the successful resume edge of an explicit yield guarantees a break
// in the machine call chain. Its exception edge does not.
std::set<unsigned> afterYield(const RuntimeFunction& fn) {
    if (!fn.flow || std::ranges::none_of(fn.flow->points, [](const auto& point) {
            return point.step == Step::Yield;
        }))
        return {};
    const auto& graph = *fn.flow;
    std::vector<unsigned> visited(graph.points.size());
    std::vector<std::pair<PointId, bool>> work;
    for (auto entry : graph.entries)
        work.emplace_back(entry, false);
    std::set<unsigned> before, after;
    while (!work.empty()) {
        auto [id, yielded] = work.back();
        work.pop_back();
        const auto mask = 1u << yielded;
        if (visited.at(id) & mask)
            continue;
        visited[id] |= mask;
        const auto& point = graph.points[id];
        if (point.step == Step::Evaluate && point.tail)
            (yielded ? after : before).insert(point.value);
        for (const auto& edge : point.edges)
            work.emplace_back(edge.destination,
                              yielded || (point.step == Step::Yield && edge.kind == Edge::Resume));
    }
    for (auto id : before)
        after.erase(id);
    return after;
}
} // namespace

// A call can enter a receive through any number of ordinary wrappers. Mark
// every caller before lowering so no ordinary call can consume Waiting as
// an error, unwind live storage, or expose a pointer into a native frame.
void Emitter::findWaiters() {
    struct Edge {
        KeyedFunction target;
        Loc loc;
        bool resumed;
    };
    std::map<KeyedFunction, std::vector<Edge>> calls;
    std::map<KeyedFunction, std::vector<KeyedFunction>> reverse;
    std::vector<KeyedFunction> queue;
    for (const auto& [id, fn] : definitions) {
        auto interrupted = afterYield(fn.source);
        if (mayParkHere(fn.source)) {
            waiters.insert(id);
            queue.push_back(id);
        }
        std::vector<const RuntimeExpr*> work;
        auto visit = [&](const RuntimeNodes& nodes) {
            for (const auto& n : nodes)
                work.push_back(n.get());
        };
        auto branches = [&](const RuntimeClauses& clauses) {
            for (const auto& clause : clauses) {
                visit(clause.patterns);
                for (const auto& guard : clause.guards)
                    visit(guard);
                visit(clause.body);
            }
        };
        branches(fn.source.clauses);
        while (!work.empty()) {
            auto* node = work.back();
            work.pop_back();
            if (node->op == Op::Call && node->target && !node->target->external) {
                KeyedFunction to{node->target->module, node->target->key};
                calls[id].push_back(
                    {to, node->loc, node->tail && interrupted.contains(node->valueId)});
                reverse[to].push_back(id);
            }
            visit(node->args);
            branches(node->clauses);
        }
    }
    for (size_t i = 0; i < queue.size(); ++i)
        for (const auto& caller : reverse[queue[i]])
            if (waiters.insert(caller).second)
                queue.push_back(caller);

    // Removing transfers that must follow a successful yield must leave a
    // DAG. Otherwise some cycle can run forever on one worker's call stack.
    auto postorder = [&](bool sameTurn) {
        enum class Mark { Unseen, Active, Done };
        std::map<KeyedFunction, Mark> marks;
        std::vector<KeyedFunction> order;
        for (const auto& root : waiters) {
            if (marks[root] == Mark::Done)
                continue;
            std::vector<std::pair<KeyedFunction, size_t>> path{{root, 0}};
            while (!path.empty()) {
                auto& [from, index] = path.back();
                auto& edges = calls[from];
                marks[from] = Mark::Active;
                if (index == edges.size()) {
                    marks[from] = Mark::Done;
                    if (!sameTurn)
                        order.push_back(from);
                    path.pop_back();
                    continue;
                }
                const auto& edge = edges[index++];
                if (!waiters.contains(edge.target) || (sameTurn && edge.resumed))
                    continue;
                if (sameTurn && marks[edge.target] == Mark::Active)
                    reject(edge.loc,
                           "recursive receive or yield requires a resumable dispatch loop");
                if (marks[edge.target] == Mark::Unseen)
                    path.emplace_back(edge.target, 0);
            }
        }
        return order;
    };
    postorder(true);

    // Kosaraju's second pass on the full graph. Even when a worker returns
    // between turns, a non-tail edge in a cycle would keep appending saved
    // callers. invoke() checks the actual result transfer on every such edge.
    auto order = postorder(false);
    size_t group = 0;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        if (definitions.at(*it).waitGroup)
            continue;
        ++group;
        queue.clear();
        queue.push_back(*it);
        definitions.at(*it).waitGroup = group;
        for (size_t i = 0; i < queue.size(); ++i) {
            for (const auto& caller : reverse[queue[i]]) {
                auto& id = definitions.at(caller).waitGroup;
                if (!id) {
                    id = group;
                    queue.push_back(caller);
                }
            }
        }
    }
}

bool Emitter::mayWait(const RuntimeNode& call) const {
    return !waiters.empty() && call->op == Op::Call && call->target && !call->target->external &&
           waiters.contains({call->target->module, call->target->key});
}
} // namespace ebi::aot
