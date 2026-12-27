#include "ebi/verification.hpp"

#include "ebi/rocq.hpp"
#include "ebi/rocq_memory.hpp"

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
    if (!options.memoryFile.empty()) {
        memory = std::make_shared<const rocq::MemoryPlan>(rocq::memoryPlan(p, options.memoryFile));
    }
}

bool VerificationUnit::pure() const {
    return !inductives.empty() || !definitions.empty() || !obligations.empty();
}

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
    if (!unit.inductives.empty())
        fail(unit.inductives.front()->loc, "E_ROCQ_UNSUPPORTED: inductive definitions");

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
    if (unit.memory) {
        if (report.memory != unit.memory->theorem())
            fail(unit.memory->allocation,
                 "E_PROOF_EVIDENCE: missing " + unit.memory->name() + " evidence");
        declaration(report.memory, unit.memory->allocation);
    } else if (!report.memory.empty()) {
        throw Error("E_PROOF_EVIDENCE: unexpected memory evidence");
    }
    if (report.definitions.size() != unit.definitions.size() ||
        report.goals.size() != unit.obligations.size() ||
        report.declarations.size() != expected.size())
        throw Error("E_PROOF_EVIDENCE: unexpected declaration or obligation");
}

ProofEvidence verify(const VerificationUnit& unit, const Options& options) {
    // An explicit export can describe dependent binders even when there are no
    // proof sites. Ordinary modules need no external tool for a plain check.
    const bool exportPure = !unit.memory && !options.rocqFile.empty();
    const bool pure = unit.pure() || (exportPure && unit.program.hasDependentSignature);
    if (!pure && (exportPure || options.model))
        throw Error("this module has no verified definitions to translate");
    if (!pure && !unit.memory)
        return {};

    try {
        auto report = rocq::discharge(unit, options);
        checkEvidence(unit, report);
        if (options.model && !report.model)
            throw Error("E_PROOF_EVIDENCE: missing verified model value");
        return {std::move(report), unit.memory};
    } catch (const Error& e) {
        if (unit.memory && options.dump)
            throw Error(std::string(e.what()) + "\n  memory obligation " +
                        unit.memory->function->name() + " " + rocq::memoryStatement(*unit.memory));
        throw;
    }
}

void Verified::checkLowering(RuntimeProgram& runtime) const {
    runtime.verifiedUpdate.reset();
    if (!evidence.memory)
        return;
    const auto& plan = *evidence.memory;
    rocq::checkMemoryLowering(plan, runtime);
    if ((plan.model != rocq::MemoryModel::CellReplace && plan.model != rocq::MemoryModel::Write) ||
        !evidence.rocq || evidence.rocq->checkedMemorySource.empty())
        return;
    runtime.verifiedUpdate.reset(new VerifiedUpdate(*plan.function, plan.valueId, plan.name(),
                                                    plan.theorem(), evidence.rocq->checkedMemorySource));
}

std::string Verified::model() const {
    if (!evidence.rocq || !evidence.rocq->model)
        throw Error("no model requested");
    return *evidence.rocq->model;
}

std::string Verified::status() const {
    if (!evidence.rocq)
        return "checked (no dependent obligations)";
    return evidence.memory ? "verified with Rocq 9.2 + Iris" : "verified with Rocq 9.2";
}

std::string Verified::dump() const {
    auto out = program->dump();
    if (evidence.rocq) {
        const auto& report = *evidence.rocq;
        const std::string prefix = "  rocq ";
        for (auto& [name, decl] : report.declarations)
            out += prefix + "kernel " + name + " line=" + std::to_string(decl.line) +
                   " source=" + decl.source.str() + " axioms=[" + join(decl.axioms, ", ") + "]\n";
        for (auto* f : program->order)
            if (f->mode == Mode::Total)
                out += prefix + "verified total " + f->name() + " by " + report.definitions.at(f) +
                       "\n";
        for (auto& [id, name] : report.goals)
            out += prefix + "verified goal #" + std::to_string(id) + " by " + name + "\n";
    }
    if (auto& plan = evidence.memory) {
        out += "  rocq verified memory " + plan->name() + " " + plan->function->name() + " by " +
               evidence.rocq->memory +
               (plan->model == rocq::MemoryModel::Write ||
                        plan->model == rocq::MemoryModel::CellReplace
                    ? " write="
                    : " allocation=") +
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
