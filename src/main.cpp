#include "ebi/config.hpp"
#include "ebi/interface.hpp"
#include "ebi/pipeline.hpp"

#include <iostream>

namespace ebi {
namespace {
void help() {
    std::cout << R"help(Usage: ebi <check|verify|build> file.ebi [more.ebi ...] [options]

  check                 Type-check sources and discharge dependent obligations
  verify                Report Rocq verification results
  build                 Generate and validate LLVM AOT objects and ABI reports
  -o DIR                Publish artifacts to DIR (default out)
  -I DIR                Add a source, .ebii library and .hrl search directory
  --emit-interface      Package checked source in DIR/<module>.ebii (check or build)
  --require-interface FILE
                        Check public contracts against a previous .ebii library
  --backend llvm        Use LLVM AOT (default)
  --llvm-target NAME    Select an LLVM target (default linux-x86_64)
  -O0|-O1|-O2|-O3       LLVM optimization level (default -O2)
  --cpu native          Use the local CPU for a matching LLVM target
  --cpu dispatch        Select verified integer reductions at run time (-O2, -O3)
  --cpu-limit LEVEL     Cap dispatch at baseline, avx2 or avx512 (default avx512)
  --lto thin|full       Optimize a group of scalar host modules at link time
  --profile-generate    Instrument host objects for training with LLVM profile tools
  --profile-use FILE    Optimize with matching indexed LLVM profile data
  --no-gc-budget N      Host instruction budget per fixed no_gc entry
  --host-integer M:F/0  Bind a synchronous external integer source for this build
  --emit-llvm           Save IR before and after optimization
  --link-runtime FILE   Link with this build's native runtime. By default this
                        creates a checked heap/update shared image.
  --standalone          With --link-runtime, publish an executable for the
                        entry module's public main/0 (scalar result)
  --verify-only         Recheck the existing linked batch in DIR without publishing.
                        Repeat the original runtime, LTO or profile build options.
                        --emit-interface and in-batch --emit-rocq compare files.
  --emit-asm            Save assembly before linking
  --allocation-report   Report native allocation evidence
  --layout-report | --opt-report
                        Save the corresponding LLVM report(s)
  --no-loop-versioning  Keep the checked loop for LLVM comparisons
  --no-sequence-fusion  Run mapping, filtering and reduction in separate stages
  --no-variant-layout   Disable private and local variant layouts
  --no-monad-normalization  Keep the original control flow for binds
  --no-inline           Keep ordinary native calls out of line
  --dump-core           Print typed Core and source locations
  --dump-runtime        Print runtime Core after proof erasure
  --no-partial-specialization
                        Keep unknown type parameters on generic calls
  --no-normalization-cache
                        Recompute dependent types at every use
  --prover rocq         Check proof obligations with Rocq (default)
  --emit-rocq FILE      Save the Rocq translation in a .v file
  --verify-memory FILE  Require one Iris contract (reserve-v1, cell-swap-v1,
                        cell-replace-v1, write-v1, write-at-v1, read-at-v1,
                        write-mut-v1, slice-put-v1, cell-after-v1 or encode-v1).
                        Repeat for multiple entries. --emit-interface
                        records every request for mandatory
                        replay when importing or requiring the package.
  --model               Evaluate the verified entry (verify only)
  --entry NAME          Choose the exported zero-argument model entry (default main)

Link generated objects with a matching native host. See docs/heap-updates.md.
The first .ebi file is the entry module. Models inside a dedicated output
directory publish with their batch. An external diagnostic model can be saved
on verification failure. Checking an interface alone does not establish native
target capabilities. Requests for in_place or no_copy remain pending at check.
Use --verify-memory for that exact update and --link-runtime with a reviewed
production runtime. Check the entry module's .link.json for this load only.

Use stack:hint(Constructor), heap:new(Value), heap:alloc(Size) or heap:zalloc(Size).
heap:alloc leaves bytes unwritten. heap:zalloc and the old ebi_mem:alloc zero
the full buffer. See docs/heap-updates.md for Arena and GC.

Ordinary modules without proof obligations need no external proof tools.
EBI_ROCQ and EBI_ROCQCHK override the executables selected by CMake.
EBI_ROCQ_TIMEOUT_MS sets the timeout for each Rocq tool invocation.
)help";
}
Options parseArgs(int argc, char** argv) {
    Options opts;
    opts.action = argv[1];
    if (opts.action != "check" && opts.action != "verify" && opts.action != "build")
        throw Error("unknown command " + opts.action + " (try ebi --help)");
    std::set<std::string> singleOptions;
    for (int i = 2; i < argc; ++i) {
        std::string s = argv[i];
        auto value = [&]() -> std::string {
            if (++i >= argc || !*argv[i] || std::string_view(argv[i]).starts_with("--"))
                throw Error("missing value for " + s);
            return argv[i];
        };
        if ((s == "--backend" || s == "--llvm-target" || s == "--entry" || s == "--prover" ||
             s == "--emit-rocq" || s == "--verify-only" || s == "--standalone" ||
             s == "--profile-generate") &&
            !singleOptions.insert(s).second)
            throw Error("duplicate option " + s);
        if (s == "-o")
            opts.output = value();
        else if (s == "-I")
            opts.include.emplace_back(value());
        else if (s.starts_with("-I"))
            opts.include.emplace_back(s.substr(2));
        else if (s == "--backend") {
            auto name = value();
            if (name != "llvm")
                throw Error("unknown backend " + name + " (expected llvm)");
        } else if (s == "--llvm-target")
            opts.llvmTarget = value();
        else if (s == "--emit-llvm" || s == "--emit-asm" || s == "--profile-generate" ||
                 s == "--no-loop-versioning" || s == "--no-sequence-fusion" ||
                 s == "--no-variant-layout" || s == "--standalone" ||
                 s == "--no-monad-normalization" || s == "--no-inline" ||
                 s == "--opt-report" || s == "--layout-report" ||
                 s == "--allocation-report" || s == "-O0" || s == "-O1" || s == "-O2" || s == "-O3")
            opts.nativeOptions.emplace(s, "");
        else if (s == "--cpu" || s == "--cpu-limit" || s == "--lto" || s == "--profile-use" ||
                 s == "--link-runtime" || s == "--no-gc-budget" || s == "--host-integer") {
            if (!opts.nativeOptions.emplace(s, value()).second)
                throw Error("duplicate option " + s);
        } else if (s == "--entry")
            opts.entry = value();
        else if (s == "--prover") {
            auto name = value();
            if (name != "rocq")
                throw Error("unknown prover " + name + " (expected rocq)");
        } else if (s == "--emit-rocq")
            opts.rocqFile = value();
        else if (s == "--verify-memory")
            opts.memoryFiles.emplace_back(value());
        else if (s == "--emit-interface")
            opts.emitInterface = true;
        else if (s == "--verify-only")
            opts.verifyOnly = true;
        else if (s == "--require-interface")
            opts.requiredInterfaces.emplace_back(value());
        else if (s == "--dump-core")
            opts.dump = true;
        else if (s == "--dump-runtime")
            opts.dumpRuntime = true;
        else if (s == "--no-partial-specialization")
            opts.partialSpecialization = false;
        else if (s == "--no-normalization-cache")
            opts.normalizationCache = false;
        else if (s == "--model")
            opts.model = true;
        else if (s.starts_with('-'))
            throw Error("unknown option " + s);
        else
            opts.sources.emplace_back(s);
    }
    if (singleOptions.contains("--entry") && !opts.model)
        throw Error("--entry requires --model");
    if (opts.sources.empty())
        throw Error("missing input .ebi file");
    return opts;
}

// Models requested inside a dedicated release directory share its commit
// point. A separate diagnostic model remains available on failed proofs.
fs::path modelDestination(const Options& opts, const fs::path& file, const std::string& flag) {
    if (file.empty() || (opts.action != "build" && !opts.emitInterface))
        return {};
    auto requested = fs::absolute(file);
    auto model = fs::weakly_canonical(requested);
    auto destination = fs::absolute(opts.output).lexically_normal();
    auto output = fs::weakly_canonical(destination);
    auto relative = model.lexically_relative(output);
    if (relative.empty() || *relative.begin() == "..") {
        auto original = requested.lexically_normal().lexically_relative(destination);
        if (!original.empty() && *original.begin() != "..")
            throw Error("E_OUTPUT_COLLISION: " + flag +
                        " points outside the output directory through a link");
        return {};
    }
    if (relative == ".")
        throw Error("E_OUTPUT_COLLISION: " + flag + " names the output directory");
    if (output == fs::current_path()) {
        throw Error("E_OUTPUT_COLLISION: use a dedicated output directory for a proof batch "
                    "(e.g. -o release), or save the diagnostic outside the output directory");
    }
    return relative;
}
} // namespace
} // namespace ebi

int main(int argc, char** argv) try {
    using namespace ebi;
    if (argc == 1 || std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h") {
        help();
        return argc == 1 ? 2 : 0;
    }
    if (std::string_view(argv[1]) == "--version") {
        std::cout << "ebi " << config::version << '\n';
        return 0;
    }
    auto options = parseArgs(argc, argv);
    validateOptions(options);
    options.stagedModel = modelDestination(options, options.rocqFile, "--emit-rocq");
    if (options.verifyOnly && !options.rocqFile.empty()) {
        auto requested = fs::absolute(options.rocqFile).lexically_normal();
        auto dir = fs::absolute(options.output).lexically_normal();
        if (options.stagedModel.empty() || requested != dir / options.stagedModel)
            throw Error("--verify-only requires --emit-rocq to name a model inside the batch");
    }
    std::optional<TempDir> modelStage;
    if (!options.stagedModel.empty())
        options.rocqFile = modelStage.emplace().path() / "Model.v";
    Program program;
    auto checked = [&] {
        try {
            return checkProgram(program, options);
        } catch (const Error&) {
            // A rejected program never acquires Verified. Expose just the
            // recorded source goals for comparison with the model.
            if (options.dump && !program.obligations.empty()) {
                std::cout << "unverified obligations\n";
                for (auto& goal : program.obligations)
                    std::cout << "  " << goal.describe() << '\n';
                std::cout << std::flush;
            }
            throw;
        }
    }();
    bool emit = options.action == "build" || options.emitInterface;
    // Memory contracts also cover the actual cleanup edges after erasure.
    const auto runtime = emit || options.dumpRuntime || !checked.memoryPlans().empty()
                             ? std::optional{lower(checked)}
                             : std::nullopt;
    // Keep the model on the first line when it accompanies Core or IR dumps.
    if (options.model)
        std::cout << checked.model() << '\n';
    if (options.dump)
        std::cout << checked.dump() << std::flush;
    if (options.dumpRuntime)
        std::cout << runtime->dump() << std::flush;
    if (emit) {
        std::optional<InterfaceFile> library;
        if (options.emitInterface)
            library = emitInterface(checked);
        options.linkInputs = checked.linkInputs(options);
        int result =
            build(*runtime, options, library ? &*library : nullptr, &program.packages->sources);
        if (options.verifyOnly && !result) {
            if (options.nativeOptions.contains("--lto"))
                std::cout << "verified LTO batch " << runtime->entry
                          << " (read-only, objects not loaded)\n";
            else if (options.nativeOptions.contains("--profile-generate") ||
                     options.nativeOptions.contains("--profile-use"))
                std::cout << "verified profile batch " << runtime->entry
                          << " (read-only, objects not loaded)\n";
            else if (options.nativeOptions.contains("--standalone"))
                std::cout << "verified standalone batch " << runtime->entry
                          << " (read-only, private dependencies checked, future_loads=unbound)\n";
            else
                std::cout << "verified linked batch " << runtime->entry
                          << " (read-only, sealed image loaded, future_loads=unbound)\n";
        }
        return result;
    }
    if (options.action == "verify" && !options.model)
        std::cout << checked.status() << '\n';
    return 0;
} catch (const std::exception& err) {
    std::cerr << "ebi: " << err.what() << '\n';
    return 1;
}
