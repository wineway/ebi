#include "ebi/rocq.hpp"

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
    reject([](auto& p) { p.memory = "ebi_memory_reserve"; });
    reject([](auto& p) { p.declarations.at("ebi_goal_1").axioms.push_back("unverified"); });
}
} // namespace

int main() try {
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
    std::cout << "PASS source ids, dependency order and exact proof coverage\n";
} catch (const Error& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
