#pragma once

#include "ebi/driver.hpp"
#include "ebi/rocq_laws.hpp"

namespace ebi {
// Capture checked Core and its original proof sites before normalization.
// The Rocq translation may not add a premise to this snapshot.
struct VerificationUnit {
    const Program& program;
    const std::vector<Obligation> obligations;
    const std::vector<const Function*> order;
    std::vector<const Function*> definitions;
    std::vector<const Alias*> inductives;
    const unsigned wordBits;
    const std::string layout;
    MemoryPlans memory;
    std::vector<rocq::LawPlan> laws;

    VerificationUnit(const Program& program, const Options& options);
    bool pure() const;
};

// Check key sets and exact declaration identities independently of emission.
// Only checkProgram can turn these reports into a Verified program.
void checkEvidence(const VerificationUnit& unit, const ProofReport& report);
ProofEvidence verify(const VerificationUnit& unit, const Options& options);
} // namespace ebi
