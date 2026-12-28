#include "ebi/flow.hpp"
#include "ebi/pipeline.hpp"

#include <algorithm>
#include <iostream>

using namespace ebi;

namespace {
void expect(bool condition, const std::string& what) {
    if (!condition) throw Error("flow test failed: " + what);
}

PointId destination(const FlowPoint& p, Edge kind) {
    auto edge = std::ranges::find(p.edges, kind, &FlowEdge::kind);
    if (edge == p.edges.end()) throw Error("missing edge at " + p.loc.str());
    return edge->destination;
}

PointId lookup(const ControlFlow& graph, Step step, unsigned valueId) {
    for (PointId i = 0; i < graph.points.size(); ++i)
        if (graph.points[i].step == step && graph.points[i].value == valueId) return i;
    throw Error("missing flow point for v" + std::to_string(valueId));
}

void validate(const RuntimeFunction& f) {
    auto& graph = *f.flow;
    auto& points = graph.points;
    expect(!graph.entries.empty(), "missing function entry");
    for (auto& p : points) {
        for (auto& e : p.edges)
            expect(e.destination < points.size(), "dangling continuation");
        if (p.suspend) expect(graph.live.contains(&p - points.data()), "missing live set");
        if (p.edges.empty()) expect(p.step == Step::Return || p.step == Step::Unwind, "missing terminal");
    }
    auto& body = f.clauses.front().body;
    auto& term = body.back();
    if (f.key.first == "order") {
        auto& left = term->args[0];
        auto& right = term->args[1];
        auto first = lookup(graph, Step::Evaluate, left->valueId);
        auto second = lookup(graph, Step::Evaluate, right->valueId);
        auto call = lookup(graph, Step::Evaluate, term->valueId);
        expect(destination(points[second], Edge::Resume) == call, "call before operands");
        expect(graph.live.at(second).contains({LogicalRef::Value, left->valueId}), "lost first argument");
        expect(!graph.live.at(first).contains({LogicalRef::Value, right->valueId}), "future result is live");
        expect(!points[first].tail && !points[second].tail && points[call].tail, "tail marks");
        expect(points[destination(points[first], Edge::Exception)].step == Step::Unwind, "lost failure");
    } else if (f.key.first == "choose") {
        auto& choice = body.front();
        auto& lambda = body[1]->args[1];
        expect(choice->merges.size() == 1 && choice->merges[0].inputs.size() == 2, "branch join");
        auto& merge = choice->merges[0];
        expect(merge.inputs.at(0) != merge.inputs.at(1) && merge.binding != merge.inputs.at(0),
               "binding identity reused");
        expect(lambda->captures == std::vector<unsigned>{merge.binding}, "lost merged capture");
        expect(graph.entries.size() == 2, "closure executes at construction");
        size_t contributions = 0;
        for (auto& p : points)
            if (p.step == Step::Result && p.value == choice->valueId) {
                expect(p.writes.contains({LogicalRef::Binding, merge.binding}), "missing merge assignment");
                ++contributions;
            }
        expect(contributions == 2, "lost a returning branch");
    } else if (f.key.first == "guarded") {
        auto& test = points[lookup(graph, Step::Test, term->valueId)];
        auto yes = destination(test, Edge::Yes);
        auto no = destination(test, Edge::No);
        expect(points[yes].step == Step::Evaluate && points[no].step == Step::Result, "short circuit");
    } else if (f.key.first == "guard_paths") {
        auto& alternatives = term->args[0]->args.back()->clauses.front().guards;
        auto& first = alternatives[0][1];
        auto& second = alternatives[1][0];
        auto failure = [&](const RuntimeNode& guard) {
            auto arithmetic = lookup(graph, Step::Evaluate, guard->args[0]->valueId);
            return destination(points[arithmetic], Edge::Exception);
        };
        auto test = lookup(graph, Step::Test, first->valueId);
        auto retry = destination(points[test], Edge::No);
        expect(retry == lookup(graph, Step::Evaluate, second->args[0]->args[0]->valueId),
               "a false guard must start the next sequence");
        expect(failure(first) == failure(second) && points[failure(first)].step == Step::Handle,
               "guard exceptions must enter the enclosing handler");
        auto ofError = failure(term->clauses.front().guards[0][0]);
        auto catchError = failure(term->args[1]->clauses.front().guards[0][0]);
        expect(ofError == catchError && points[ofError].step == Step::Pending,
               "of and catch guards must go through after, outside the handler");
        auto finalError = failure(term->args[2]->args.back()->clauses.front().guards[0][0]);
        expect(points[finalError].step == Step::Unwind, "a failing cleanup must not repeat itself");
    } else if (f.key.first == "protected") {
        auto primary = term->args[0]->args.back();
        auto handler = term->args[1]->clauses.front().body.back();
        auto cleanup = term->args[2]->args.back();
        auto& guarded = points[lookup(graph, Step::Evaluate, primary->valueId)];
        auto& branch = points[lookup(graph, Step::Evaluate, handler->valueId)];
        auto finally = lookup(graph, Step::Evaluate, cleanup->valueId);
        expect(points[destination(guarded, Edge::Exception)].step == Step::Handle, "try handler");
        expect(points[destination(branch, Edge::Exception)].step == Step::Pending, "after on failure");
        expect(graph.live.at(finally).contains({LogicalRef::Pending, term->valueId}), "pending outcome");
        expect(points[destination(points[finally], Edge::Exception)].step == Step::Unwind, "replace exception");
        auto& resume = points[lookup(graph, Step::Resume, term->valueId)];
        expect(destination(resume, Edge::Deliver) != destination(resume, Edge::Rethrow), "merged exceptions");
        expect(!guarded.tail && !branch.tail && !points[finally].tail, "unprotected tail call");
    } else if (f.key.first == "wait") {
        auto receive = lookup(graph, Step::Receive, term->valueId);
        auto message = destination(points[receive], Edge::Message);
        auto timer = lookup(graph, Step::Evaluate, term->args[0]->valueId);
        expect(destination(points[message], Edge::Failure) == receive, "skipped message restarts timer");
        expect(destination(points[timer], Edge::Resume) == receive, "timer after receive");
        expect(destination(points[receive], Edge::Timeout) != message, "lost timeout branch");
    } else if (f.key.first == "items") {
        auto loop = lookup(graph, Step::Iterate, term->args[1]->valueId);
        auto append = lookup(graph, Step::Append, term->valueId);
        expect(destination(points[append], Edge::Next) == loop, "comprehension lost back edge");
        expect(points[destination(points[loop], Edge::Done)].step == Step::Result, "generator end");
    } else if (f.key.first == "repeated" || f.key.first == "earlier") {
        auto& match = body.front();
        auto& fields = match->args[0]->args;
        auto& site = points[lookup(graph, Step::Match, match->valueId)];
        auto before = lookup(graph, Step::Evaluate, match->args[1]->valueId);
        LogicalRef input{LogicalRef::Binding, fields[0]->binding};
        LogicalRef fresh{LogicalRef::Binding, fields[1]->binding};
        bool prior = f.key.first == "earlier";
        expect(site.reads.contains(input) == prior, "repeated pattern read an unbound name");
        expect(graph.live.at(before).contains(input) == prior, "bad pattern input at RHS call");
        expect(site.writes.contains(fresh) && !site.reads.contains(fresh), "fresh pattern variable");
    } else if (f.key.first == "nested") {
        auto& outer = body.front();
        auto& inner = outer->args[1];
        LogicalRef name{LogicalRef::Binding, outer->args[0]->binding};
        expect(points[lookup(graph, Step::Match, inner->valueId)].writes.contains(name), "inner binding");
        expect(points[lookup(graph, Step::Match, outer->valueId)].reads.contains(name), "outer comparison");
        auto call = lookup(graph, Step::Evaluate, inner->args[1]->valueId);
        expect(!graph.live.at(call).contains(name), "nested binding live before evaluation");
    } else if (f.key.first == "captures") {
        auto& first = body.front()->args[1];
        auto& lambda = first->args[0];
        auto& gen = first->args[1];
        auto id = gen->args[0]->binding;
        LogicalRef item{LogicalRef::Binding, id};
        expect(lambda->captures == std::vector<unsigned>{id}, "lost generator capture");
        auto site = lookup(graph, Step::Match, gen->args[0]->valueId);
        expect(points[site].writes.contains(item), "generator pattern did not bind its variable");
        auto source = lookup(graph, Step::Evaluate, gen->args[1]->valueId);
        expect(!graph.live.at(source).contains(item), "generator variable live before source call");
    } else if (f.key.first == "hold" || f.key.first == "expire" || f.key.first == "parameter") {
        const bool param = f.key.first == "parameter";
        const bool keep = f.key.first != "expire";
        const auto& anchor = param ? f.clauses.front().patterns.front() : body.front();
        LogicalRef owner{LogicalRef::Value, anchor->valueId};
        auto receive = lookup(graph, Step::Receive, term->valueId);
        auto call = lookup(graph, Step::Evaluate, body[param ? 0 : 1]->args[1]->valueId);
        expect(graph.live.at(receive).contains(owner) == keep, "wrong cleanup root at receive");
        expect(graph.live.at(call).contains(owner) == keep, "wrong cleanup root at call");
        if (!param) {
            auto alloc = lookup(graph, Step::Evaluate, anchor->args[1]->valueId);
            expect(!graph.live.at(alloc).contains(owner), "owner live before acquisition");
        }
    }
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2) throw Error("missing source file");
    Options options;
    options.action = "check";
    options.sources = {argv[1]};
    Program source;
    auto runtime = lower(checkProgram(source, options));
    auto& functions = runtime.modules.at(0).functions;
    expect(functions.size() >= 12, "missing test definitions");
    for (auto& function : functions) validate(function);
    auto first = runtime.dump();
    expect(first.contains("flow ") && first.contains("live=[") && first == runtime.dump(), "unstable report");
    expect(first.contains("cleanup scope ") && first.contains("immediate=1 path=root[2/2 tag=ok]"),
           "missing cleanup projection");
    std::cout << "checked control flow, branch bindings, ordered operands and exception liveness\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
