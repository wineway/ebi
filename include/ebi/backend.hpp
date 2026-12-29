#pragma once

#include "ebi/runtime_ir.hpp"

#include <map>
#include <memory>

namespace ebi {
struct Options;
struct InterfaceFile;
struct InterfaceSources;

// Compile verifies fresh private output. Submitted verifies a supplied full
// batch, and Object verifies a supplied object without requiring companions.
enum class ArtifactStage { Compile, Link, Load, Object, Submitted };

// The target registry fixes the language-visible ABI before checking.
// The physical representation belongs to the validated AOT plan.
struct TargetSpec {
    std::string name, platform, abi;
    unsigned logicalWordBits;
    std::string numberFormat;
    std::set<std::string> capabilities;
    std::string layoutAbi{"linux-x86_64"};
    bool operator==(const TargetSpec&) const = default;
};

struct TargetPlan {
    TargetSpec target;
    // All paths are relative to the target's private staging directory.
    std::vector<fs::path> artifacts;
    explicit TargetPlan(TargetSpec spec) : target(std::move(spec)) {}
    virtual ~TargetPlan() = default;
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual TargetSpec capabilities(std::string_view name) const = 0;
    virtual std::unique_ptr<const TargetPlan> validate(const RuntimeProgram& program,
                                                       const TargetSpec& target,
                                                       const Options& options) const = 0;
    virtual void emit(const RuntimeProgram& program, const TargetPlan& plan,
                      const fs::path& staging) const = 0;
    virtual void verifyArtifact(const RuntimeProgram& program, const TargetPlan& plan,
                                const fs::path& staging, ArtifactStage stage) const = 0;

    // Under the publication lock, identify unchanged optional files belonging
    // to the old output that this target replaces. Never change that output.
    virtual std::vector<fs::path> superseded(const RuntimeProgram&, const TargetPlan&,
                                             const fs::path&) const {
        return {};
    }
};

struct SelectedBackend {
    const Backend* backend;
    TargetSpec spec;
};

const Backend& llvmBackend();
void validateTarget(const SelectedBackend& target);
void validateOptions(Options& options);
void validateModelInputs(const Options& options, const std::set<fs::path>& loaded);
int build(const RuntimeProgram& program, const Options& options,
          const InterfaceFile* library = nullptr, const InterfaceSources* sources = nullptr);
} // namespace ebi
