// Mutation tests for the source recognizer and the post-erasure boundary.
// No prover is installed or invoked by this target.
#include "ebi/contracts.hpp"
#include "ebi/effects.hpp"
#include "ebi/flow.hpp"
#include "ebi/pipeline.hpp"
#include "ebi/rocq.hpp"
#include "ebi/rocq_memory.hpp"
#include "ebi/updates.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <sstream>
#include <utility>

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
void checkAfterSites(const rocq::MemoryPlan& plan) {
    const auto& c = plan.function->clauses.front();
    const auto& match = c.body.front();
    const auto& cell = match->args[0]->args[1];
    const auto& alloc = match->args[1];
    const auto& attempt = c.body.back();
    const auto& division = attempt->args[0]->args.front();
    const auto& load = division->args[0];
    const auto& release = attempt->args[2]->args.front();
    const auto& events = plan.function->contract->events;
    expect(plan.success == attempt->valueId && plan.failure == match->valueId &&
               plan.valueId == alloc->valueId && plan.resource == events[0].resource &&
               events[1].loan && !rocq::writesInput(plan.model) &&
               plan.scope().contains("type=u32 bytes=4 initial=input-1 divisor=input-2") &&
               plan.scope().contains("protection=try-after release=explicit-free") &&
               plan.scope().ends_with("runtime=unbound"),
           "wrong protected scope");
    std::ostringstream statement;
    statement << "EbiStorage.cell_after_contract (EbiStorage.AfterSites (EbiStorage.Sites "
              << events[0].resource << " " << alloc->valueId << " " << load->valueId << " 0 "
              << release->valueId << " " << events.back().resource << ") " << events[1].loan << " "
              << match->valueId << " " << attempt->valueId << " " << division->valueId;
    auto operand = [&](const Node& binding, const Node& use) {
        statement << " (EbiStorage.Operand " << binding->valueId << " " << binding->binding << " "
                  << use->valueId << " " << use->binding << ")";
    };
    operand(c.patterns[0], alloc->args[0]);
    operand(c.patterns[1], division->args[1]);
    operand(cell, load->args[0]);
    operand(cell, release->args[0]);
    statement << ") (EbiStorage.Layout (cons 117 (cons 51 (cons 50 (@nil nat))))"
                 " (cons 4 (@nil nat)) (cons 0 (@nil nat)) 4 4)";
    expect(statement.str() == rocq::memoryStatement(plan), "changed site, operand or layout");
}

void checkSliceSites(const rocq::MemoryPlan& plan) {
    const auto& c = plan.function->clauses.front();
    const auto& choice = c.body.front();
    const auto& check = choice->args.front();
    const auto& good = choice->clauses[0];
    const auto& view = good.patterns.front()->args.back();
    const auto& put = good.body.front();
    const auto& error = choice->clauses[1].body.front();
    const auto& events = plan.function->contract->events;
    expect(plan.model == rocq::MemoryModel::SlicePut && rocq::writesInput(plan.model) &&
               plan.theorem() == "ebi_memory_slice_put" && plan.valueId == check->valueId &&
               plan.allocation == check->loc && plan.resource == events[0].resource &&
               plan.success == put->valueId && plan.failure == error->valueId && !plan.dropped &&
               !plan.release && events[1].loan,
           "wrong exclusive slice selection");
    expect(plan.scope() ==
               "single-owner source-semantics quota=logical input=1:borrow_mut offset=input-2:u64"
               " length=input-3:u64 index=input-4:u64 byte-input=5 loan=" +
                   std::to_string(events[1].loan) +
                   " permissions=exclusive-write owner=preserved release=none trace=logical"
                   " success-commits=1 failure-commits=0 failures=bounds,uninitialized,store"
                   " runtime=unbound",
           "wrong exclusive slice scope");
    std::ostringstream statement;
    statement << "EbiStorage.slice_put_contract (EbiStorage.SliceSites (EbiStorage.Sites "
              << events[0].resource << " " << c.patterns[0]->valueId << " " << check->valueId << " "
              << put->valueId << " 0 0) " << events[1].loan << " " << choice->valueId << " "
              << error->valueId;
    auto operand = [&](const Node& formal, const Node& use) {
        statement << " (EbiStorage.Operand " << formal->valueId << " " << formal->binding << " "
                  << use->valueId << " " << use->binding << ")";
    };
    operand(c.patterns[0], check->args[0]);
    operand(c.patterns[1], check->args[1]);
    operand(c.patterns[2], check->args[2]);
    operand(c.patterns[3], put->args[1]);
    operand(c.patterns[4], put->args[2]);
    operand(view, put->args[0]);
    statement << ")";
    expect(rocq::memoryStatement(plan) == statement.str(), "changed slice branch or operand");
    rocq::Document draft;
    rocq::emitMemory(plan, draft);
    const auto& claim = draft.claims.at(plan.theorem());
    expect(claim.type == statement.str() && claim.site.source == check->loc &&
               draft.memory.at(plan.theorem()) == plan.model &&
               draft.text.contains("apply EbiStorage.certify_slice_put. reflexivity."),
           "wrong slice theorem declaration");
}

void checkSliceLowering(const rocq::MemoryPlan& plan, auto mutate) {
    const auto& c = plan.function->clauses.front();
    const auto& choice = c.body.front();
    const auto& check = choice->args.front();
    const auto& good = choice->clauses[0];
    const auto& bad = choice->clauses[1];
    const auto& put = good.body.front();
    const auto& error = bad.body.front();
    // Mutate a single erased term, including terms in either pattern.
    // Rebuild its graph so the tree check must reject a self-consistent IR.
    auto change = [&](const Node& original, const std::function<void(RuntimeExpr&)>& edit) {
        mutate([&](RuntimeFunction& f) {
            auto replace = [&](auto&& self, RuntimeNode& term) -> bool {
                auto copy = std::make_shared<RuntimeExpr>(*term);
                term = copy;
                if (copy->valueId == original->valueId) {
                    edit(*copy);
                    return true;
                }
                auto visit = [&](RuntimeNode& arg) {
                    return self(self, arg);
                };
                if (std::ranges::any_of(copy->args, visit))
                    return true;
                for (auto& arm : copy->clauses)
                    if (std::ranges::any_of(arm.patterns, visit) ||
                        std::ranges::any_of(arm.body, visit))
                        return true;
                return false;
            };
            auto& row = f.clauses.front();
            expect(
                std::ranges::any_of(row.patterns, [&](auto& p) { return replace(replace, p); }) ||
                    replace(replace, row.body.front()),
                "missing erased slice operation");
            f.flow = controlFlow(f);
        });
    };
    walk(plan.function->clauses, [&](const Node& term) {
        change(term, [](auto& x) { ++x.loc.col; });
        change(term, [](auto& x) { x.type = natural(); });
        if (term->op == Op::Var)
            change(term, [](auto& x) { ++x.binding; });
        if (term->op == Op::Atom)
            change(term, [](auto& x) { x.text = "other"; });
    });
    for (const auto& op : {check, put}) {
        change(op, [](auto& x) { x.text = "checked_sub"; });
        change(op, [](auto& x) { x.module = "other"; });
        change(op, [](auto& x) { x.tail = !x.tail; });
        change(op, [](auto& x) { x.fullExpression = !x.fullExpression; });
        change(op, [](auto& x) { x.mayThrow = false; });
        change(op, [](auto& x) { x.maySuspend = false; });
        change(op, [](auto& x) { x.variant = std::make_shared<VariantAnnotation>(); });
        change(op, [](auto& x) { x.target.emplace("fake", Key{x.text, 3}, true, false); });
    }
    change(check, [](auto& x) { std::swap(x.args[1], x.args[2]); });
    change(choice, [](auto& x) { std::swap(x.clauses[0], x.clauses[1]); });
    change(choice, [](auto& x) { x.clauses[1].body = x.clauses[0].body; });
    change(choice, [](auto& x) { x.clauses[0].body = x.clauses[1].body; });
    change(choice, [](auto& x) { x.text = "maybe"; });
    change(error, [](auto& x) { x.variant.reset(); });
    auto annotation = [&](auto edit) {
        change(error, [&](auto& x) {
            auto variant = std::make_shared<VariantAnnotation>(*x.variant);
            edit(*variant);
            x.variant = variant;
        });
    };
    annotation([](auto& v) { v.op = VariantOp::Project; });
    annotation([](auto& v) { ++v.source; });
    annotation([](auto& v) { v.alternative = 0; });
    annotation([](auto& v) { v.field = 1; });
    annotation([](auto& v) { v.edges.emplace_back(); });
    annotation([](auto& v) { v.shape.origins.selected = atom("renamed"); });
    annotation([](auto& v) { v.shape.origins.possible.push_back(atom("extra")); });
    annotation([](auto& v) { v.shape.alternatives[0].tag = "other"; });
    annotation([](auto& v) { v.shape.alternatives[1].fields.front() = atom("other"); });
    mutate([](auto& f) { f.tupleExpansion = TupleExpansion::All; });
    mutate([](auto& f) { ++f.clauses.front().loc.line; });
    auto bypass = [&](Step step, unsigned value, Edge kind) {
        mutate([&](RuntimeFunction& f) {
            auto flow = std::make_shared<ControlFlow>(*f.flow);
            bool changed{};
            for (auto& p : flow->points)
                if (p.step == step && p.value == value)
                    for (auto& edge : p.edges)
                        if (edge.kind == kind) {
                            edge.destination = flow->entries.front();
                            changed = true;
                        }
            expect(changed, "missing slice edge");
            f.flow = flow;
        });
    };
    for (auto kind : {Edge::Failure, Edge::Success}) {
        bypass(Step::Match, good.patterns.front()->valueId, kind);
        bypass(Step::Match, bad.patterns.front()->valueId, kind);
    }
    bypass(Step::Evaluate, put->valueId, Edge::Exception);
    bypass(Step::Evaluate, put->valueId, Edge::Resume);
    bypass(Step::Evaluate, error->valueId, Edge::Next);
    bypass(Step::Result, choice->valueId, Edge::Next);
}

void checkSliceSource(Function& f, const std::function<void()>& inspect) {
    auto& row = f.clauses.front();
    auto& choice = row.body.front();
    auto& check = choice->args.front();
    auto change = [&](auto& field, auto replacement,
                      std::string_view reason = "E_MEMORY_UNSUPPORTED:") {
        auto original = std::exchange(field, std::move(replacement));
        reject(reason, inspect);
        field = std::move(original);
    };
    constexpr std::string_view proof = "E_MEMORY_PROOF:";
    change(f.exported, true);
    for (auto& input : f.sig->inputs)
        change(input, natural());
    change(f.sig->output, atom("ok"));
    change(choice->text, "maybe");
    change(choice->clauses, Clauses{choice->clauses[1], choice->clauses[0]});
    auto& success = choice->clauses[0];
    auto& failure = choice->clauses[1];
    auto selected = success.patterns.front()->args.back();
    auto store = success.body.front();
    change(success.guards, std::vector<Nodes>{{store}});
    change(failure.body, Nodes{failure.body.front(), failure.body.front()});
    change(success.body, Nodes{store, store});
    change(success.patterns.front()->args[0]->text, "error");
    change(selected->binding, row.patterns.front()->binding);
    change(check->args[1], check->args[2]);
    change(store->args[1], check->args[1]);
    for (auto& term : {failure.patterns.front(), failure.body.front()}) {
        change(term->args[0]->text, "ok");
        change(term->args[1]->text, "other");
    }
    for (auto& op : {check, store}) {
        change(op->text, "checked_sub");
        change(op->module, "other");
        change(op->target, &f);
        change(op->explicitAllocation, true);
        change(op->preserveEvaluation, true);
        change(op->erased, true);
        change(op->loc.col, op->loc.col + 1, proof);
    }
    walk(f.clauses, [&](const Node& term) {
        change(term->type, natural(), proof);
        change(term->valueId, 0u);
        if (term->op == Op::Var) {
            change(term->binding, term->binding + 1);
            change(term->text, "OtherBinding");
        } else
            change(term->binding, 9u);
    });
    // Simultaneous renamings can preserve equality at every use. They
    // must still respect the order of the source identities in the proof.
    auto swapBindings = [&] {
        std::swap(row.patterns[1]->binding, row.patterns[2]->binding);
        std::swap(check->args[1]->binding, check->args[2]->binding);
    };
    swapBindings();
    reject("E_MEMORY_UNSUPPORTED:", inspect);
    swapBindings();
    std::swap(check->args[1]->valueId, check->args[2]->valueId);
    reject("E_MEMORY_UNSUPPORTED:", inspect);
    std::swap(check->args[1]->valueId, check->args[2]->valueId);

    auto effects = [&](auto edit) {
        auto updated = std::make_shared<EffectSummary>(*f.effects);
        edit(*updated);
        change(f.effects, updated, proof);
    };
    change(f.effects, nullptr, proof);
    effects([](auto& e) { e.now.terms.clear(); });
    effects([](auto& e) { e.child = e.now; });
    effects([](auto& e) { e.latent["callback"] = e.now; });
    effects([](auto& e) { e.contexts.emplace_back(); });
    effects([&](auto& e) { e.expressions.erase(check->valueId); });
    effects([&](auto& e) { e.expressions.at(selected->valueId).now = e.now; });
    for (auto& op : {choice, check, store})
        effects([&](auto& e) { e.expressions.at(op->valueId).now.terms.clear(); });
    effects([&](auto& e) { e.expressions.at(store->valueId).now = e.now; });
}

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
    const bool slice = test.model == "slice-put-v1";
    const bool mut = slice || test.model == "write-mut-v1";
    const bool borrowed = mut || test.model == "read-at-v1";
    const bool after = test.model == "cell-after-v1";
    expect(plan.name() == test.model && plan.valueId && plan.resource && plan.release != borrowed &&
               plan.dropped == (borrowed ? 0 : plan.resource),
           "wrong plan");
    auto statement = rocq::memoryStatement(plan);
    expect(statement.starts_with("EbiStorage."), "wrong proof language");
    const bool dynamic = test.model == "write-at-v1";
    if (after) {
        if (test.module == "cell_after")
            expect(readFile(root / "cell_after.memory") == readFile(manifest),
                   "wrong protected allocation selection");
        checkAfterSites(plan);
    }
    if (dynamic) {
        expect(readFile(root / (test.module + ".memory")) == readFile(manifest),
               "wrong dynamic write selection");
        const auto& update = *plan.function->contract->update;
        const auto& write = update.checkedWrite;
        expect(update.input == 0 && write && write->offsetInput == 1 && !write->offset &&
                   write->data == 2 && write->write == plan.valueId &&
                   write->cleanup == plan.failure && write->result == plan.success &&
                   dumpUpdate(update).contains(" offset=arg2 length=byte_size(arg3)"),
               "missing dynamic write candidate or wrong argument origin");
        expect(statement.starts_with("EbiStorage.write_at_contract (EbiStorage.Sites ") &&
                   plan.scope().contains("offset=input-2:u64 binary-input=3") &&
                   plan.scope().ends_with("runtime=unbound"),
               "lost input offset or overstated the proof");

        // Distinct versions can preserve the original parameter. The proof
        // still identifies each actual use and rejects a stale binding.
        auto aliases = options;
        auto path = tmp.path() / "write_at.ebi";
        aliases.sources = {path};
        writeFile(path, R"(-module(write_at).
-export_ebi([set/3]).
-spec set(unique(buffer()), u64(), binary()) -> buffer().
set(B, Offset, Data) ->
    K = Offset, Bytes = Data, Offset := K, Data := Bytes,
    ok = ebi_mem:write(B, Offset, Data),
    B.
)");
        Program aliased;
        auto lowered = lower(checkProgram(aliased, aliases));
        const auto selected = rocq::memoryPlan(aliased, manifest);
        rocq::checkMemoryLowering(selected, lowered);
        const auto& clause = selected.function->clauses.front();
        const auto& op = clause.body.at(clause.body.size() - 2)->args.at(1);
        for (size_t i : {1, 2}) {
            auto& operand = op->args.at(i);
            auto binding = operand->binding;
            expect(binding != clause.patterns[i]->binding, "missing input version");
            operand->binding = clause.patterns[i]->binding;
            reject("E_MEMORY_UNSUPPORTED:", [&] { rocq::memoryPlan(aliased, manifest); });
            operand->binding = binding;
        }
    }
    if (slice) {
        auto request = row + test.site;
        auto [module, name] = rocq::memorySubject(manifest, request);
        expect(module == test.module && name == test.module + ":" + test.entry + "/5" &&
                   rocq::memoryStatement(rocq::memoryPlan(program, manifest, request)) == statement,
               "changed replay selection");
        for (const auto& site : {"6:5", "7:19", "8:27"})
            reject("E_MEMORY_MANIFEST:", [&] { rocq::memoryPlan(program, manifest, row + site); });
        auto missing = runtime;
        missing.needsMemory = false;
        reject("E_MEMORY_LOWERING:", [&] { rocq::checkMemoryLowering(plan, missing); });
    }
    if (borrowed) {
        const auto claim = mut ? "EbiStorage.write_mut_contract (EbiStorage.MutSites "
                               : "EbiStorage.read_at_contract (EbiStorage.ReadSites ";
        const auto inputs = mut ? "input=1:borrow_mut offset=input-2:u64 binary-input=3"
                                : "input=1:borrow offset=input-2:u64 length=input-3:u64";
        expect(readFile(root / (test.module + ".memory")) == readFile(manifest),
               "wrong borrowed operation selection");
        if (slice)
            checkSliceSites(plan);
        else
            expect(statement.starts_with(claim) && plan.scope().contains(inputs) &&
                       plan.scope().contains("owner=preserved release=none") &&
                       plan.scope().ends_with("runtime=unbound") && plan.success == plan.valueId &&
                       plan.failure == plan.valueId && rocq::writesInput(plan.model) == mut,
                   "lost direct result, input order or proof scope");

        // In the small fixtures the formal's value ID happens to equal its
        // binding ID. Add an earlier helper to separate the two namespaces.
        auto shifted = options;
        auto source = tmp.path() / (test.module + ".ebi");
        writeFile(source, readFile(options.sources.front()) +
                              "\n-spec ahead(u64()) -> u64().\nahead(A) -> A.\n");
        shifted.sources = {source};
        Program indexed;
        auto lowered = lower(checkProgram(indexed, shifted));
        auto selected = rocq::memoryPlan(indexed, manifest);
        rocq::checkMemoryLowering(selected, lowered);
        auto signature = rocq::memoryStatement(selected);
        auto& clause = selected.function->clauses.front();
        expect(selected.valueId != plan.valueId, "unchanged operation ID in reindexed fixture");
        if (slice)
            checkSliceSites(selected);
        for (size_t i = 0; i < clause.patterns.size(); ++i) {
            auto& formal = clause.patterns[i];
            auto& body = clause.body.front();
            auto& use = !slice  ? body->args[i]
                        : i < 3 ? body->args.front()->args[i]
                                : body->clauses.front().body.front()->args[i - 2];
            auto term = "(EbiStorage.Operand " + std::to_string(formal->valueId) + " " +
                        std::to_string(formal->binding) + " " + std::to_string(use->valueId) + " " +
                        std::to_string(use->binding) + ")";
            expect(formal->binding != formal->valueId && signature.contains(term),
                   "lost parameter, binding or operand occurrence");
        }
    }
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
    changedSelection([](auto& p) { p.release = !p.release; });
    changedSelection([](auto& p) { ++p.dropped; });
    if (borrowed)
        changedSelection([](auto& p) { p.model = rocq::MemoryModel::WriteAt; });
    if (dynamic)
        changedSelection([](auto& p) { p.model = rocq::MemoryModel::Write; });
    if (test.model == "write-v1")
        changedSelection([](auto& p) { p.model = rocq::MemoryModel::WriteAt; });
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
    if (test.model == "write-v1" || dynamic || replace) {
        modifyPlan([](auto& c) { c.update.reset(); });
        modifyPlan([](auto& c) {
            auto relation = std::make_shared<UpdateRelation>(*c.update);
            std::swap(relation->steps.front().arguments.front(),
                      relation->steps.front().arguments.back());
            c.update = relation;
        });
    }
    if (dynamic) {
        modifyPlan([](auto& c) {
            auto relation = std::make_shared<UpdateRelation>(*c.update);
            relation->checkedWrite.reset();
            c.update = relation;
        });
        for (auto source :
             {std::optional<size_t>{}, std::optional<size_t>{0}, std::optional<size_t>{2}})
            modifyPlan([&](auto& c) {
                auto relation = std::make_shared<UpdateRelation>(*c.update);
                relation->checkedWrite->offsetInput = source;
                c.update = relation;
            });
    }
    if (dynamic || borrowed || after) {
        modifyPlan([](auto& c) { c.events[1].loan = 0; });
        modifyPlan([](auto& c) { c.inputs[1].type = natural(); });
        mutant(test.entry, [](auto& f) { f.inputs[1] = natural(); });
        for (auto kind : {Edge::Failure, Edge::Exception, Edge::Resume}) {
            mutant(test.entry, [&](auto& f) {
                auto flow = std::make_shared<ControlFlow>(*f.flow);
                auto& clause = f.clauses.front();
                auto id = kind == Edge::Failure
                              ? (borrowed ? clause.patterns.front() : clause.body.front())->valueId
                              : plan.valueId;
                size_t removed{};
                for (auto& point : flow->points)
                    if (point.value == id)
                        removed += std::erase_if(point.edges,
                                                 [kind](auto& edge) { return edge.kind == kind; });
                expect(removed == 1, "missing baseline operation or match edge");
                f.flow = flow;
            });
        }
    }
    if (test.model == "write-v1" || dynamic || replace) {
        modifyPlan([&](auto& c) {
            auto relation = std::make_shared<UpdateRelation>(*c.update);
            if (dynamic)
                relation->checkedWrite->data = 1;
            else
                relation->checkedWrite->offsetInput = 1;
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
    if (borrowed) {
        modifyPlan(
            [&](auto& c) { c.inputs[0].permission = mut ? Permission::Read : Permission::Write; });
        modifyPlan([](auto& c) { c.inputs[0].permission = Permission::Own; });
        modifyPlan([](auto& c) { c.inputs[0].explicitMode = !c.inputs[0].explicitMode; });
        modifyPlan([](auto& c) { c.events[1].action = Action::Move; });
        modifyPlan([&](auto& c) { c.events[1].source = mut ? "ebi_mem:read" : "ebi_mem:write"; });
        modifyPlan([](auto& c) { ++c.events[1].resource; });
        modifyPlan([](auto& c) { ++c.events[1].valueId; });
        modifyPlan([](auto& c) { c.initializedCalls.insert(1); });
        modifyPlan(
            [](auto& c) { c.cleanups[c.events[0].valueId].push_back({c.events[0].resource}); });
        modifyPlan([](auto& c) { c.update = std::make_shared<UpdateRelation>(); });
    } else {
        modifyPlan([](auto& c) { c.cleanups.clear(); });
        modifyPlan([](auto& c) { ++c.cleanups.begin()->second.front().resource; });
        modifyPlan([](auto& c) {
            auto& d = c.cleanups.begin()->second.front();
            d.exceptionOnly = !d.exceptionOnly;
        });
    }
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
    if (slice) {
        modifyPlan([](auto& c) { c.mayThrow = false; });
        modifyPlan([](auto& c) { c.pure = true; });
        modifyPlan([](auto& c) { c.total = true; });
        modifyPlan([](auto& c) { c.mayDiverge = !c.mayDiverge; });
        checkSliceLowering(plan, [&](auto edit) { mutant(test.entry, edit); });
    } else if (borrowed) {
        const auto name = mut ? "write" : "read";
        operation(test.entry, "ebi_mem", name, foreign);
        operation(test.entry, "ebi_mem", name, [](auto& e) { std::swap(e.args[1], e.args[2]); });
        operation(test.entry, "ebi_mem", name, [](auto& e) { e.tail = false; });
        operation(test.entry, "ebi_mem", name, [&](auto& e) { e.text = mut ? "read" : "write"; });
        operation(test.entry, "ebi_mem", name, [](auto& e) { e.type = ty(K::Binary); });
        operation(test.entry, "ebi_mem", name, [](auto& e) { e.mayThrow = false; });
        operation(test.entry, "ebi_mem", name, [](auto& e) { e.gc = e.loc; });
        operation(test.entry, "ebi_mem", name,
                  [](auto& e) { e.variant = std::make_shared<VariantAnnotation>(); });
        operation(test.entry, "ebi_mem", name, [](auto& e) { e.args[2] = e.args[1]; });
    } else if (after) {
        for (auto name : {"alloc", "load", "free"})
            operation(test.entry, "ebi_heap", name, foreign);
        operation(test.entry, "ebi_heap", "load", [](auto& e) { e.type = natural(); });
        operation(test.entry, "ebi_heap", "free", [](auto& e) { e.text = "take"; });
        operation(test.entry, "ebi_heap", "alloc",
                  [](auto& e) { e.variant = std::make_shared<VariantAnnotation>(); });
        mutant(test.entry, [](auto& fn) {
            auto& body = fn.clauses.front().body;
            auto changed = std::make_shared<RuntimeExpr>(*body.back());
            std::swap(changed->args[0], changed->args[2]);
            body.back() = changed;
            fn.flow = controlFlow(fn);
        });
        modifyPlan([](auto& c) { c.mayThrow = false; });
        modifyPlan([](auto& c) { c.events[2].action = Action::Read; });
        modifyPlan([](auto& c) { c.cleanups.begin()->second.front().path.clear(); });
        modifyPlan([](auto& c) { c.pendingCleanups = c.cleanups; });
        const auto& attempt = plan.function->clauses.front().body.back();
        const auto& division = attempt->args[0]->args.front();
        const auto load = division->args[0]->valueId;
        const auto release = attempt->args[2]->args.front()->valueId;
        auto changeFlow = [&](Step step, unsigned site, Edge kind, auto edit) {
            mutant(test.entry, [&](RuntimeFunction& fn) {
                auto graph = std::make_shared<ControlFlow>(*fn.flow);
                fn.flow = graph;
                unsigned found{};
                for (PointId id = 0; id < graph->points.size(); ++id) {
                    auto& p = graph->points[id];
                    if (p.step != step || p.value != site)
                        continue;
                    for (auto& e : p.edges)
                        if (e.kind == kind) {
                            edit(*graph, id, e);
                            ++found;
                        }
                }
                expect(found == 1, "missing protected edge");
            });
        };
        auto bypass = [](Step destination) {
            return [destination](ControlFlow& graph, PointId, FlowEdge& edge) {
                auto p = std::ranges::find(graph.points, destination, &FlowPoint::step);
                expect(p != graph.points.end(), "missing destination");
                edge.destination = p - graph.points.begin();
            };
        };
        changeFlow(Step::Match, plan.failure, Edge::Failure, bypass(Step::Pending));
        changeFlow(Step::Evaluate, load, Edge::Exception, bypass(Step::Unwind));
        changeFlow(Step::Evaluate, division->valueId, Edge::Exception, bypass(Step::Unwind));
        changeFlow(Step::Pending, plan.success, Edge::Success, bypass(Step::Return));
        changeFlow(Step::Pending, plan.success, Edge::Exception, bypass(Step::Unwind));
        changeFlow(Step::Pending, plan.success, Edge::Exception,
                   [](auto& g, auto id, auto&) { g.points[id].writes.clear(); });
        changeFlow(Step::Evaluate, release, Edge::Resume,
                   [](auto&, auto id, auto& edge) { edge.destination = id; });
        changeFlow(Step::Evaluate, release, Edge::Resume, [&](auto& g, auto id, auto&) {
            g.live.at(id).erase({LogicalRef::Pending, plan.success});
        });
        changeFlow(Step::Evaluate, release, Edge::Exception, bypass(Step::Resume));
        changeFlow(Step::Resume, plan.success, Edge::Rethrow, bypass(Step::Return));
        changeFlow(Step::Resume, plan.success, Edge::Deliver, bypass(Step::Unwind));
    } else if (test.model == "cell-swap-v1") {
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
        if (dynamic) {
            operation(test.entry, "ebi_mem", "write", [](auto& e) {
                auto arg = std::make_shared<RuntimeExpr>(*e.args[1]);
                arg->op = Op::Int;
                arg->text = "0";
                arg->type = integer(0);
                arg->binding = 0;
                e.args[1] = arg;
            });
            operation(test.entry, "ebi_mem", "write",
                      [](auto& e) { std::swap(e.args[1], e.args[2]); });
            for (size_t i : {1, 2})
                operation(test.entry, "ebi_mem", "write", [i](auto& e) {
                    auto arg = std::make_shared<RuntimeExpr>(*e.args[i]);
                    arg->binding = e.args.front()->binding;
                    e.args[i] = arg;
                });
        }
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
    if (dynamic) {
        auto original = contract->update;
        auto bad = std::make_shared<UpdateRelation>(*original);
        contract->update = bad;
        bad->checkedWrite.reset();
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        *bad = *original;
        bad->checkedWrite->offsetInput.reset();
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        bad->checkedWrite->offsetInput = 0;
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        bad->checkedWrite->offsetInput = 2;
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        *bad = *original;
        bad->checkedWrite->data = 1;
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        *bad = *original;
        ++bad->steps.front().arguments[1];
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        contract->update = original;
    }
    if (borrowed || after) {
        auto saved = *contract;
        auto refused = [&](auto edit) {
            edit(*contract);
            reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
            *contract = saved;
        };
        refused([](auto& c) { c.inputs[0].permission = Permission::Own; });
        refused(
            [&](auto& c) { c.inputs[0].permission = mut ? Permission::Read : Permission::Write; });
        refused([](auto& c) { c.inputs[0].explicitMode = !c.inputs[0].explicitMode; });
        refused([&](auto& c) { c.events[1].action = mut ? Action::Read : Action::Write; });
        refused([](auto& c) { c.events[1].source = "another operation"; });
        refused([](auto& c) { c.events[0].source = "argument 2"; });
        refused([](auto& c) { c.events[0].loan = 1; });
        refused([](auto& c) { ++c.events[1].resource; });
        refused([](auto& c) { ++c.events[1].valueId; });
        refused([](auto& c) { c.update = std::make_shared<UpdateRelation>(); });
        refused([](auto& c) { c.resultSources.insert("argument 1"); });
        if (slice) {
            for (auto& event : contract->events)
                event.resource = 17;
            contract->events[1].loan = 9;
            auto renumbered = rocq::memoryPlan(program, manifest);
            checkSliceSites(renumbered);
            reject("E_MEMORY_LOWERING:", [&] { rocq::checkMemoryLowering(renumbered, runtime); });
            *contract = saved;
            refused([](auto& c) { c.events.pop_back(); });
            refused([](auto& c) { c.events.push_back(c.events.back()); });
            refused([](auto& c) { c.events[0].resource = 0; });
            refused([](auto& c) { ++c.events[0].loc.line; });
            refused([](auto& c) { ++c.events[1].loc.line; });
            refused([](auto& c) { c.events[1].loan = 0; });
            refused([](auto& c) { c.events[1].action = Action::Drop; });
            refused([](auto& c) { c.inputs[3].permission = Permission::Read; });
            refused([](auto& c) { c.inputs[4].type = natural(); });
            refused([](auto& c) { c.output.permission = Permission::Own; });
            refused([](auto& c) { c.mayThrow = false; });
            refused([](auto& c) { c.total = true; });
            refused([](auto& c) { c.pure = true; });
            refused([](auto& c) { c.initializedCalls.insert(1); });
            refused([](auto& c) { c.directForward = 0; });
            refused([](auto& c) { c.forwardDrops.push_back(1); });
            refused([](auto& c) { c.argumentCleanups[1].push_back({1}); });
            refused([](auto& c) { c.boundCleanups[1].push_back({1}); });
            refused([](auto& c) { c.pendingCleanups[1].push_back({1}); });
            checkSliceSource(fn, [&] { rocq::memoryPlan(program, manifest); });
        } else if (after) {
            // Both source fixtures happen to have resource 1 and loan 1.
            // Valid renumbering must change the theorem, and a stale erased
            // program with the old identities must then fail to match it.
            for (auto& event : contract->events)
                event.resource = 17;
            contract->cleanups.begin()->second.front().resource = 17;
            contract->events[1].loan = 9;
            const auto renumbered = rocq::memoryPlan(program, manifest);
            checkAfterSites(renumbered);
            reject("E_MEMORY_LOWERING:", [&] { rocq::checkMemoryLowering(renumbered, runtime); });
            *contract = saved;
            refused([](auto& c) { c.mayThrow = false; });
            refused([](auto& c) { c.events[2].action = Action::Drop; });
            refused([](auto& c) { ++c.events[2].resource; });
            refused([](auto& c) { c.events[2].source = "ebi_heap:take"; });
            refused([](auto& c) { c.events[2].loan = c.events[1].loan; });
            refused([](auto& c) { c.events[3].source = "scope"; });
            refused([](auto& c) { c.cleanups.begin()->second.front().exceptionOnly = false; });
            refused([](auto& c) { c.cleanups.begin()->second.front().path[0].tags = {"error"}; });
            refused(
                [](auto& c) { c.cleanups.begin()->second.front().path[0].tags.insert("error"); });
            refused([](auto& c) { c.cleanups.begin()->second.front().path[0].tags.clear(); });
            refused([](auto& c) { c.pendingCleanups = c.cleanups; });
            refused([](auto& c) { c.cleanups.begin()->second.push_back({c.events[0].resource}); });
            auto& attempt = fn.clauses.front().body.back();
            auto& division = attempt->args[0]->args.front();
            auto& handler = attempt->args[1];
            auto& release = attempt->args[2]->args.front();
            for (const auto& use :
                 {division->args[0]->args[0], division->args[1], release->args[0]}) {
                auto id = use->binding;
                ++use->binding;
                reject("E_MEMORY_UNSUPPORTED:", [&] { rocq::memoryPlan(program, manifest); });
                use->binding = id;
            }
            handler->clauses.emplace_back();
            reject("E_MEMORY_UNSUPPORTED:", [&] { rocq::memoryPlan(program, manifest); });
            handler->clauses.clear();
            const auto type = division->type;
            division->type = natural();
            reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
            division->type = type;
        } else {
            auto& operands = fn.clauses.front().body[0]->args;
            std::swap(operands[1], operands[2]);
            reject("E_MEMORY_UNSUPPORTED:", [&] { rocq::memoryPlan(program, manifest); });
            std::swap(operands[1], operands[2]);
        }
    }
    if (dynamic || (borrowed && !slice) || after) {
        auto loan = contract->events[1].loan;
        contract->events[1].loan = 0;
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        contract->events[1].loan = loan;
        auto& clause = fn.clauses.front();
        auto& args = borrowed ? clause.body.front()->args : clause.body.front()->args[1]->args;
        for (auto& arg : args) {
            auto id = arg->binding;
            ++arg->binding;
            reject("E_MEMORY_UNSUPPORTED:", [&] { rocq::memoryPlan(program, manifest); });
            arg->binding = id;
        }
        auto& offset = clause.patterns[1];
        auto type = offset->type;
        offset->type = natural();
        reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
        offset->type = type;
    }
    if (test.model == "write-v1" || dynamic || replace) {
        auto original = contract->update;
        auto bad = std::make_shared<UpdateRelation>(*original);
        contract->update = bad;
        expect(bad->checkedWrite.has_value(), "missing checked write");
        if (!dynamic) {
            bad->checkedWrite->offsetInput = 1;
            reject("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
            *bad = *original;
        }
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
    if (borrowed)
        contract->cleanups[plan.valueId].push_back({plan.resource});
    else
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
                                     {"cell-after-v1", "typed_native", "guarded", "55:14", 2},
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
    exercise(fs::path(argv[1]).parent_path() / "rocq",
             {"write-at-v1", "write_at", "set", "6:10", 3});
    exercise(fs::path(argv[1]).parent_path() / "rocq",
             {"read-at-v1", "read_at", "fetch", "6:5", 3});
    exercise(fs::path(argv[1]).parent_path() / "rocq",
             {"write-mut-v1", "write_mut", "put", "6:5", 3});
    exercise(fs::path(argv[1]).parent_path() / "rocq",
             {"slice-put-v1", "slice_put", "put", "6:10", 5});
    exercise(fs::path(argv[1]).parent_path() / "rocq",
             {"cell-after-v1", "cell_after", "guarded", "7:14", 2});
    auto demo = fs::path(argv[1]).parent_path().parent_path() / "examples" / "heap";
    Options options;
    options.action = "verify";
    options.sources = {demo / "heap_demo.ebi", demo / "checked_update.ebi",
                       demo / "checked_offset.ebi"};
    Program program;
    auto runtime = lower(checkProgram(program, options));
    for (auto name : {"swap.memory", "replace.memory", "write.memory", "encode.memory",
                      "checked_update.memory", "checked_offset.memory"}) {
        const auto plan = rocq::memoryPlan(program, demo / name);
        rocq::checkMemoryLowering(plan, runtime);
        std::cout << "PASS examples/heap " << name << '\n';
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
