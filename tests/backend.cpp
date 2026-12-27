#include "ebi/pipeline.hpp"

#include <algorithm>
#include <iostream>
#include <type_traits>

using namespace ebi;

namespace {
void expect(bool condition, const std::string& detail) {
    if (!condition)
        throw Error("test failure: " + detail);
}

template <class Action>
void reject(std::string_view text, Action action) {
    try {
        action();
    } catch (const Error& e) {
        expect(std::string_view(e.what()).contains(text), e.what());
        return;
    }
    throw Error("test failure: expected an error containing " + std::string(text));
}

enum class Failure { None, Validate, Write, Verify };

// A test-only target exercises batch handling on a real lowered example.
struct Probe final : Backend {
    const RuntimeProgram& original;
    TargetSpec registered;
    Failure failure{};
    std::vector<std::string>& events;
    std::string snapshot;

    Probe(const RuntimeProgram& program, std::vector<std::string>& log)
        : original(program), registered{"test-llvm", "instrumented", "mock-v1", 64, "ebi-v1", {}},
          events(log), snapshot(program.dump()) {}

    TargetSpec capabilities(std::string_view name) const override {
        expect(name == registered.name, "unregistered target");
        return registered;
    }

    void record(const RuntimeProgram& program, std::string_view event,
                const TargetSpec& spec) const {
        expect(&original == &program, "backend saw another RuntimeProgram");
        expect(spec == registered, "backend received an incompatible plan");
        expect(program.dump() == snapshot, "backend changed the IR");
        events.push_back(registered.name + ":" + std::string(event));
    }

    std::unique_ptr<const TargetPlan> validate(const RuntimeProgram& program,
                                               const TargetSpec& target,
                                               const Options&) const override {
        record(program, "validate", target);
        if (failure == Failure::Validate)
            throw Error("injected validation failure");
        auto plan = std::make_unique<TargetPlan>(target);
        plan->artifacts = {"first", "second"};
        return plan;
    }

    void emit(const RuntimeProgram& program, const TargetPlan& plan,
              const fs::path& staging) const override {
        record(program, "emit", plan.target);
        writeFile(staging / "first", registered.name);
        if (failure == Failure::Write)
            throw Error("injected write failure");
        writeFile(staging / "second", registered.name);
        writeFile(staging / "private", "do not publish");
    }

    void verifyArtifact(const RuntimeProgram& program, const TargetPlan& plan,
                        const fs::path& staging, ArtifactStage stage) const override {
        record(program, "verify", plan.target);
        expect(stage == ArtifactStage::Compile, "unexpected verification stage");
        for (const auto& item : plan.artifacts)
            expect(readFile(staging / item) == registered.name, "unexpected target file contents");
        if (failure == Failure::Verify)
            throw Error("injected verification failure");
    }

    SelectedBackend select() const { return {this, registered}; }
};
} // namespace

int main() try {
    static_assert(std::is_const_v<RuntimeNode::element_type>);
    TempDir tmp;
    Options opts;
    opts.action = "build";
    opts.output = tmp.path() / "out";
    auto file = tmp.path() / "probe.ebi";
    writeFile(file,
              "-module(probe).\n-export([main/0]).\n-spec main() -> integer().\nmain() -> 42.\n");
    Program source;
    opts.sources = {file};
    const auto runtime = lower(checkProgram(source, opts));
    std::vector<std::string> log;
    Probe llvm(runtime, log);
    opts.target = llvm.select();
    expect(build(runtime, opts) == 0, "build failed");
    expect(log ==
               std::vector<std::string>{"test-llvm:validate", "test-llvm:emit", "test-llvm:verify"},
           "phase order mismatch");
    for (auto item : {"first", "second"})
        expect(readFile(opts.output / item) == "test-llvm", "wrong published artifact");
    expect(!fs::exists(opts.output / "private"), "private files were published");

    // A failure in any phase must preserve all files of the last publication.
    writeFile(opts.output / "first", "old");
    writeFile(opts.output / "second", "old");
    for (auto fault : {Failure::Validate, Failure::Write, Failure::Verify}) {
        llvm.failure = fault;
        log.clear();
        reject("injected", [&] { build(runtime, opts); });
        for (auto item : {"first", "second"})
            expect(readFile(opts.output / item) == "old", "partial publication");
        expect(log.size() == static_cast<unsigned>(fault), "unexpected phase after failure");
    }
    llvm.failure = Failure::None;
    log.clear();
    opts.target->spec.abi = "stale-v0";
    reject("E_TARGET_ABI", [&] { build(runtime, opts); });
    llvm.registered.logicalWordBits = 32;
    opts.target = llvm.select();
    reject("E_TARGET_WORD", [&] { build(runtime, opts); });
    llvm.registered.logicalWordBits = 64;
    llvm.registered.numberFormat.clear();
    opts.target = llvm.select();
    reject("E_TARGET_FORMAT", [&] { build(runtime, opts); });
    opts.target.reset();
    reject("no LLVM target", [&] { build(runtime, opts); });
    expect(log.empty(), "invalid target reached backend validation");
    std::cout << "runtime IR and transactional target checks passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
