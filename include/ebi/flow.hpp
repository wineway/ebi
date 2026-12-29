#pragma once

#include "ebi/core.hpp"

namespace ebi {
struct RuntimeFunction;

// Nodes have function-local indices. Logical temporaries and bindings retain
// their source identities across lowering and have distinct namespaces.
using PointId = unsigned;
enum class Step {
    Entry, Return, Unwind, Evaluate, Match, Test, Result, Discard, Handle,
    Pending, Resume, Receive, Yield, Iterate, Append
};
enum class Edge {
    Next, Success, Failure, Yes, No, Exception, Resume, Message, Timeout, More,
    Done, Deliver, Rethrow
};
struct FlowEdge {
    Edge kind;
    PointId destination;
};
struct LogicalRef {
    enum Kind { Value, Binding, Pending } kind;
    unsigned id;
    auto operator<=>(const LogicalRef&) const = default;
};
using LogicalRefs = std::set<LogicalRef>;
struct FlowPoint {
    Step step;
    Loc loc;
    unsigned value{};
    std::vector<FlowEdge> edges;
    LogicalRefs reads, writes;
    bool suspend{}, tail{};
};
struct ControlFlow {
    std::vector<FlowPoint> points;
    std::vector<PointId> entries;  // parent, then independent closures
    // Values live at potentially suspending operations, before target-specific
    // boxing, register allocation or stack layout. These are not GC maps.
    std::map<PointId, LogicalRefs> live;
    // Backward fixed point on every point, before adding the suspension
    // anchors in live. A caller can inspect each successor separately.
    std::vector<LogicalRefs> liveIn() const;
    std::string dump() const;
};

std::shared_ptr<const ControlFlow> controlFlow(const RuntimeFunction& function);
} // namespace ebi
