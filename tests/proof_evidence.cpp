#include "ebi/checker.hpp"
#include "ebi/rocq.hpp"
#include "ebi/rocq_memory.hpp"

#include <iostream>
#include <type_traits>

using namespace ebi;

static_assert(!std::is_constructible_v<Verified, const Program&, ProofEvidence>);

namespace {
void expectError(std::string_view code, auto attempt) {
    try {
        attempt();
    } catch (const Error& e) {
        if (std::string_view(e.what()).contains(code))
            return;
        throw;
    }
    throw Error("accepted invalid proof evidence, expected " + std::string(code));
}

void exercise(const VerificationUnit& unit, const Function& f) {
    auto name = rocq::functionName(f);
    ProofReport good;
    good.definitions.emplace(&f, name);
    good.declarations.emplace(name, ProofDeclaration{9, f.loc});
    for (auto& goal : unit.obligations) {
        auto key = "ebi_goal_" + std::to_string(goal.id);
        if (!goal.definition)
            good.declarations.emplace(key,
                                      ProofDeclaration{10 + static_cast<int>(goal.id), goal.loc});
        good.goals.emplace(goal.id, goal.definition ? name : key);
    }
    // Two different checked uses in a single dependent definition are valid.
    checkEvidence(unit, good);
    auto reject = [&](auto edit) {
        auto changed = good;
        edit(changed);
        expectError("E_PROOF_EVIDENCE", [&] { checkEvidence(unit, changed); });
    };
    reject([](auto& p) { p.definitions.clear(); });
    reject([&](auto& p) { p.definitions.at(&f) = "ebi_goal_1"; });
    reject([&](auto& p) { p.declarations.erase(name); });
    reject([&](auto& p) { p.declarations.at(name).line = 0; });
    reject([&](auto& p) { ++p.declarations.at(name).source.col; });
    reject([&](auto& p) { p.declarations.at(name).axioms.push_back("unverified"); });
    reject([](auto& p) { p.goals.erase(1); });
    reject([](auto& p) { p.goals.erase(3); });
    reject([](auto& p) { std::swap(p.goals.at(1), p.goals.at(2)); });
    reject([](auto& p) { ++p.declarations.at("ebi_goal_1").source.line; });
    reject([](auto& p) { p.goals.emplace(5, "ebi_goal_1"); });
    reject([&](auto& p) { p.declarations.emplace("other", p.declarations.at(name)); });
    reject([](auto& p) { p.memory.insert("ebi_memory_reserve"); });
    reject([](auto& p) { p.declarations.at("ebi_goal_1").axioms.push_back("unverified"); });
}

void families() {
    Program p;
    auto& first = p.modules["left"].aliases[{"chain", 2}];
    first.key = {"chain", 2};
    first.module = "left";
    first.loc = {"left.ebi", 4, 7};
    first.inductive = true;
    auto& second = p.modules["right"].aliases[first.key] = first;
    second.module = "right";
    second.loc.file = "right.ebi";
    VerificationUnit unit(p, {});
    ProofReport report;
    auto left = rocq::familyName(first);
    auto right = rocq::familyName(second);
    auto reject = [&] {
        expectError("E_PROOF_EVIDENCE", [&] { checkEvidence(unit, report); });
    };
    report.declarations.emplace(left, ProofDeclaration{42, first.loc});
    reject();
    report.declarations.emplace(right, ProofDeclaration{48, first.loc});
    reject();
    report.declarations.at(right).source = second.loc;
    checkEvidence(unit, report);
    report.declarations.at(left).axioms.push_back("unchecked");
    reject();
}

void lawEvidence(const fs::path& root) {
    Program p;
    p.load({root / "choice.ebi", root / "outcome.ebi"});
    p.resolve();
    Checker(p).run();
    const VerificationUnit unit(p, {});
    auto emit = [](const VerificationUnit& input) {
        rocq::Document doc;
        for (const auto& plan : input.laws)
            rocq::emitLaws(plan, doc);
        ProofReport report;
        report.laws = doc.laws;
        for (const auto& [name, claim] : doc.claims)
            report.declarations.emplace(name, ProofDeclaration{claim.line, claim.site.source});
        return report;
    };
    auto report = emit(unit);
    if (report.declarations.size() != 34 || report.laws.size() != 24)
        throw Error("missing example laws");
    checkEvidence(unit, report);
    auto reject = [&](auto edit) {
        auto changed = report;
        edit(changed);
        expectError("E_PROOF_EVIDENCE", [&] { checkEvidence(unit, changed); });
    };
    reject([](auto& r) { r.laws.erase(r.laws.begin()); });
    reject([](auto& r) { r.laws.emplace("spurious", "el_option"); });
    reject([](auto& r) { std::swap(r.laws.begin()->second, r.laws.rbegin()->second); });
    reject([](auto& r) { r.declarations.erase(r.declarations.begin()); });
    reject([](auto& r) { r.declarations.begin()->second.axioms.emplace_back("unchecked"); });
    reject([](auto& r) { ++r.declarations.begin()->second.source.line; });

    // A broken producer can lose both the declaration and the matching
    // evidence. The original program still requires the whole law group.
    auto omit = [&](auto edit) {
        auto broken = unit;
        edit(broken.laws);
        expectError("E_PROOF_EVIDENCE", [&] { checkEvidence(broken, emit(broken)); });
    };
    omit([](auto& plans) { plans.clear(); });
    omit([](auto& plans) { plans.pop_back(); });
    omit([](auto& plans) { plans.front().declarations.pop_back(); });
    omit([](auto& plans) {
        auto& ds = plans.front().declarations;
        ds.erase(ds.begin());
    });
    omit([](auto& plans) { plans.back().declarations.back().property = "LawfulMonad.renamed"; });
    omit([](auto& plans) { ++plans.back().declarations.front().loc.col; });
    omit([](auto& plans) { std::swap(plans.front().instance, plans.back().instance); });
}

void memoryBatch() {
    Program p;
    VerificationUnit unit(p, {});
    ProofReport report;
    for (int i : {1, 2}) {
        auto plan = std::make_shared<rocq::MemoryPlan>();
        plan->allocation = {i == 1 ? "a.ebi" : "b.ebi", 6, 10};
        unit.memory.push_back(plan);
        auto name = "ebi_memory_reserve_" + std::to_string(i);
        report.memory.insert(name);
        report.declarations.emplace(name, ProofDeclaration{40 + i, plan->allocation});
    }
    checkEvidence(unit, report);
    auto reject = [&](auto edit) {
        auto changed = report;
        edit(changed);
        expectError("E_PROOF_EVIDENCE", [&] { checkEvidence(unit, changed); });
    };
    reject([](auto& r) { r.memory.erase("ebi_memory_reserve_1"); });
    reject([](auto& r) { r.memory.insert("ebi_memory_reserve"); });
    reject([](auto& r) { r.declarations.erase("ebi_memory_reserve_2"); });
    reject([](auto& r) {
        std::swap(r.declarations.at("ebi_memory_reserve_1"),
                  r.declarations.at("ebi_memory_reserve_2"));
    });
    reject([](auto& r) {
        r.declarations.at("ebi_memory_reserve_2").axioms.emplace_back("unchecked");
    });
}
} // namespace

int main(int argc, char** argv) try {
    Program p;
    Function f;
    f.module = "proofs";
    f.key = {"check", 1};
    f.mode = Mode::Total;
    f.loc = {"proofs.ebi", 4, 1};
    p.order.push_back(&f);
    for (unsigned id = 1; id <= 4; ++id) {
        Obligation goal;
        goal.id = id;
        goal.loc = {"proofs.ebi", 4 + static_cast<int>(id), 3};
        goal.context = f.name();
        goal.goal = {"=", integer(1), integer(1)};
        if (id > 1)
            goal.dependencies.push_back(id - 1);
        if (id > 2)
            goal.definition = &f;
        p.obligations.push_back(std::move(goal));
    }
    const VerificationUnit original(p, {});
    auto malformed = [&](auto edit, std::string_view code = "E_PROOF_EVIDENCE") {
        auto changed = p;
        edit(changed);
        expectError(code, [&] { VerificationUnit invalid(changed, {}); });
    };
    malformed([](auto& q) { q.obligations.erase(q.obligations.begin()); });
    malformed([](auto& q) { q.obligations[2].id = 2; });
    malformed([](auto& q) { q.order.clear(); });
    for (unsigned id : {0, 2, 3, 5})
        malformed([&](auto& q) { q.obligations[1].dependencies = {id}; }, "E_PROOF_DEPENDENCY");
    p.obligations.clear();
    p.order.clear();
    if (original.obligations.size() != 4 || original.order.size() != 1)
        throw Error("lost frozen proof sites");
    exercise(original, f);
    families();
    lawEvidence(argc == 2 ? fs::path(argv[1]) : fs::path("examples/laws"));
    memoryBatch();
    std::cout << "PASS source ids, dependency order and exact proof coverage\n";
} catch (const Error& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
