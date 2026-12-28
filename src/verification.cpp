#include "ebi/verification.hpp"

#include "ebi/interface.hpp"
#include "ebi/rocq.hpp"
#include "ebi/rocq_memory.hpp"
#include "rocq_tuple_all.hpp"

#include <algorithm>

namespace ebi {
VerificationUnit::VerificationUnit(const Program& p, const Options& options)
    : program(p), obligations(p.obligations), order(p.order.begin(), p.order.end()),
      wordBits(p.wordBits), layout(p.layoutAbiName) {
    for (auto* f : order)
        if (f->pure())
            definitions.push_back(f);
    for (auto& [_, module] : p.modules)
        for (auto& [key, alias] : module.aliases)
            if (alias.inductive)
                inductives.push_back(&alias);
    // A proof about a deleted path must never be its own justification.
    // Definitions have their own recursion checks in Rocq.
    ObligationId next = 1;
    for (auto& goal : obligations) {
        if (goal.id != next++)
            fail(goal.loc, "E_PROOF_EVIDENCE: duplicated or missing source obligation");
        for (auto dep : goal.dependencies)
            if (!dep || dep >= goal.id)
                fail(goal.loc, "E_PROOF_DEPENDENCY: unresolved prerequisite of " + goal.describe());
        if (goal.definition && std::ranges::find(definitions, goal.definition) == definitions.end())
            fail(goal.loc, "E_PROOF_EVIDENCE: obligation references an unchecked definition");
    }
    // Every origin is checked before deduplication, including both sides of
    // a diamond. The order of imports and manifest paths is not evidence.
    std::map<std::string, std::shared_ptr<const rocq::MemoryPlan>> selected;
    std::set<const Function*> entries;
    auto include = [&](std::shared_ptr<const rocq::MemoryPlan> plan) {
        const auto& f = *plan->function;
        if (options.emitInterface && !f.checkedExport && !f.exported)
            fail(plan->allocation, "E_INTERFACE_MEMORY: selected function must be exported");
        auto request = memoryRequest(*plan);
        auto [it, added] = selected.emplace(request.selection, plan);
        if (added ? !entries.insert(&f).second : memoryRequest(*it->second) != request)
            fail(plan->allocation, "E_INTERFACE_MEMORY: conflicting memory contracts for " + f.name());
    };
    if (p.packages)
        for (auto& plan : p.packages->replay)
            include(plan);
    for (auto& path : options.memoryFiles)
        include(std::make_shared<const rocq::MemoryPlan>(rocq::memoryPlan(p, path)));
    for (auto& [_, plan] : selected)
        memory.push_back(std::move(plan));
    laws = rocq::lawPlans(p);
}

bool VerificationUnit::pure() const {
    return !inductives.empty() || !definitions.empty() || !obligations.empty() || !laws.empty() ||
           std::ranges::any_of(program.modules,
                               [](const auto& m) { return !m.second.laws.empty(); });
}

namespace {
// This inventory belongs to the source contract. Never infer it from the
// translations in LawPlan: a missing translation would also disappear from
// the expected proof report.
void checkLawCoverage(const Program& p, const ProofReport& report, auto declaration) {
    std::map<std::string, std::string> expected;
    for (const auto& [module, m] : p.modules) {
        for (const auto& [request, loc] : m.laws) {
            const auto& [group, key] = request;
            if (group == "tuple_all") {
                auto function = m.functions.find(key);
                if (function == m.functions.end() || !function->second.sig ||
                    function->second.clauses.empty() || function->second.clauses[0].body.empty())
                    fail(loc, "E_PROOF_EVIDENCE: missing tuple law subject");
                const auto& f = function->second;
                auto prefix = rocq::tupleLawPrefix(f);
                declaration(prefix + "mapped", f.sig->loc);
                for (auto name : {"promote", "first", "collect", "all"})
                    declaration(prefix + name, f.clauses[0].body[0]->loc);
                declaration(prefix + "cases", loc);
                for (auto law : {"length", "round_trip", "success_iff", "first_error"}) {
                    declaration(prefix + law, loc);
                    expected.emplace(f.name() + " TupleAll." + law, prefix + law);
                }
                continue;
            }
            auto alias = m.aliases.find(key);
            if (group != "monad" || key.second != 1 || alias == m.aliases.end())
                fail(loc, "E_PROOF_EVIDENCE: unknown interface law request");
            auto prefix = rocq::lawPrefix(alias->second);
            declaration(prefix + "type", alias->second.loc);
            for (const auto& op : {Key{"pure", 1}, Key{"bind", 2}, Key{"map", 2}, Key{"ap", 2}}) {
                auto f = m.functions.find(op);
                if (f == m.functions.end())
                    fail(loc, "E_PROOF_EVIDENCE: missing operation " + label(op));
                declaration(prefix + op.first, f->second.loc);
            }
            const auto instance = module + ":" + label(key) + " ";
            auto require = [&](const std::string& family, std::initializer_list<const char*> laws) {
                for (auto law : laws) {
                    declaration(prefix + law, loc);
                    expected.emplace(instance + family + "." + law, prefix + law);
                }
            };
            require("LawfulFunctor", {"map_identity", "map_composition"});
            require("LawfulApplicative", {"ap_identity", "ap_composition", "homomorphism",
                                          "interchange", "map_consistency"});
            require("LawfulMonad", {"left_identity", "right_identity", "associativity",
                                    "derived_map", "derived_ap"});
        }
    }
    if (report.laws != expected)
        throw Error("E_PROOF_EVIDENCE: missing, unexpected or mismatched interface law");
}
} // namespace

void checkEvidence(const VerificationUnit& unit, const ProofReport& report) {
    std::set<std::string> expected;
    auto declaration = [&](const std::string& name, const Loc& loc) {
        if (!expected.insert(name).second)
            fail(loc, "E_PROOF_EVIDENCE: duplicate declaration " + name);
        auto it = report.declarations.find(name);
        if (it == report.declarations.end() || it->second.line < 1 || it->second.source != loc)
            fail(loc, "E_PROOF_EVIDENCE: missing or misplaced declaration " + name);
        if (!it->second.axioms.empty())
            fail(loc, "E_PROOF_EVIDENCE: unexpected axiom in " + name);
    };

    // An unrelated arithmetic proof cannot establish an inductive definition.
    for (auto* family : unit.inductives)
        declaration(rocq::familyName(*family), family->loc);

    for (auto* f : unit.definitions) {
        auto name = rocq::functionName(*f);
        auto it = report.definitions.find(f);
        if (it == report.definitions.end() || it->second != name)
            fail(f->loc, "E_PROOF_EVIDENCE: missing or mismatched proof for " + f->name());
        declaration(name, f->loc);
    }
    for (auto& goal : unit.obligations) {
        auto name = goal.definition ? report.definitions.at(goal.definition)
                                    : "ebi_goal_" + std::to_string(goal.id);
        auto it = report.goals.find(goal.id);
        if (it == report.goals.end() || it->second != name)
            fail(goal.loc, "E_PROOF_EVIDENCE: missing or mismatched proof for " + goal.describe());
        // A single dependent definition can discharge multiple original
        // obligations. Every independent obligation needs its own theorem.
        if (!goal.definition)
            declaration(name, goal.loc);
    }
    checkLawCoverage(unit.program, report, declaration);
    for (size_t i = 0; i < unit.memory.size(); ++i) {
        const auto& plan = *unit.memory[i];
        auto name = rocq::memoryDeclaration(unit.memory, i);
        if (!report.memory.contains(name))
            fail(plan.allocation, "E_PROOF_EVIDENCE: missing " + plan.name() + " evidence");
        declaration(name, plan.allocation);
    }
    if (report.memory.size() != unit.memory.size())
        throw Error("E_PROOF_EVIDENCE: unexpected memory evidence");
    if (report.definitions.size() != unit.definitions.size() ||
        report.goals.size() != unit.obligations.size() ||
        report.declarations.size() != expected.size())
        throw Error("E_PROOF_EVIDENCE: unexpected declaration or obligation");
}

ProofEvidence verify(const VerificationUnit& unit, const Options& options) {
    // An explicit export can describe dependent binders even when there are no
    // proof sites. Ordinary modules need no external tool for a plain check.
    const bool exportPure = unit.memory.empty() && !options.rocqFile.empty();
    const bool pure = unit.pure() || (exportPure && unit.program.hasDependentSignature);
    if (!pure && (exportPure || options.model))
        throw Error("this module has no verified definitions to translate");
    if (!pure && unit.memory.empty())
        return {};

    try {
        auto report = rocq::discharge(unit, options);
        checkEvidence(unit, report);
        if (options.model && !report.model)
            throw Error("E_PROOF_EVIDENCE: missing verified model value");
        return {std::move(report), unit.memory};
    } catch (const Error& e) {
        if (!unit.memory.empty() && options.dump) {
            std::string message(e.what());
            for (auto& plan : unit.memory)
                message += "\n  memory obligation " + plan->function->name() + " " +
                           rocq::memoryStatement(*plan);
            throw Error(message);
        }
        throw;
    }
}

void Verified::checkLowering(RuntimeProgram& runtime) const {
    rocq::checkTupleAllLowering(*program, runtime);
    runtime.verifiedUpdates.clear();
    runtime.memoryRequests.clear();
    for (auto& plan : evidence.memory)
        rocq::checkMemoryLowering(*plan, runtime);
    for (size_t i = 0; i < evidence.memory.size(); ++i) {
        const auto& plan = *evidence.memory[i];
        runtime.memoryRequests.push_back(memoryRequest(plan));
        if ((plan.model != rocq::MemoryModel::CellReplace &&
             plan.model != rocq::MemoryModel::Write && plan.model != rocq::MemoryModel::WriteAt) ||
            !evidence.rocq || !evidence.rocq->checkedMemorySource)
            continue;
        auto name = rocq::memoryDeclaration(evidence.memory, i);
        auto key = std::pair{plan.function->module, plan.function->runtimeKey()};
        auto& witness = runtime.verifiedUpdates[key];
        if (witness)
            fail(plan.allocation, "E_MEMORY_LOWERING: ambiguous native update");
        witness.reset(new VerifiedUpdate(*plan.function, plan.valueId, plan.name(), name,
                                         evidence.rocq->checkedMemorySource));
    }
}

std::string Verified::model() const {
    if (!evidence.rocq || !evidence.rocq->model)
        throw Error("no model requested");
    return *evidence.rocq->model;
}

std::string Verified::status() const {
    if (!evidence.rocq)
        return "checked (no dependent obligations)";
    return evidence.memory.empty() ? "verified with Rocq 9.2" : "verified with Rocq 9.2 + Iris";
}

std::string Verified::dump() const {
    auto out = program->dump();
    if (evidence.rocq) {
        const auto& report = *evidence.rocq;
        const std::string prefix = "  rocq ";
        for (auto& [name, decl] : report.declarations)
            out += prefix + "kernel " + name + " line=" + std::to_string(decl.line) +
                   " source=" + decl.source.str() + " axioms=[" + join(decl.axioms, ", ") + "]\n";
        for (const auto& [_, module] : program->modules)
            for (const auto& [key, family] : module.aliases)
                if (family.inductive)
                    out += prefix + "verified family " + family.module + ":" + key.first + "/" +
                           std::to_string(key.second) + " by " + rocq::familyName(family) + "\n";
        for (auto* f : program->order)
            if (f->mode == Mode::Total)
                out += prefix + "verified total " + f->name() + " by " + report.definitions.at(f) +
                       "\n";
        for (auto& [id, name] : report.goals)
            out += prefix + "verified goal #" + std::to_string(id) + " by " + name + "\n";
        for (const auto& [property, name] : report.laws)
            out += prefix + "verified law " + property + " by " + name + "\n";
    }
    for (size_t i = 0; i < evidence.memory.size(); ++i) {
        const auto& plan = evidence.memory[i];
        out += "  rocq verified memory " + plan->name() + " " + plan->function->name() + " by " +
               rocq::memoryDeclaration(evidence.memory, i) +
               (plan->model == rocq::MemoryModel::ReadAt ? " read=" :
                rocq::writesInput(plan->model) ? " write=" : " allocation=") +
               plan->allocation.str() + " value=" + std::to_string(plan->valueId) +
               " resource=" + std::to_string(plan->resource) +
               " success=" + std::to_string(plan->success) +
               " failure=" + std::to_string(plan->failure) +
               " drop=" + std::to_string(plan->dropped) + "\n";
        out += "  memory obligation " + plan->function->name() + " " +
               rocq::memoryStatement(*plan) + "\n";
        out += "  memory scope " + plan->scope() + " target=" + program->layoutAbiName +
               " word-bits=" + std::to_string(plan->wordBits) + "\n";
    }
    return out;
}
} // namespace ebi
