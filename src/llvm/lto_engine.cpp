#include "lto_engine.hpp"

#include "ebi/source.hpp"
#include "if_conversion.hpp"

#include <llvm/Analysis/ModuleSummaryAnalysis.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/LTO/LTO.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/Caching.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/Threading.h>
#include <llvm/Target/TargetMachine.h>

#include <memory>
#include <mutex>
#include <set>

namespace ebi::aot {
namespace {
constexpr auto triple = "x86_64-unknown-linux-gnu";
constexpr auto cpu = "x86-64";

[[noreturn]] void reject(const std::string& reason) {
    throw Error("E_LLVM_LTO: " + reason);
}

template <class T>
T checked(llvm::Expected<T> result) {
    if (!result)
        reject(llvm::toString(result.takeError()));
    return std::move(*result);
}

void check(llvm::Error error) {
    if (error)
        reject(llvm::toString(std::move(error)));
}

llvm::CodeGenOptLevel initializeTarget(unsigned level) {
    static const bool initialized = !llvm::InitializeNativeTarget() &&
                                    !llvm::InitializeNativeTargetAsmPrinter() &&
                                    !llvm::InitializeNativeTargetAsmParser();
    if (!initialized)
        reject("could not initialize the native target");
    if (level != 2 && level != 3)
        reject("expected -O2 or -O3");
    return level == 3 ? llvm::CodeGenOptLevel::Aggressive : llvm::CodeGenOptLevel::Default;
}

void verify(const llvm::Module& module) {
    std::string reason;
    llvm::raw_string_ostream stream(reason);
    if (llvm::verifyModule(module, &stream))
        reject("invalid IR for " + module.getName().str() + "\n" + reason);
}
} // namespace

std::string ltoBitcode(llvm::Module& module, bool thin, unsigned level,
                       ConditionalInputs& inputs) {
    auto cg = initializeTarget(level);
    if (module.getTargetTriple().str() != triple)
        reject("expected Linux x86-64 bitcode");
    std::string reason;
    auto* target = llvm::TargetRegistry::lookupTarget(module.getTargetTriple(), reason);
    if (!target)
        reject(reason);
    llvm::TargetOptions options;
    options.AllowFPOpFusion = llvm::FPOpFusion::Strict;
    std::unique_ptr<llvm::TargetMachine> machine(target->createTargetMachine(
        module.getTargetTriple(), cpu, "", options, llvm::Reloc::PIC_, std::nullopt, cg));
    if (!machine || module.getDataLayout() != machine->createDataLayout())
        reject("incompatible target layout");

    module.setPICLevel(llvm::PICLevel::BigPIC);
    module.setModuleFlag(llvm::Module::Error, "ThinLTO", uint32_t(thin));
    module.setModuleFlag(llvm::Module::Error, "EnableSplitLTOUnit", uint32_t(!thin));
    verify(module);
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager scc;
    llvm::ModuleAnalysisManager modules;
    llvm::PassInstrumentationCallbacks events;
    llvm::PassBuilder passes(machine.get(), {}, std::nullopt, inputs.empty() ? nullptr : &events);
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(scc);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, scc, modules);
    auto opt = level == 3 ? llvm::OptimizationLevel::O3 : llvm::OptimizationLevel::O2;
    inputs.optimize(
        module,
        [&] {
            auto prelink = thin ? passes.buildThinLTOPreLinkDefaultPipeline(opt)
                                : passes.buildLTOPreLinkDefaultPipeline(opt);
            prelink.run(module, modules);
        },
        &passes);
    verify(module);
    if (convertConditionalAccesses(module, inputs)) {
        modules.invalidate(module, llvm::PreservedAnalyses::none());
        verify(module);
    }

    // Build the summary after pre-link optimization, so imports and the
    // module hash describe exactly the definitions written to bitcode.
    const auto& index = modules.getResult<llvm::ModuleSummaryIndexAnalysis>(module);
    std::string bytes;
    llvm::raw_string_ostream stream(bytes);
    llvm::WriteBitcodeToFile(module, stream, false, &index, true);
    return bytes;
}

std::map<std::string, std::string> runLto(const std::map<std::string, std::string>& inputs,
                                          const std::string& entry, bool thin, unsigned level) {
    if (inputs.size() < 2 || !inputs.contains(entry))
        reject("expected a complete batch containing the entry module");
    llvm::lto::Config config;
    config.CPU = cpu;
    config.Options.AllowFPOpFusion = llvm::FPOpFusion::Strict;
    config.RelocModel = llvm::Reloc::PIC_;
    config.OptLevel = level;
    config.CGOptLevel = initializeTarget(level);
    std::mutex lock;
    std::string diagnostics;
    config.DiagHandler = [&](const llvm::DiagnosticInfo& info) {
        if (info.getSeverity() == llvm::DS_Error) {
            std::lock_guard guard(lock);
            llvm::raw_string_ostream stream(diagnostics);
            llvm::DiagnosticPrinterRawOStream printer(stream);
            info.print(printer);
            stream << '\n';
        }
    };

    // Input buffers and their stable module identifiers live until the
    // entire link finishes. Resolve all definitions before adding any file.
    std::set<std::string> definitions;
    std::vector<std::unique_ptr<llvm::lto::InputFile>> files;
    for (const auto& [name, bytes] : inputs) {
        llvm::MemoryBufferRef buffer(bytes, name);
        auto info = checked(llvm::getBitcodeLTOInfo(buffer));
        if (!info.HasSummary || info.IsThinLTO != thin || info.UnifiedLTO)
            reject("incompatible LTO summary for " + name);
        auto file = checked(llvm::lto::InputFile::create(buffer));
        if (file->getTargetTriple() != triple)
            reject("incompatible target for " + name);
        for (const auto& symbol : file->symbols())
            if (!symbol.isUndefined() && !definitions.insert(symbol.getName().str()).second)
                reject("multiple definitions of " + symbol.getName().str());
        files.push_back(std::move(file));
    }

    llvm::lto::LTO link(std::move(config),
                        llvm::lto::createInProcessThinBackend(llvm::hardware_concurrency(1)));
    bool imports = false;
    for (auto& file : files) {
        std::vector<llvm::lto::SymbolResolution> resolution;
        for (const auto& symbol : file->symbols()) {
            if (symbol.isUndefined()) {
                if (!definitions.contains(symbol.getName().str()))
                    reject("unresolved import " + symbol.getName().str());
                imports = true;
            }
            // The batch supplies the final definition. It may be inlined
            // internally and must remain callable by the ordinary host.
            auto& r = resolution.emplace_back();
            r.Prevailing = !symbol.isUndefined();
            r.FinalDefinitionInLinkageUnit = true;
            r.VisibleToRegularObj = !symbol.isUndefined();
        }
        check(link.add(std::move(file), resolution));
    }
    if (!imports)
        reject("no cross-module imports");

    // ThinLTO may reorder backends. Attribute streams by module identifier,
    // independent of task number or scheduling.
    const auto tasks = link.getMaxTasks();
    std::map<std::string, llvm::SmallVector<char, 0>> objects;
    check(link.run([&](unsigned task, const llvm::Twine& module)
                       -> llvm::Expected<std::unique_ptr<llvm::CachedFileStream>> {
        auto name = thin ? module.str() : entry;
        std::lock_guard guard(lock);
        if (task >= tasks || !inputs.contains(name) || objects.contains(name))
            return llvm::createStringError("unexpected LTO output for " + name);
        return std::make_unique<llvm::CachedFileStream>(
            std::make_unique<llvm::raw_svector_ostream>(objects[name]));
    }));
    if (!diagnostics.empty())
        reject(diagnostics);
    if (objects.size() != (thin ? inputs.size() : 1))
        reject("incomplete LTO output");
    std::map<std::string, std::string> result;
    for (const auto& [name, bytes] : objects) {
        if (bytes.empty())
            reject("empty LTO output for " + name);
        result.emplace(name, std::string(bytes.begin(), bytes.end()));
    }
    return result;
}
} // namespace ebi::aot
