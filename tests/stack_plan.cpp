#include "ebi/stack_plan.hpp"
#include "ebi/pipeline.hpp"

#include <algorithm>
#include <iostream>

using namespace ebi;

namespace {
void expect(bool yes, const std::string& why) {
    if (!yes)
        throw Error("stack plan test failed: " + why);
}

RuntimeFunction& get(RuntimeProgram& runtime, const std::string& name) {
    for (auto& f : runtime.modules.front().functions)
        if (f.key.first == name)
            return f;
    throw Error("no test function " + name);
}

void rejects(const RuntimeProgram& runtime, const std::string& why) {
    try {
        planStackSlots(runtime);
    } catch (const Error& e) {
        std::string what = e.what();
        expect(what.contains("stack_plan.ebi:") &&
                   what.contains("error: E_TARGET_CAPABILITY: llvm/linux-x86_64 ") &&
                   what.contains(why),
               "unexpected diagnostic " + what);
        return;
    }
    throw Error("missing rejection for " + why);
}

void checkPlans(RuntimeProgram& runtime) {
    const auto& functions = runtime.modules.front().functions;
    auto plans = planStackSlots(runtime);
    expect(plans.size() == functions.size(), "incomplete plans");
    auto slot = [&](const std::string& name, size_t count) -> const StackPlan& {
        auto& f = get(runtime, name);
        auto& plan = plans.at({"stack_plan", f.key});
        expect(plan.callerSlot == (count > 0) && bool(plan.slotType) == plan.callerSlot &&
                   plan.forwarded.size() == count,
               "wrong number of forwarded sites in " + name);
        return plan;
    };
    auto body = [&](const std::string& name) -> const RuntimeNodes& {
        return get(runtime, name).clauses.front().body;
    };
    auto& make = slot("make_point", 1);
    expect(make.forwarded.contains(body("make_point")[0]->args[1].get()), "lost aliases");
    expect(equal(make.slotType, slot("literal", 1).slotType), "literal narrowed the caller slot");
    expect(slot("relay", 1).forwarded.contains(body("relay")[0].get()), "tail relay");
    expect(slot("through", 1).forwarded.contains(body("through")[0]->args[1].get()),
           "borrowed alias turned into allocation");
    expect(slot("nested", 1).forwarded.contains(body("nested")[1].get()),
           "the nested temporary used the incoming result slot");
    auto& choose = slot("choose", 2);
    for (auto& arm : body("choose")[0]->clauses)
        expect(choose.forwarded.contains(arm.body[0]->args[1].get()), "lost branch bindings");
    auto& project = slot("project", 1);
    expect(project.forwarded.contains(body("project")[1]->args.back().get()),
           "begin or scalar projection lost the new allocation");
    slot("choose_arm", 2);
    slot("skip_failure", 1);
    slot("wait_test", 0);
    auto& pending = slot("cleanup", 1);
    expect(pending.forwarded.contains(body("cleanup")[0]->args[0]->args[0].get()),
           "the finalizer overwrote the pending result");
    slot("again", 2);
    slot("loop", 0);
    slot("identity", 0);
    slot("sum_coords", 0);
    slot("main", 0);
    auto& buffer = slot("buffer256", 1);
    expect(equal(buffer.slotType, slot("relay_buffer", 1).slotType) &&
               buffer.slotType->name == "buffer" &&
               equal(buffer.slotType->args.at(0), integer(256)),
           "capacity lost during transfer");
    expect(equal(slot("four", 1).slotType, base(get(runtime, "four").output)),
           "wrong array result domain");
    expect(equal(slot("narrow", 1).slotType, base(get(runtime, "narrow").output)),
           "narrow array elements did not use the declared physical format");
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2)
        throw Error("missing source file");
    Options options;
    options.action = "check";
    options.sources = {argv[1]};
    Program source;
    auto runtime = lower(checkProgram(source, options));
    std::map<std::string, RuntimeFunction> rejected;
    auto& functions = runtime.modules.front().functions;
    std::erase_if(functions, [&](const auto& f) {
        if (!f.key.first.starts_with("bad_"))
            return false;
        rejected.emplace(f.key.first, f);
        return true;
    });
    checkPlans(runtime);
    for (auto& [name, reason] : std::map<std::string, std::string>{
             {"bad_mixed", "mixed stack and non-stack"},
             {"bad_input", "mixed stack and non-stack"},
             {"bad_overlap", "overlapping constructions"},
             {"bad_overlap_arm", "overlapping constructions"},
             {"bad_capacity", "one fixed layout"},
             {"bad_type", "one fixed layout"},
             {"bad_message", "tail call"},
             {"bad_timeout", "tail call"},
             {"bad_timeout_overlap", "overlapping constructions"},
             {"bad_handler", "a catch cannot return a local stack result"},
             {"bad_tail", "tail call"}}) {
        functions.push_back(rejected.at(name));
        rejects(runtime, reason);
        functions.pop_back();
    }
    auto exported = runtime;
    get(exported, "make_point").exported = true;
    rejects(exported, "escapes its local calling convention");
    auto different = runtime;
    get(different, "relay").output = get(runtime, "four").output;
    rejects(different, "incompatible with the declared result");
    auto wider = runtime;
    auto larger = ty(K::Product, {}, {range(0, 65535), range(0, 65535)});
    get(wider, "relay").output = ty(K::Name, "local", {larger}, "ebi");
    rejects(wider, "different physical layout");
    // Exercise malformed target inputs independently of front-end checks.
    auto guarded = runtime;
    get(guarded, "literal").clauses[0].guards = {get(runtime, "relay").clauses[0].body};
    rejects(guarded, "in a guard");
    auto never = runtime;
    auto& bad = never.modules.front().functions.emplace_back(rejected.at("bad_tail"));
    auto tail = std::make_shared<RuntimeExpr>(*bad.clauses.front().body.back());
    tail->type = ty(K::Bottom);
    bad.clauses.front().body.back() = tail;
    rejects(never, "tail call");
    std::erase_if(functions, [](auto& f) { return f.key.first != "identity"; });
    auto plans = planStackSlots(runtime);
    expect(plans.size() == 1 && !plans.begin()->second.callerSlot, "no-stack local result");
    std::cout << "checked result placement, capacity, aliases and overlapping stack lifetimes\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
