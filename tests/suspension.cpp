#include "ebi/suspension.hpp"
#include "ebi/flow.hpp"
#include "ebi/pipeline.hpp"

#include <algorithm>
#include <iostream>
#include <limits>

using namespace ebi;

namespace {
void expect(bool condition, const std::string& detail) {
    if (!condition)
        throw Error("suspension test: " + detail);
}

void verify(const RuntimeProgram& runtime) {
    auto before = runtime.dump();
    auto summaries = analyzeSuspension(runtime);
    expect(before == runtime.dump(), "analysis changed public runtime IR");
    auto find = [&](const std::string& name, int arity = 0) -> const SuspensionSummary& {
        return summaries.at({"suspension", {name, arity}});
    };
    for (auto& key : std::vector<Key>{{"span", 1},
                                      {"wide", 2},
                                      {"sum_coords", 2},
                                      {"make_point", 2},
                                      {"main", 0},
                                      {"guarded", 2},
                                      {"quotient", 2},
                                      {"conditional", 1}}) {
        auto& s = find(key.first, key.second);
        expect(s.noSuspend && s.work && s.reason.empty(), label(key) + " " + s.reason);
    }
    expect(find("span", 1).work == 8, "span entry, clause, pattern and body");
    expect(find("scratch").noSuspend && find("scratch").work == 261,
           "fixed byte initialization and reservation");
    expect(find("main").work == *find("sum_coords", 2).work + 5, "tail target cost");
    expect(find("twice").work == 2 * *find("sum_coords", 2).work + 9, "duplicate call sites");
    expect(find("wide", 2).work > find("span", 1).work, "callee and guard cost");
    auto& spin = find("spin");
    expect(spin.noSuspend && !spin.work && spin.reason.contains("recursive"), "recursive work");
    expect(find("spin_outer").noSuspend && !find("spin_outer").work &&
               find("spin_outer").reason.contains("spin/0"),
           "recursive work must propagate to the caller");
    for (auto& key : std::vector<Key>{{"wait", 0},
                                      {"forward", 0},
                                      {"outer", 0},
                                      {"finally", 0},
                                      {"before_slow", 0},
                                      {"mutual_a", 1},
                                      {"mutual_b", 1}}) {
        auto& s = find(key.first, key.second);
        expect(!s.noSuspend && !s.work && s.reason.contains("receive") &&
                   s.location == find("wait").location,
               label(key) + " " + s.reason);
    }
    expect(find("outer").reason.contains("tail suspension:wait/0"), "tail path");
    expect(find("finally").reason.contains("after"), "after path");
    expect(find("invoke").reason.contains("indirect callback"), "indirect call");
    expect(find("cleanup", 1).reason.contains("cleanup"), "destructor");
    expect(find("allocate").reason.contains("ebi_mem:alloc/1"), "allocation slow path");
    expect(find("ordinary", 2).reason.contains("tuple allocation"), "unmarked heap constructor");
    auto& functions = runtime.modules.front().functions;
    auto wide = std::ranges::find(functions, Key{"wide", 2}, &RuntimeFunction::key);
    expect(wide != functions.end(), "wide/2 missing");
    auto& clause = wide->clauses.front();
    auto& pair = clause.body.front()->args.at(1);
    auto& site = wide->requirements.at("stack").front();
    expect(pair->stack == site && site != pair->loc && before.contains("stack=" + site.str()),
           "lost stack keyword position");
    expect(!pair->args[0]->stack && !pair->args[1]->stack, "stack propagated to fields");
    expect(clause.guards[0][0]->maySuspend && clause.body.back()->args[0]->maySuspend,
           "shared conservative annotations changed");
}

void countdowns(const RuntimeProgram& runtime) {
    const auto& functions = runtime.modules.front().functions;
    auto find = [&](const std::string& name) -> const RuntimeFunction& {
        auto fn = std::ranges::find(functions, Key{name, 1}, &RuntimeFunction::key);
        expect(fn != functions.end(), name + "/1 missing");
        return *fn;
    };
    const auto& turns = find("turns");
    const auto& pauses = find("pauses");
    const auto* tail = turns.clauses.back().body.back().get();
    const auto* other = pauses.clauses.back().body.back().get();
    SuspensionMap::key_type root{"suspension", {"counted", 1}};
    SuspensionFacts facts;
    expect(!analyzeSuspension(runtime).at(root).work, "generic recursive work inferred");
    facts.countdowns[&turns] = {256, other};
    expect(!analyzeSuspension(runtime, facts).at(root).work, "foreign backedge trusted");
    facts.countdowns[&turns] = {0, tail};
    expect(!analyzeSuspension(runtime, facts).at(root).work, "empty countdown trusted");
    facts.countdowns[&turns] = {256, tail};
    facts.countdowns[&pauses] = {256, other};
    auto bounded = analyzeSuspension(runtime, facts);
    // Include both clauses, both calls to main and the tail operands per turn.
    auto work = 256 * (11 + 2 * *bounded.at({"suspension", {"main", 0}}).work);
    expect(bounded.at(root).noSuspend && bounded.at(root).work == work + 5,
           "incorrect repeated work or caller cost");
    const auto& blocked = bounded.at({"suspension", pauses.key});
    expect(!blocked.noSuspend && blocked.work && blocked.reason.contains("yield"),
           "bounded repetition hid suspension");
    facts.countdowns.at(&turns).iterations = std::numeric_limits<uint64_t>::max();
    auto overflow = analyzeSuspension(runtime, facts).at(root);
    expect(overflow.noSuspend && !overflow.work && overflow.reason.contains("overflow"),
           "overflowing countdown work trusted or changed suspension");
}

void arrays(const RuntimeProgram& runtime) {
    auto defaults = analyzeSuspension(runtime);
    auto stores = analyzeSuspension(runtime, {.stackArrayTupleStores = true});
    auto loads = analyzeSuspension(runtime, {.fixedArrayLoads = true});
    auto both =
        analyzeSuspension(runtime, {.stackArrayTupleStores = true, .fixedArrayLoads = true});
    SuspensionMap::key_type four{"suspension", {"four", 0}};
    SuspensionMap::key_type first{"suspension", {"first", 0}};
    SuspensionMap::key_type length{"suspension", {"length_of_fill", 1}};
    expect(!defaults.at(four).noSuspend && !loads.at(four).noSuspend, "unchecked tuple allocation");
    expect(stores.at(four).noSuspend && stores.at(four).work == 13, "fixed four-field stores");
    expect(!stores.at(first).noSuspend && !loads.at(first).noSuspend,
           "independent array lowering facts");
    expect(both.at(first).noSuspend && both.at(first).work > both.at(four).work,
           "local array load");
    expect(!defaults.at(length).noSuspend && loads.at(length).noSuspend &&
               loads.at(length).work == 18,
           "fixed fill and length");
    expect(!both.at({"suspension", {"checked", 1}}).noSuspend &&
               !both.at({"suspension", {"ordinary_get", 1}}).noSuspend,
           "array facts cannot cover a checked fallback or heap storage");
    auto& delayed = both.at({"suspension", {"delayed", 0}});
    expect(!delayed.noSuspend && delayed.reason.contains("wait_byte/0 -> receive"),
           "tuple lowering skipped a field evaluation");
}

std::shared_ptr<RuntimeExpr> call(const std::string& module, const std::string& name,
                                  bool external = false) {
    auto e = std::make_shared<RuntimeExpr>(Op::Call, Loc{"target.ebi", 4, 8}, name);
    e->module = module;
    e->target = TargetFunction{module, {name, 0}, true, external};
    e->maySuspend = true;
    return e;
}

RuntimeFunction routine(const std::string& name, RuntimeNodes body) {
    Loc loc{"source.ebi", 1, 1};
    return RuntimeFunction{{name, 0}, loc, false, {{loc, {}, {}, std::move(body)}}};
}

// Exercise targets that the source language cannot certify as synchronous.
// The actual runtime key (including the selected instance) determines effects.
void targets() {
    RuntimeProgram program;
    auto suspend = call("erlang", "yield");
    suspend->target.reset();
    auto value = std::make_shared<RuntimeExpr>(Op::Atom, Loc{}, "ok");
    auto selected = routine("$inst", {value});
    selected.sourceKey = {"source", 0};
    auto checked = routine("checked", {call("b", "$inst")});
    auto untrusted = routine("untrusted", {call("b", "$inst", true)});
    untrusted.requirements["no_gc"] = {untrusted.loc};
    auto guard = routine("guard", {value});
    guard.clauses[0].guards = {{suspend}};
    program.modules = {
        {"a", {}, {checked, untrusted, guard, routine("absent", {call("b", "missing")})}},
        {"b", {}, {selected, routine("source", {suspend})}}};
    auto map = analyzeSuspension(program);
    expect(map.at({"a", {"checked", 0}}).noSuspend, "selected wrong instance");
    expect(map.at({"a", {"untrusted", 0}}).reason.contains("external"),
           "external target trusted by name or requirement");
    expect(map.at({"a", {"absent", 0}}).reason.contains("missing target"), "unknown target");
    auto& blocked = map.at({"a", {"guard", 0}});
    expect(!blocked.noSuspend && blocked.work && blocked.reason.contains("guard erlang:yield/0"),
           "yield must block suspension proof independently of logical work");
    program.modules[1].functions[0].clauses[0].body = {suspend};
    map = analyzeSuspension(program);
    auto& changed = map.at({"a", {"checked", 0}});
    expect(!changed.noSuspend && changed.location == suspend->loc &&
               changed.reason.contains("a:checked/0 -> b:$inst/0 -> erlang:yield/0"),
           "stale cross-module effect");
}

void overflow() {
    RuntimeProgram program;
    RuntimeModule module{"double"};
    module.functions.push_back(
        routine("0", {std::make_shared<RuntimeExpr>(Op::Atom, Loc{}, "ok")}));
    for (int i = 1; i <= 63; ++i) {
        auto previous = std::to_string(i - 1);
        module.functions.push_back(
            routine(std::to_string(i), {call("double", previous), call("double", previous)}));
    }
    program.modules.push_back(std::move(module));
    auto map = analyzeSuspension(program);
    // w(0) = 3, w(i+1) = 4 + 2*w(i). The first overflow occurs at i = 62.
    expect(map.at({"double", {"61", 0}}).work == (uint64_t{7} << 61) - 4, "large exact bound");
    auto& large = map.at({"double", {"63", 0}});
    expect(large.noSuspend && !large.work && large.reason.contains("overflow"),
           "logical work wrapped or changed suspension");
}

void reachability() {
    auto one = std::make_shared<RuntimeExpr>(Op::Int, Loc{}, "1");
    one->valueId = 1;
    one->type = integer(1);
    auto zero = std::make_shared<RuntimeExpr>(Op::Int, Loc{}, "0");
    zero->valueId = 2;
    zero->type = integer(0);
    auto trap = std::make_shared<RuntimeExpr>(Op::BinaryOp, Loc{}, "div", RuntimeNodes{one, zero});
    trap->valueId = 3;
    trap->type = ty(K::Bottom);
    trap->mayThrow = true;
    auto wait = call("erlang", "yield");
    wait->valueId = 4;
    wait->target.reset();
    auto remote = call("unknown", "invoke", true);
    remote->valueId = 5;
    remote->target->key.second = 2;
    remote->args = {trap, wait};
    // Control never reaches either the second argument or the target.
    auto before = routine("before", {remote});
    before.flow = controlFlow(before);
    auto switched = std::make_shared<RuntimeExpr>(*remote);
    switched->args = {wait, trap};
    auto after = routine("after", {switched});
    after.flow = controlFlow(after);
    RuntimeProgram program;
    program.modules = {{"order", {}, {before, after}}};
    auto map = analyzeSuspension(program);
    expect(map.at({"order", {"before", 0}}).noSuspend, "unreachable call");
    auto& actual = map.at({"order", {"after", 0}});
    expect(!actual.noSuspend && actual.reason.contains("yield/0"),
           "ignored operand before an unreachable call");
}
} // namespace

int main(int argc, char** argv) {
    try {
        expect(argc == 2, "expected suspension.ebi");
        Program source;
        Options options;
        options.sources = {argv[1]};
        auto runtime = lower(checkProgram(source, options));
        verify(runtime);
        countdowns(runtime);
        arrays(runtime);
        targets();
        overflow();
        reachability();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
