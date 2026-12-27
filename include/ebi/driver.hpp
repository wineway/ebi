#pragma once

#include "ebi/backend.hpp"
#include "ebi/runtime_ir.hpp"

namespace ebi {
struct Options {
    std::string action, entry{"main"};
    std::vector<fs::path> sources, include, memoryFiles;
    fs::path output{"out"}, rocqFile;
    // Relative path of an exported model committed with a checked batch.
    fs::path stagedModel;
    bool dump{}, dumpRuntime{}, model{}, normalizationCache{true};
    bool partialSpecialization{true}, emitInterface{}, verifyOnly{};
    std::vector<fs::path> requiredInterfaces;
    std::string llvmTarget{"linux-x86_64"};
    std::map<std::string, std::string> nativeOptions;
    std::optional<SelectedBackend> target;
    // Framed inputs from the checked source snapshot for a linked build.
    std::string linkInputs;
};

class TempDir {
    fs::path path_;

public:
    explicit TempDir(const fs::path& parent = fs::temp_directory_path());
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir();
    const fs::path& path() const { return path_; }
};
struct Result {
    int status;
    std::string output;
};
std::string executable(const char* variable, const char* fallback);
Result process(std::vector<std::string> command);
void writeFile(const fs::path& path, std::string_view data);

struct ProofDeclaration {
    int line{};
    Loc source;
    std::vector<std::string> axioms;
};
struct ProofReport {
    std::map<ObligationId, std::string> goals;
    std::map<std::string, ProofDeclaration> declarations;
    std::map<const Function*, std::string> definitions;
    std::set<std::string> memory;
    std::map<std::string, std::string> laws;
    std::optional<std::string> model;
    // The same checked model is shared by all native update witnesses.
    std::shared_ptr<const std::string> checkedMemorySource;
};
struct ProofEvidence {
    std::optional<ProofReport> rocq;
    MemoryPlans memory;
};
class Verified {
    const Program* program;
    ProofEvidence evidence;
    explicit Verified(const Program& p, ProofEvidence checked)
        : program(&p), evidence(std::move(checked)) {}
    friend Verified checkProgram(Program&, const Options&);

public:
    const Program& get() const { return *program; }
    const MemoryPlans& memoryPlans() const { return evidence.memory; }
    std::string dump() const;
    std::string status() const;
    std::string model() const;
    std::string linkInputs(const Options& options) const;
    void checkLowering(RuntimeProgram& runtime) const;
};

} // namespace ebi
