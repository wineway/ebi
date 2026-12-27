#include "ebi/pipeline.hpp"
#include "ebi/rocq.hpp"
#include "rocq_tuple_all.hpp"

#include <algorithm>
#include <iostream>

using namespace ebi;

namespace {
void expect(bool test, const std::string& reason) {
    if (!test)
        throw Error("B11: " + reason);
}

void rejected(auto check) {
    try {
        check();
    } catch (const Error& e) {
        if (std::string_view(e.what()).contains("E_LAW_EXPANSION:"))
            return;
        throw;
    }
    throw Error("B11: accepted a changed collection");
}

// The conversion only changes the member being tested, then replays the
// original to make sure unrelated errors did not explain the rejection.
void edit(auto& field, auto change, auto check) {
    auto before = field;
    change(field);
    rejected(check);
    field = std::move(before);
    check();
}

void checkSource(Function& f, auto check) {
    auto& clause = f.clauses.front();
    auto first = clause.body[0];
    auto second = first->clauses[0].body[0];
    auto third = second->clauses[0].body[0];
    auto payload = third->clauses[0].body[0]->args[1];
    edit(payload->args, [](auto& xs) { std::swap(xs[0], xs[1]); }, check);
    edit(payload->args, [](auto& xs) { xs.pop_back(); }, check);
    edit(first->args[0], [&](auto& x) { x = second->args[0]; }, check);
    edit(second->args[0]->binding, [&](auto& x) { x = first->args[0]->binding; }, check);
    edit(first->clauses, [](auto& cs) { std::swap(cs[0], cs[1]); }, check);
    edit(second->clauses[1].body[0], [&](auto& x) { x = first->clauses[1].body[0]; }, check);
    edit(first->clauses[1].body, [](auto& body) { body.clear(); }, check);
    edit(first->clauses[0].body, [&](auto& body) { body.push_back(payload); }, check);
    edit(first->clauses[1].guards, [&](auto& guards) { guards.push_back({payload}); }, check);
    edit(first->clauses[0].patterns[0]->args[0]->text, [](auto& x) { x = "error"; }, check);
    edit(payload->args[0]->erased, [](auto& flag) { flag = true; }, check);
    edit(payload->args[0]->type, [](auto& type) { type = ty(K::Atom); }, check);
}

void checkRuntime(RuntimeFunction& f, auto check) {
    edit(f.tupleExpansion, [](auto& kind) { kind = TupleExpansion::Sequence; }, check);
    edit(f.key.first, [](auto& x) { x += "_missing"; }, check);
    edit(f.sourceKey.second, [](auto& x) { ++x; }, check);
    edit(f.inputs, [](auto& inputs) { inputs.clear(); }, check);
    edit(f.output, [](auto& output) { output = ty(K::Atom); }, check);
    edit(f.clauses[0].patterns, [](auto& patterns) { patterns.clear(); }, check);
    auto& top = f.clauses[0].body[0];
    auto copy = [](RuntimeNode& target) {
        auto term = std::make_shared<RuntimeExpr>(*target);
        target = term;
        return term;
    };
    auto first = copy(top);
    auto second = copy(first->clauses[0].body[0]);
    auto third = copy(second->clauses[0].body[0]);
    auto success = copy(third->clauses[0].body[0]);
    auto payload = copy(success->args[1]);
    auto field = copy(first->args[0]);
    check();
    edit(field->binding, [](auto& id) { ++id; }, check);
    edit(field->valueId, [](auto& id) { ++id; }, check);
    edit(field->maySuspend, [](auto& flag) { flag = true; }, check);
    edit(payload->args, [](auto& xs) { std::swap(xs[0], xs[1]); }, check);
    edit(first->args[0], [&](auto& x) { x = second->args[0]; }, check);
    edit(second->clauses[1].body, [&](auto& body) { body = first->clauses[1].body; }, check);
    edit(first->clauses, [](auto& cs) { cs.pop_back(); }, check);
    edit(first->clauses[1].guards, [&](auto& guards) { guards.push_back({field}); }, check);
}
} // namespace

int main(int argc, char** argv) try {
    expect(argc == 2, "missing example directory");
    fs::path examples = argv[1];
    TempDir temp;
    auto source = readFile(examples / "result.ebi");
    const std::string request = "-lawful(tuple_all, [all/1]).";
    auto original = parse("result.ebi", source);
    // Obtain genuine checked, lowered instances without invoking a proof tool.
    source.erase(source.find(request), request.size());
    writeFile(temp.path() / "result.ebi", source);
    writeFile(temp.path() / "collect.ebi", readFile(examples / "collect.ebi"));
    Options options;
    options.sources = {temp.path() / "collect.ebi"};
    Program p;
    auto runtime = lower(checkProgram(p, options));
    auto& result = p.modules.at("result");
    result.laws = original.laws;
    auto& sourceFn = result.functions.at({"all", 1});
    auto instance = std::ranges::find(p.order, &sourceFn, &Function::instanceOf);
    expect(instance != p.order.end(), "missing concrete instance");
    auto check = [&] {
        const VerificationUnit unit(p, {});
        expect(unit.laws.size() == 1 && unit.laws[0].usesTuples, "missing tuple laws");
    };
    check();
    checkSource(**instance, check);
    auto module = std::ranges::find(runtime.modules, std::string{"result"}, &RuntimeModule::name);
    expect(module != runtime.modules.end(), "missing module");
    auto target =
        std::ranges::find(module->functions, (*instance)->runtimeKey(), &RuntimeFunction::key);
    expect(target != module->functions.end(), "missing runtime instance");
    auto lowering = [&] {
        rocq::checkTupleAllLowering(p, runtime);
    };
    lowering();
    checkRuntime(*target, lowering);
    edit(module->functions, [](auto& fs) { fs.clear(); }, lowering);
    edit(runtime.modules, [](auto& modules) { modules.clear(); }, lowering);
    std::cout << "PASS B11 checked template, field order, branches, errors and erasure\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
