// Trusted caller for tests of borrowed results. This target is never installed;
// ordinary compiler builds always use internal linkage for checked entries.
#include "binding.hpp"
#include "ebi/pipeline.hpp"
#include "updates.hpp"

#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/SourceMgr.h>

#include <iostream>

namespace ebi {
const Backend& llvmProbeBackend();
} // namespace ebi

int main(int argc, char** argv) try {
    using namespace ebi;
    const bool noInline = argc >= 5 && std::string_view(argv[argc - 1]) == "--no-inline";
    if (noInline)
        --argc;
    bool runtimeCode = argc == 6 && std::string_view(argv[4]) == "--verify-runtime-code";
    bool binding =
        runtimeCode || (argc == 6 && std::string_view(argv[4]) == "--verify-runtime-binding");
    bool linked = argc == 6 && std::string_view(argv[4]) == "--verify-linked";
    bool host = argc == 6 && std::string_view(argv[4]) == "--verify-host-integer";
    bool verifyBatch = host || linked || (argc == 5 && std::string_view(argv[4]) == "--verify-batch");
    bool code = (argc == 5 || argc == 6) && std::string_view(argv[4]) == "--verify-link-code";
    bool verifyOnly = code || (argc == 5 && std::string_view(argv[4]) == "--verify-only");
    bool checkCells = argc == 5 && std::string_view(argv[4]) == "--verify-cell-ir";
    bool verifyIr = checkCells || (argc == 5 && std::string_view(argv[4]) == "--verify-update-ir");
    if (argc != 4 && !verifyOnly && !verifyBatch && !verifyIr && !binding)
        throw Error("usage: test_llvm_probe source.ebi output-dir -O0|-O1|-O2|-O3 "
                    "[--verify-only|--verify-batch|--verify-linked "
                    "FILE|--verify-link-code [FILE]|--verify-update-ir|--verify-cell-ir|"
                    "--verify-runtime-binding FILE|--verify-runtime-code FILE|"
                    "--verify-host-integer MODULE:FUNCTION/0] [--no-inline]");
    const auto& probe = linked || code || binding || host ? llvmBackend() : llvmProbeBackend();
    Options options;
    options.action = "build";
    options.target = SelectedBackend{&probe, probe.capabilities(options.llvmTarget)};
    options.sources = {argv[1]};
    options.output = argv[2];
    options.nativeOptions = {{"--emit-llvm", ""},     {"--emit-asm", ""},
                             {"--layout-report", ""}, {"--allocation-report", ""},
                             {"--opt-report", ""},    {argv[3], ""}};
    if (host)
        options.nativeOptions = {{"--emit-llvm", ""}, {"--host-integer", argv[5]}, {argv[3], ""}};
    if (noInline)
        options.nativeOptions.emplace("--no-inline", "");
    // The linked replay fixture publishes the checked interface together
    // with all native reports. The public CLI replays its actual options.
    options.emitInterface = linked;
    if (linked || (code && argc == 6)) {
        options.nativeOptions.emplace("--link-runtime", argv[5]);
        validateOptions(options);
    } else
        validateTarget(*options.target);
    Program program;
    auto checked = checkProgram(program, options);
    options.linkInputs = checked.linkInputs(options);
    std::cout << checked.dump();
    const auto runtime = lower(checked);
    std::cout << runtime.dump();
    if (binding) {
        // Only new, checked objects can reach the loader. The other mode
        // accepts a diagnostic ELF solely for static negative tests.
        auto archive = aot::runtimeArchive(argv[5]);
        TempDir staging;
        if (!runtimeCode) {
            auto plan = probe.validate(runtime, options.target->spec, options);
            probe.emit(runtime, *plan, staging.path());
            probe.verifyArtifact(runtime, *plan, staging.path(), ArtifactStage::Compile);
        }
        aot::probeRuntimeBinding(runtime, staging.path(), options.output / "runtime-audit.elf",
                                 archive, runtimeCode);
        return 0;
    }
    if (verifyIr) {
        llvm::LLVMContext context;
        llvm::SMDiagnostic error;
        auto module = llvm::parseIRFile(argv[2], error, context);
        if (!module || llvm::verifyModule(*module, &llvm::errs()))
            throw Error("invalid input IR");
        if (checkCells)
            aot::auditCells(runtime, *module, false);
        else
            aot::auditUpdates(runtime, *module);
        return 0;
    }
    if (verifyOnly || verifyBatch) {
        // Recheck an independently generated ELF against this source's
        // original ownership obligations. Never execute a submitted image.
        const auto plan = probe.validate(runtime, options.target->spec, options);
        probe.verifyArtifact(runtime, *plan, options.output,
                             verifyBatch ? ArtifactStage::Submitted : ArtifactStage::Object);
        if (code)
            aot::verifyLinkCode(runtime, options.output);
        return 0;
    }
    return build(runtime, options);
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
