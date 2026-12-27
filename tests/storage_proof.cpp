// Mutation tests for the source recognizer and the post-erasure boundary.
// No prover is installed or invoked by this target.
#include "ebi/contracts.hpp"
#include "ebi/flow.hpp"
#include "ebi/pipeline.hpp"
#include "ebi/rocq_memory.hpp"
#include "ebi/updates.hpp"

#include <algorithm>
#include <iostream>

using namespace ebi;

namespace {
void expect(bool value, std::string_view reason) {
    if (!value)
        throw Error("storage proof test: " + std::string(reason));
}
void reject(std::string_view reason, auto check) {
    try {
        check();
    } catch (const Error& e) {
        if (std::string_view(e.what()).contains(reason))
            return;
        throw;
    }
    throw Error("expected rejection " + std::string(reason));
}

bool modify(RuntimeNode& term, std::string_view module, std::string_view op, auto change) {
    auto copy = std::make_shared<RuntimeExpr>(*term);
    term = copy;
    if (copy->op == Op::Call && copy->module == module && copy->text == op) {
        change(*copy);
        return true;
    }
    for (auto& x : copy->args)
        if (modify(x, module, op, change))
            return true;
    for (auto& row : copy->clauses)
        for (auto& x : row.body)
            if (modify(x, module, op, change))
                return true;
    return false;
}

struct Case {
    std::string model, module, entry, site;
    int arity;
};
void exercise(const fs::path& root, const Case& test) {
    TempDir tmp;
    auto manifest = tmp.path() / "proof.memory";
    std::string row =
        test.model + " " + test.module + ":" + test.entry + "/" + std::to_string(test.arity) + " ";
    writeFile(manifest, row + test.site + "\n");
    Options options;
    options.action = "verify";
    options.sources = {root / (test.module + ".ebi")};
    Program program;
    auto runtime = lower(checkProgram(program, options));
    const auto plan = rocq::memoryPlan(program, manifest);
    expect(plan.name() == test.model && plan.valueId && plan.dropped == plan.resource,
           "wrong plan");
    auto statement = rocq::memoryStatement(plan);
    expect(statement.starts_with("EbiStorage."), "wrong proof language");
    rocq::checkMemoryLowering(plan, runtime);
    writeFile(manifest, row + "1:1\n");
    reject("E_MEMORY_MANIFEST:", [&] { rocq::memoryPlan(program, manifest); });
    writeFile(manifest, row + test.site + "\n");

    auto changedSelection = [&](auto change) {
        auto changed = plan;
        change(changed);
        reject("E_MEMORY_LOWERING:", [&] { rocq::checkMemoryLowering(changed, runtime); });
    };
    changedSelection([](auto& p) { ++p.valueId; });
    changedSelection([](auto& p) { ++p.success; });
    changedSelection([](auto& p) { ++p.failure; });
    changedSelection([](auto& p) {
        ++p.resource;
        ++p.dropped;
    });
    changedSelection([](auto& p) { ++p.allocation.line; });
    auto mutant = [&](const std::string& entry, auto edit) {
        auto copy = runtime;
        auto& functions = copy.modules.front().functions;
        auto it =
            std::ranges::find_if(functions, [&](auto& f) { return f.sourceKey.first == entry; });
        expect(it != functions.end(), "missing definition");
        edit(*it);
        reject("E_MEMORY_LOWERING:", [&] { rocq::checkMemoryLowering(plan, copy); });
    };
    auto modifyPlan = [&](auto edit) {
        mutant(test.entry, [&](RuntimeFunction& fn) {
            auto contract = std::make_shared<FunctionContract>(*fn.contract);
            edit(*contract);
            fn.contract = contract;
        });
    };
    modifyPlan([](auto& c) { c.inputs[0].local = !c.inputs[0].local; });
    modifyPlan([](auto& c) { c.output.permission = Permission::Write; });
    modifyPlan([](auto& c) { c.resultSources.insert("unrelated"); });
    bool replace = test.model == "cell-replace-v1";
    if (test.model == "write-v1" || replace) {
        modifyPlan([](auto& c) { c.update.reset(); });
        modifyPlan([](auto& c) {
            auto relation = std::make_shared<UpdateRelation>(*c.update);
            std::swap(relation->steps.front().arguments.front(),
                      relation->steps.front().arguments.back());
            c.update = relation;
        });
        modifyPlan([](auto& c) {
            auto relation = std::make_shared<UpdateRelation>(*c.update);
            relation->checkedWrite->widths += '4';
            c.update = relation;
        });
        modifyPlan([](auto& c) {
            auto relation = std::make_shared<UpdateRelation>(*c.update);
            relation->checkedWrite->identity += ".00";
            c.update = relation;
        });
        modifyPlan([](auto& c) {
            auto relation = std::make_shared<UpdateRelation>(*c.update);
            ++relation->checkedWrite->offset;
            c.update = relation;
        });
    }
    modifyPlan([](auto& c) { c.cleanups.clear(); });
    modifyPlan([](auto& c) { ++c.cleanups.begin()->second.front().resource; });
    modifyPlan([](auto& c) {
        auto& d = c.cleanups.begin()->second.front();
        d.exceptionOnly = !d.exceptionOnly;
    });
    modifyPlan([](auto& c) { c.events.pop_back(); });
    modifyPlan([](auto& c) { std::swap(c.events[0], c.events[1]); });
    modifyPlan([](auto& c) { c.directForward = 0; });
    mutant(test.entry, [](auto& f) {
        auto changed = std::make_shared<ControlFlow>(*f.flow);
        changed->points.front().edges.clear();
        f.flow = std::move(changed);
    });
    mutant(test.entry, [](auto& f) { f.clauses.front().body.back().reset(); });
    auto operation = [&](std::string entry, std::string module, std::string name, auto change) {
        mutant(entry, [&](RuntimeFunction& fn) {
            bool found{};
            for (auto& x : fn.clauses.front().body)
                if (modify(x, module, name, change)) {
                    found = true;
                    break;
                }
            expect(found, "operation missing");
            fn.flow = controlFlow(fn);
        });
    };
    auto foreign = [](RuntimeExpr& e) {
        auto first = std::make_shared<RuntimeExpr>(*e.args.front());
        first->binding++;
        e.args.front() = first;
    };
    if (test.model == "cell-swap-v1") {
        operation(test.entry, "ebi_heap", "load", foreign);
        operation(test.entry, "ebi_heap", "take", [](auto& e) { e.text = "load"; });
        operation(test.module == "typed_move" ? "replace" : test.entry, "ebi_heap", "store",
                  foreign);
        operation(test.entry, "ebi_heap", "alloc", [](auto& e) { e.type = integer(0); });
        if (test.module == "typed_sample") {
            mutant(test.entry, [](auto& f) {
                auto layout = std::make_shared<LayoutSpec>(*f.inputs[0]->layout);
                layout->fieldNames.front() = "renamed";
                f.inputs[0] = withLayout(f.inputs[0], layout);
            });
            operation(test.entry, "erlang", "element", [](auto& e) {
                auto arg = std::make_shared<RuntimeExpr>(*e.args[0]);
                arg->text = "3";
                arg->type = integer(3);
                e.args[0] = arg;
            });
        }
    } else if (replace) {
        operation(test.entry, "ebi_heap", "store", foreign);
        operation(test.entry, "ebi_heap", "store", [](auto& e) {
            auto arg = std::make_shared<RuntimeExpr>(*e.args.back());
            ++arg->binding;
            e.args.back() = arg;
        });
        operation(test.entry, "ebi_heap", "store", [](auto& e) { e.text = "load"; });
        if (test.module == "record_replace") {
            mutant(test.entry, [](auto& f) {
                auto layout = std::make_shared<LayoutSpec>(*f.inputs[1]->layout);
                layout->fieldNames.front() = "renamed";
                f.inputs[1] = withLayout(f.inputs[1], layout);
            });
        }
    } else {
        operation(test.entry, "ebi_mem", "write", foreign);
        operation(test.entry, "ebi_mem", "write", [](auto& e) {
            auto arg = std::make_shared<RuntimeExpr>(*e.args[1]);
            arg->text = "5";
            arg->type = integer(5);
            e.args[1] = arg;
        });
        if (test.model == "encode-v1") {
            operation(test.entry, "ebi_mem", "freeze", [](auto& e) { e.text = "free"; });
            operation(test.entry, "ebi_mem", "alloc", [](auto& e) {
                auto arg = std::make_shared<RuntimeExpr>(*e.args[0]);
                arg->text = "2";
                arg->type = integer(2);
                e.args[0] = arg;
            });
        }
    }
    auto& fn = program.modules.at(test.module).functions.at({test.entry, test.arity});
    auto contract = std::make_shared<FunctionContract>(*fn.contract);
    fn.contract = contract;
    if (test.model == "write-v1" || replace) {
        auto original = contract->update;
        auto bad = std::make_shared<UpdateRelation>(*original);
        contract->update = bad;
        expect(bad->checkedWrite.has_value(), "missing checked write");
        bad->checkedWrite->widths += '1';
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        *bad = *original;
        bad->checkedWrite->identity += ".00";
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        *bad = *original;
        ++bad->steps.front().arguments.back();
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        *bad = *original;
        bad->checkedWrite->offset ^= 1;
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        contract->update = original;
        if (test.module == "aliased_updates") {
            auto& clause = fn.clauses.front();
            auto version = std::ranges::find_if(
                clause.body, [](const auto& e) { return !e->versionOf.empty(); });
            expect(version != clause.body.end(), "missing version binding");
            auto saved = (*version)->versionOf;
            (*version)->versionOf = clause.patterns.at(original->input)->text;
            reject("E_MEMORY_UNSUPPORTED:", [&] { rocq::memoryPlan(program, manifest); });
            (*version)->versionOf = saved;
            if (!replace) {
                expect(statement.ends_with("(Z.to_nat 18446744073709551615%Z)"),
                       "lost unsigned write offset");
                auto& write = clause.body.at(clause.body.size() - 2)->args.at(1);
                auto& offset = write->args.at(1);
                auto type = offset->type;
                offset->type = integer(0);
                reject("write offset differs", [&] { rocq::memoryPlan(program, manifest); });
                offset->type = type;
                // Reuse the shadowed incoming binding after two versions.
                auto& value = write->args.at(2);
                auto id = value->binding;
                value->binding = clause.patterns.front()->binding;
                reject("E_MEMORY_UNSUPPORTED:", [&] { rocq::memoryPlan(program, manifest); });
                value->binding = id;
            }
        }
    }
    contract->cleanups.clear();
    reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
    expect(rocq::memoryStatement(plan) == statement, "source mutation changed the frozen theorem");
    rocq::checkMemoryLowering(plan, runtime);
    std::cout << "PASS " << row << test.site << '\n';
}
} // namespace

int main(int argc, char** argv) try {
    expect(argc == 2, "missing fixture directory");
    for (const Case& test :
         std::initializer_list<Case>{{"cell-swap-v1", "typed_counter", "swap", "6:10", 2},
                                     {"cell-swap-v1", "typed_move", "swap", "12:20", 2},
                                     {"cell-swap-v1", "typed_sample", "change", "8:10", 2},
                                     {"cell-replace-v1", "typed_move", "replace", "6:10", 2},
                                     {"cell-replace-v1", "cell_updates", "swap8", "8:10", 2},
                                     {"cell-replace-v1", "cell_updates", "swap32", "14:10", 2},
                                     {"cell-replace-v1", "record_replace", "change", "8:10", 2},
                                     {"cell-replace-v1", "aliased_updates", "scalar", "18:10", 2},
                                     {"cell-replace-v1", "aliased_updates", "replace", "24:10", 2},
                                     {"write-v1", "aliased_updates", "wide", "11:10", 2},
                                     {"write-v1", "move_set", "set", "6:10", 2},
                                     {"write-v1", "update_paths", "at_one", "19:10", 2},
                                     {"encode-v1", "bindings", "encode", "98:20", 1},
                                     {"encode-v1", "bindings", "encode_case", "105:10", 1}})
        exercise(argv[1], test);
    auto demo = fs::path(argv[1]).parent_path().parent_path() / "examples" / "heap";
    Options options;
    options.action = "verify";
    options.sources = {demo / "heap_demo.ebi", demo / "checked_update.ebi"};
    Program program;
    auto runtime = lower(checkProgram(program, options));
    for (auto name : {"swap.memory", "replace.memory", "write.memory", "encode.memory",
                      "checked_update.memory"}) {
        const auto plan = rocq::memoryPlan(program, demo / name);
        rocq::checkMemoryLowering(plan, runtime);
        std::cout << "PASS examples/heap " << name << '\n';
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
