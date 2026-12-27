#pragma once

#include "ebi/verification.hpp"

namespace ebi::rocq {
struct Site {
    Loc source;
    std::string errorCode;
};

struct Claim {
    std::string type;
    int line;
    Site site;
    std::size_t offset; // Start of the declaration in the generated document.
};

// Only compiler-created identifiers and typed Gallina expressions may
// enter the model. Paths, source excerpts and diagnostics stay in C++.
struct Document {
    std::string text;
    int line{1};
    std::map<int, Site> locations;
    std::map<std::string, Claim> claims;
    std::map<ObligationId, std::string> goals;
    std::map<const Function*, std::string> definitions;
    std::string memory;
    std::string model;
    bool signedModel{};
    void add(std::string code, Loc loc = {}, std::string errorCode = {});
    void claim(std::string name, std::string fullType, Loc loc, std::string errorCode);
};

std::string functionName(const Function& f);
void emitPure(const VerificationUnit& unit, const Options& opts, Document& doc);
ProofReport discharge(const VerificationUnit& unit, const Options& opts);
} // namespace ebi::rocq
