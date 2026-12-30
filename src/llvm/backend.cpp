#include "binding.hpp"
#include "ebi/contracts.hpp"
#include "entry_contracts.hpp"
#include "if_conversion.hpp"
#include "lower.hpp"
#include "lto_batch.hpp"
#include "pgo_engine.hpp"
#include "record_reuse.hpp"
#include "runtime_visit.hpp"
#include "stack_contracts.hpp"
#include "stack_variants.hpp"
#ifdef EBI_NATIVE_BINDINGS
#include "standalone.hpp"
#endif
#include "transfers.hpp"
#include "updates.hpp"
#include "variant_fusion.hpp"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <charconv>

namespace ebi::aot {
namespace {
constexpr auto triple = "x86_64-unknown-linux-gnu";

struct PreparedModule {
    // The context must outlive the IR and all clones used for emission.
    std::unique_ptr<llvm::LLVMContext> context;
    std::unique_ptr<llvm::Module> ir;
    llvm::json::Object report;
    ConditionalInputs inputs;
};

struct RecordTrial {
    std::set<std::string> implementations;
    std::map<std::string, uint64_t> countdowns;
    Options options;
};

struct Plan final : TargetPlan {
    unsigned level{2};
    LoweringOptions lowering;
    std::optional<HostInteger> host;
    bool ir{}, assembly{}, layout{}, allocation{}, optimization{}, versionLoops{true}, stack{}, cells{};
    bool standalone{}, conditional{};
    std::optional<Loc> handoff;
    EntryClosures fixedEntries;
    std::optional<RecordTrial> recordTrial;
    std::string lto;
    std::optional<ProfileInput> profile;
    std::optional<uint64_t> noGcBudget;
    std::string cpu{"x86-64"};
    std::string features;
    std::string runtime, linkInputs;
    std::map<std::string, PreparedModule> prepared;
    using TargetPlan::TargetPlan;
};

std::unique_ptr<llvm::TargetMachine> makeMachine(const Plan& plan) {
    static const bool initialized = !llvm::InitializeNativeTarget() &&
                                    !llvm::InitializeNativeTargetAsmPrinter() &&
                                    !llvm::InitializeNativeTargetAsmParser();
    if (!initialized)
        throw Error("E_LLVM_TARGET: could not initialize the native target");
    std::string reason;
    llvm::Triple host(triple);
    const auto* target = llvm::TargetRegistry::lookupTarget(host, reason);
    if (!target)
        throw Error("E_LLVM_TARGET: " + reason);
    llvm::TargetOptions opts;
    opts.AllowFPOpFusion = llvm::FPOpFusion::Strict;
    opts.EmitStackSizeSection = plan.stack || !plan.fixedEntries.empty() || plan.recordTrial;
    constexpr llvm::CodeGenOptLevel levels[] = {
        llvm::CodeGenOptLevel::None, llvm::CodeGenOptLevel::Less, llvm::CodeGenOptLevel::Default,
        llvm::CodeGenOptLevel::Aggressive};
    auto* machine = target->createTargetMachine(
        host, plan.cpu, plan.features, opts, llvm::Reloc::PIC_, std::nullopt, levels[plan.level]);
    if (!machine)
        throw Error("E_LLVM_TARGET: could not create the x86-64 machine");
    return std::unique_ptr<llvm::TargetMachine>(machine);
}

void check(const llvm::Module& module, const Loc& loc) {
    std::string details;
    llvm::raw_string_ostream stream(details);
    if (llvm::verifyModule(module, &stream))
        fail(loc, "E_LLVM_IR: LLVM rejected generated IR\n" + details);
}

void optimize(llvm::Module& module, llvm::TargetMachine& machine, const Plan& plan,
              llvm::json::Object& report, const Loc& loc, ConditionalInputs& inputs) {
    report["variant_fusion"] = llvm::json::Array{};
    if (!plan.level)
        return;
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager scc;
    llvm::ModuleAnalysisManager modules;
    llvm::PassInstrumentationCallbacks events;
    llvm::PassBuilder passes(&machine, {}, std::nullopt, inputs.empty() ? nullptr : &events);
    // Adjacent field initializers can become a call to memset. Keep the
    // candidate inside the closed host graph. Both IR and machine checks
    // still reject unverified helpers, including any added during codegen.
    if (plan.recordTrial)
        functions.registerPass([&] {
            llvm::TargetLibraryInfoImpl library(module.getTargetTriple());
            library.setUnavailable(llvm::LibFunc_memset);
            return llvm::TargetLibraryAnalysis(std::move(library));
        });
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(scc);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, scc, modules);
    inputs.optimize(
        module,
        [&] {
            auto fusion = fuseVariants(module, functions);
            if (!fusion.empty()) {
                check(module, loc);
                report["variant_fusion"] = std::move(fusion);
            }
            const llvm::OptimizationLevel levels[] = {
                llvm::OptimizationLevel::O0, llvm::OptimizationLevel::O1,
                llvm::OptimizationLevel::O2, llvm::OptimizationLevel::O3};
            auto pipeline = passes.buildPerModuleDefaultPipeline(levels[plan.level]);
            pipeline.run(module, modules);
        },
        &passes);
}

std::string irText(const llvm::Module& module) {
    std::string text;
    llvm::raw_string_ostream out(text);
    module.print(out, nullptr);
    return text;
}

// Only these companions can be retired by a later build of the same
// module. Never interpret a path read from an old report as a filename.
constexpr const char* companions[] = {".before.ll",       ".ll",       ".s",      ".layout.json",
                                      ".allocation.json", ".opt.json", ".so",     ".run",
                                      ".link.json",       ".lto.bc",   ".lto.obj"};

std::string fileDigest(const fs::path& file) {
    return digest(readFile(file));
}

void writeReport(const fs::path& path, llvm::json::Object report) {
    writeFile(path, llvm::formatv("{0:2}\n", llvm::json::Value(std::move(report))).str());
}

void writeAbi(const Plan& plan, const fs::path& staging, const std::string& module,
              llvm::json::Object report) {
    // Inventory is used only for publication housekeeping. The verifier
    // below compares independently reproduced bytes, including this file.
    llvm::json::Object inventory;
    for (auto suffix : companions) {
        auto file = module + suffix;
        if (std::ranges::find(plan.artifacts, fs::path(file)) != plan.artifacts.end())
            inventory[suffix] = fileDigest(staging / file);
    }
    report["companion_sha256"] = std::move(inventory);
    writeReport(staging / (module + ".abi.json"), std::move(report));
}

// A shared image belongs to all of its input objects. Check both directions:
// the entry report and every member inventory, including reports belonging
// to modules omitted from this invocation. A missing sidecar on the module
// being replaced must not let an old image survive a partial rebuild.
void requireWholeBatches(const RuntimeProgram& program, const fs::path& dir) {
    std::set<std::string> replacing;
    for (const auto& module : program.modules)
        replacing.insert(module.name);
    for (const auto& item : fs::directory_iterator(dir)) {
        const auto file = item.path().filename().string();
        const bool link = file.ends_with(".link.json");
        if ((!link && !file.ends_with(".abi.json")) || !fs::is_regular_file(item.symlink_status()))
            continue;
        auto value = llvm::json::parse(readFile(item.path()));
        if (!value) {
            llvm::consumeError(value.takeError());
            continue;
        }
        auto* root = value->getAsObject();
        if (!root)
            continue;
        const bool standalone = link && root->getString("stage") == "standalone ELF";
        if (link && !standalone && (root->getString("stage") != "linked ELF" ||
                     (root->getInteger("schema") == 1 && !root->get("members"))))
            continue;
        std::string_view suffix = link ? ".link.json" : ".abi.json";
        const auto filename = file.substr(0, file.size() - suffix.size());
        bool touched = replacing.contains(filename);
        auto* batch = link ? root : root->getObject("linked_batch");
        if (!batch) {
            // A linked object with no group must own the single-module image.
            // An absent or damaged marker on a secondary object is ambiguous.
            auto* inventory = root->getObject("companion_sha256");
            const bool owns = inventory && inventory->getString(".link.json") &&
                              (inventory->getString(".so") || inventory->getString(".run"));
            if (touched && (root->get("linked_batch") || root->get("lto") ||
                            (root->get("link_inputs_sha256") && !owns)))
                throw Error("E_OUTPUT_COLLISION: cannot identify linked batch in " + file);
            continue;
        }
        const auto name = root->getString("module").value_or("").str();
        const auto owner = batch->getString(link ? "module" : "entry").value_or("").str();
        const auto* members = batch->getArray(link ? "members" : "modules");
        std::set<std::string> group;
        touched |= replacing.contains(name) || replacing.contains(owner);
        if (members)
            for (const auto& member : *members) {
                auto* object = member.getAsObject();
                if (link && !object)
                    continue;
                auto module = link ? object->getString("module") : member.getAsString();
                if (module) {
                    touched |= replacing.contains(module->str());
                    group.insert(module->str());
                }
            }
        if (!touched)
            continue;
        // No path read from a manifest is used to select a file for removal.
        if (!members || members->size() != group.size() || group.size() < (standalone ? 1u : 2u) ||
            filename != name || (link && root->getInteger("schema") != (standalone ? 3 : 2)) ||
            !group.contains(owner) ||
            !group.contains(name) || !std::ranges::includes(replacing, group))
            throw Error("E_OUTPUT_COLLISION: rebuild all members of the linked batch in " + file);
    }
}

// These are static instruction sites, not estimates of dynamic work. A single
// site in a loop can execute many times. Final runtime costs remain unknown.
llvm::json::Array countSites(const llvm::Module& module) {
    llvm::json::Array functions;
    for (const auto& function : module) {
        if (function.isDeclaration())
            continue;
        unsigned instructions{}, indirect{}, stack{}, branches{}, loads{}, stores{}, fp{};
        llvm::json::Array calls;
        for (const auto& instruction : llvm::instructions(function)) {
            ++instructions;
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                if (const auto* target = call->getCalledFunction())
                    calls.push_back(target->getName().str());
                else
                    ++indirect;
            }
            stack += llvm::isa<llvm::AllocaInst>(instruction);
            // A single switch is one dispatch site, just like a branch.
            // A change in dispatch representation must not hide its cost.
            branches += llvm::isa<llvm::BranchInst, llvm::SwitchInst>(instruction);
            loads += llvm::isa<llvm::LoadInst>(instruction);
            stores += llvm::isa<llvm::StoreInst>(instruction);
            fp += instruction.getOpcode() == llvm::Instruction::FMul ||
                  instruction.getOpcode() == llvm::Instruction::FAdd ||
                  instruction.getOpcode() == llvm::Instruction::FSub ||
                  instruction.getOpcode() == llvm::Instruction::FDiv;
        }
        functions.push_back(llvm::json::Object{{"symbol", function.getName().str()},
                                               {"instructions", instructions},
                                               {"indirect_calls", indirect},
                                               {"direct_calls", std::move(calls)},
                                               {"stack_allocas", stack},
                                               {"branches", branches},
                                               {"loads", loads},
                                               {"stores", stores},
                                               {"float_operations", fp}});
    }
    return functions;
}

void generate(llvm::Module& module, llvm::TargetMachine& machine, const fs::path& path,
              llvm::CodeGenFileType type) {
    llvm::SmallVector<char> bytes;
    {
        llvm::raw_svector_ostream out(bytes);
        llvm::legacy::PassManager passes;
        if (machine.addPassesToEmitFile(passes, out, nullptr, type, false))
            throw Error("E_LLVM_EMIT: unsupported file type for " + path.string());
        passes.run(module);
    }
    writeFile(path, std::string_view(bytes.data(), bytes.size()));
}

auto openObject(const fs::path& path) {
    auto file = llvm::object::ObjectFile::createObjectFile(path.string());
    if (!file)
        throw Error("E_LLVM_ARTIFACT: " + llvm::toString(file.takeError()));
    return std::move(*file);
}

llvm::json::Array inspectEntries(const RuntimeModule& source, const fs::path& path,
                                 const Plan& plan) {
    return entryContractReport(source, plan.fixedEntries, *openObject(path).getBinary(),
                               plan.noGcBudget);
}

void verifyObject(const RuntimeProgram& program, const RuntimeModule& source, const fs::path& path,
                  bool probe, bool contextual, const HostInteger* host,
                  const llvm::json::Object* dispatch, bool profileVersion) {
    auto file = llvm::object::ObjectFile::createObjectFile(path.string());
    if (!file)
        fail(source.loc, "E_LLVM_ARTIFACT: " + llvm::toString(file.takeError()));
    auto* object = file->getBinary();
    if (!object->isELF() || !object->isRelocatableObject() ||
        object->getArch() != llvm::Triple::x86_64)
        fail(source.loc, "E_LLVM_ARTIFACT: expected relocatable x86-64 ELF for " + source.name);
    if (needsStack(program))
        auditStackContracts(program, *object);

    std::set<std::string> expected, hidden;
    if (profileVersion)
        hidden.insert("__llvm_profile_raw_version");
    if (dispatch)
        expected.insert(dispatch->getString("selector")->str());
    for (const auto& function : source.functions)
        if (function.exported)
            expected.insert(symbol(source.name, function.key));
        else if (probe && function.checkedExport)
            hidden.insert(symbol(source.name, function.key));
    for (const auto& item : object->symbols()) {
        auto flags = item.getFlags();
        if (!flags)
            fail(source.loc, "E_LLVM_ARTIFACT: " + llvm::toString(flags.takeError()));
        if (!(*flags & llvm::object::SymbolRef::SF_Global))
            continue;
        auto name = item.getName();
        if (!name)
            fail(source.loc, "E_LLVM_ARTIFACT: " + llvm::toString(name.takeError()));
        if (*flags & llvm::object::SymbolRef::SF_Undefined) {
            // Wide integer division and conversions may need compiler-rt.
            static const std::set<std::string> helpers{
                "__divti3",    "__udivti3",     "__modti3",    "__umodti3",
                "__floattisf", "__floatuntisf", "__floattidf", "__floatuntidf"};
            if (!helpers.contains(name->str()) && !(contextual && runtimeSymbol(*name)) &&
                !(host && *name == host->symbol))
                fail(source.loc, "E_LLVM_ARTIFACT: unsupported external symbol " + name->str());
        } else if (*flags & llvm::object::SymbolRef::SF_Hidden) {
            if (profileVersion && *name == "__llvm_profile_raw_version") {
                auto type = item.getType();
                if (!type)
                    fail(source.loc, "E_LLVM_ARTIFACT: " + llvm::toString(type.takeError()));
                if (*type != llvm::object::SymbolRef::ST_Data)
                    fail(source.loc, "E_LLVM_ARTIFACT: invalid profile version");
            }
            if (!hidden.erase(name->str()))
                fail(source.loc, "E_LLVM_ARTIFACT: unexpected hidden symbol " + name->str());
        } else if (!expected.erase(name->str()))
            fail(source.loc, "E_LLVM_ARTIFACT: unexpected public symbol " + name->str());
    }
    if (!expected.empty())
        fail(source.loc, "E_LLVM_ARTIFACT: missing entry " + *expected.begin());
    if (!hidden.empty())
        fail(source.loc, "E_LLVM_ARTIFACT: missing test-only entry " + *hidden.begin());
    auditTransfers(program, *object);
    auditUpdates(program, source, *object, probe);
}

class AotBackend final : public Backend {
    bool probe;

public:
    explicit AotBackend(bool checkedTest = false) : probe(checkedTest) {}
    TargetSpec capabilities(std::string_view name) const override {
        if (name != "linux-x86_64")
            throw Error("unknown LLVM target " + std::string(name));
        TargetSpec target{std::string(name),
                          triple,
                          probe ? "ebi-checked-probe-v1" : "ebi-test-v1",
                          64,
                          "ebi-v1",
                          {"controlled-entry", "checked-local", "strict-float"}};
#ifdef EBI_WITH_RUNTIME
#ifdef EBI_NATIVE_BINDINGS
        if (!probe)
            target.capabilities.insert("standalone-v1");
#endif
        target.capabilities.insert("resources-v1");
        target.capabilities.insert("raw-buffers-v1");
        target.capabilities.insert("data-stack-v1");
        target.capabilities.insert("caller-slots-v1");
        target.capabilities.insert("atom-receive-v1");
        target.capabilities.insert("yield-v1");
        target.capabilities.insert("waiting-calls-v1");
#ifdef EBI_WITH_GC
        target.capabilities.insert("movable-bytes-v1");
#endif
#endif
        return target;
    }

    std::unique_ptr<const TargetPlan> validate(const RuntimeProgram& program,
                                               const TargetSpec& target,
                                               const Options& options) const override {
        return prepare(program, target, options, true);
    }

    std::unique_ptr<const TargetPlan> prepare(const RuntimeProgram& program,
                                              const TargetSpec& target, const Options& options,
                                              bool tryRecords) const {
        auto plan = std::make_unique<Plan>(target);
        plan->stack = needsStack(program);
        if (program.firstGcSite && !target.capabilities.contains("movable-bytes-v1"))
            fail(*program.firstGcSite, "E_TARGET_CAPABILITY: llvm/" + target.name +
                                           " gc:hint/1 requires EBI_ENABLE_RUNTIME=ON and "
                                           "EBI_ENABLE_GC=ON");
#ifndef EBI_WITH_RUNTIME
        if (program.firstAllocationSite)
            fail(*program.firstAllocationSite, "E_TARGET_CAPABILITY: llvm/" + target.name +
                     " heap and Arena allocation require EBI_ENABLE_RUNTIME=ON");
        if (needsStack(program))
            for (const auto& module : program.modules)
                for (const auto& function : module.functions)
                    if (auto it = function.requirements.find("stack");
                        it != function.requirements.end())
                        fail(it->second.empty() ? function.loc : it->second.front(),
                             "E_TARGET_CAPABILITY: llvm/" + target.name +
                                 " stack requires EBI_ENABLE_RUNTIME=ON");
        if (needsContext(program))
            fail(program.modules.front().loc,
                 "E_LLVM_UNSUPPORTED: native resources require EBI_ENABLE_RUNTIME=ON");
#endif
        auto link = options.nativeOptions.find("--link-runtime");
        const bool training = options.nativeOptions.contains("--profile-generate");
        auto use = options.nativeOptions.find("--profile-use");
        const bool profiling = training || use != options.nativeOptions.end();
        // Profile the dispatch graph itself. Its target-specific kernels and
        // baseline selector must be identical for training and profile use.
        auto portableHost = [&] {
            const auto cpu = options.nativeOptions.find("--cpu");
            return !probe && !needsContext(program) && link == options.nativeOptions.end() &&
                   (cpu == options.nativeOptions.end() || cpu->second == "dispatch") &&
                   !options.nativeOptions.contains("--host-integer") &&
                   !options.nativeOptions.contains("--no-gc-budget");
        };
        if (profiling && ((training && use != options.nativeOptions.end()) || !portableHost()))
            throw Error("E_LLVM_OPTION: choose one profile mode for a baseline or dispatched "
                        "object build without a runtime or external adapters");
        if (auto request = options.nativeOptions.find("--lto");
            request != options.nativeOptions.end()) {
            plan->lto = request->second;
            plan->lowering.separateUnits = true;
            if ((plan->lto != "thin" && plan->lto != "full") || program.modules.size() < 2 ||
                !portableHost())
                throw Error("E_LLVM_OPTION: --lto thin or full requires a group of baseline or "
                            "dispatched modules without a runtime or external adapters");
            if (options.linkInputs.empty())
                throw Error("E_LINK_INPUTS: missing LTO input snapshot");
            plan->linkInputs = digest(options.linkInputs);
        }
        plan->standalone = options.nativeOptions.contains("--standalone");
        if (plan->standalone) {
            if (!target.capabilities.contains("standalone-v1") ||
                link == options.nativeOptions.end() || options.nativeOptions.contains("--cpu") ||
                options.nativeOptions.contains("--host-integer") || requiresUpdateBinding(program))
                throw Error("E_LINK_UNSUPPORTED: --standalone requires --link-runtime on native "
                            "baseline Linux x86-64 without host imports or mandatory updates");
#ifdef EBI_NATIVE_BINDINGS
            validateStandaloneEntry(program);
#endif
        } else if (link != options.nativeOptions.end() &&
                   (probe || plan->stack || needsMailbox(program) || options.nativeOptions.contains("--cpu")))
            throw Error("E_LINK_UNSUPPORTED: use a heap/update batch, baseline CPU and "
                        "no native stack or mailbox");
        bool seenLevel = false;
        for (const auto& [flag, value] : options.nativeOptions) {
            if (flag == "--link-runtime" || flag == "--standalone")
                continue;
            if (flag == "--emit-llvm")
                plan->ir = true;
            else if (flag == "--emit-asm")
                plan->assembly = true;
            else if (flag == "--layout-report")
                plan->layout = true;
            else if (flag == "--allocation-report")
                plan->allocation = true;
            else if (flag == "--opt-report")
                plan->optimization = true;
            else if (flag == "--no-loop-versioning")
                plan->versionLoops = false;
            else if (flag == "--no-sequence-fusion")
                plan->lowering.sequenceFusion = false;
            else if (flag == "--no-variant-layout")
                plan->lowering.layout = false;
            else if (flag == "--no-monad-normalization")
                plan->lowering.normalize = false;
            else if (flag == "--no-inline")
                plan->lowering.allowInline = false;
            else if (flag == "--host-integer") {
                if (probe || needsContext(program) || link != options.nativeOptions.end())
                    throw Error("E_LLVM_OPTION: --host-integer requires a context-free object build");
                plan->host = hostInteger(value);
            } else if (flag == "--cpu" && value == "dispatch")
                plan->lowering.dispatch = CpuLimit::Avx512;
            else if (flag == "--cpu-limit" || flag == "--lto" || flag == "--profile-generate" ||
                     flag == "--profile-use")
                continue; // Validated separately, independent of option order.
            else if (flag == "--no-gc-budget") {
                uint64_t budget{};
                const auto* end = value.data() + value.size();
                auto parsed = std::from_chars(value.data(), end, budget);
                if (parsed.ec != std::errc{} || parsed.ptr != end || !budget)
                    throw Error("E_LLVM_OPTION: --no-gc-budget requires a positive decimal u64");
                plan->noGcBudget = budget;
            } else if (flag == "--cpu" && value == "native") {
                auto host = llvm::Triple(llvm::sys::getDefaultTargetTriple());
                if (host.getArch() != llvm::Triple::x86_64 || !host.isOSLinux())
                    throw Error("E_LLVM_OPTION: --cpu native needs a matching Linux x86-64 host");
                plan->cpu = llvm::sys::getHostCPUName().str();
                // Override both enabled and disabled features. A CPU model
                // alone need not describe the host OS or hypervisor feature mask.
                std::map<std::string, bool> features;
                for (const auto& feature : llvm::sys::getHostCPUFeatures())
                    features.emplace(feature.getKey().str(), feature.getValue());
                if (features.empty())
                    throw Error("E_LLVM_OPTION: host CPU features are unavailable");
                for (const auto& [name, enabled] : features) {
                    if (!plan->features.empty())
                        plan->features += ',';
                    plan->features += enabled ? '+' : '-';
                    plan->features += name;
                }
            } else if (flag.size() == 3 && flag.starts_with("-O") && flag[2] >= '0' &&
                       flag[2] <= '3') {
                if (seenLevel)
                    throw Error("E_LLVM_OPTION: conflicting optimization levels");
                seenLevel = true;
                plan->level = flag[2] - '0';
            } else
                throw Error("E_LLVM_OPTION: llvm/" + target.name + " cannot honor " + flag +
                            (value.empty() ? "" : " " + value));
        }
        if (auto cap = options.nativeOptions.find("--cpu-limit");
            cap != options.nativeOptions.end()) {
            if (!plan->lowering.dispatch)
                throw Error("E_LLVM_OPTION: --cpu-limit requires --cpu dispatch");
            if (cap->second == "baseline")
                plan->lowering.dispatch = CpuLimit::Baseline;
            else if (cap->second == "avx2")
                plan->lowering.dispatch = CpuLimit::Avx2;
            else if (cap->second != "avx512")
                throw Error("E_LLVM_OPTION: unknown --cpu-limit " + cap->second);
        }
        if (plan->lowering.dispatch &&
            (plan->level < 2 || !plan->versionLoops || needsContext(program)))
            throw Error("E_LLVM_OPTION: --cpu dispatch requires -O2 or -O3, loop versioning "
                        "and a context-free object build");
        if (!plan->lto.empty() && plan->level < 2)
            throw Error("E_LLVM_OPTION: --lto requires -O2 or -O3");
        if (profiling && plan->level < 2)
            throw Error("E_LLVM_OPTION: profiling requires -O2 or -O3");
        const bool fixedHost = !profiling && plan->lto.empty() && !needsContext(program) &&
                               !options.nativeOptions.contains("--cpu") &&
                               link == options.nativeOptions.end();
        if (fixedHost)
            plan->fixedEntries = fixedEntryClosures(program);
        // A process stack or another context requirement changes the ABI
        // of every entry. The input proof covers the ordinary host ABI.
        if (plan->level >= 2 && !needsContext(program))
            for (const auto& unit : program.modules)
                for (const auto& fn : unit.functions)
                    visitTerms(fn.clauses, [&](const RuntimeNode& node) {
                        plan->conditional |= node->unpredictable;
                    });
        const bool recordHost = tryRecords && fixedHost && !plan->host &&
                                plan->fixedEntries.empty() && program.modules.size() == 1 &&
                                plan->level >= 2 && hasRecordUpdates(program.modules.front());
        bool needsBudget = false;
        for (const auto& module : program.modules) {
            if (profiling && std::ranges::none_of(module.functions, &RuntimeFunction::exported))
                throw Error("E_LLVM_OPTION: profiling requires public entries in each module");
            for (const auto& function : module.functions) {
                const bool entry = fixedEntryRequest(function) &&
                                   plan->fixedEntries.contains({module.name, function.key});
                for (const auto& [requirement, locations] : function.requirements) {
                    if (requirement == "pure" || requirement == "total")
                        continue;
                    if (profiling || !plan->lto.empty())
                        throw Error("E_LLVM_OPTION: profile and LTO modes cannot verify " +
                                    requirement);
                    if (entry && fixedEntryProperty(requirement)) {
                        if (requirement == "no_gc") {
                            needsBudget = true;
                            if (!plan->noGcBudget)
                                fail(locations.empty() ? function.loc : locations.front(),
                                     "E_TARGET_CAPABILITY: llvm/" + target.name +
                                         " cannot verify no_gc for " + module.name + ":" +
                                         label(function.sourceKey) + " without --no-gc-budget");
                        }
                        continue; // Conditional on both IR checks and the emitted ELF.
                    }
                    if (requirement == "in_place" || requirement == "no_copy") {
                        requireUpdateProof(program, module, function, requirement,
                                           locations.empty() ? function.loc : locations.front(),
                                           target.name, link != options.nativeOptions.end());
                        continue;
                    }
#ifdef EBI_WITH_RUNTIME
                    if (requirement == "stack")
                        continue; // The slot plan and actual lowering validate every site below.
                    if (requirement == "zero_alloc" && plan->stack &&
                        stackZeroCandidate(program, function))
                        continue; // Conditional until the IR and actual ELF both pass.
#endif
                    if ((requirement == "zero_alloc" || requirement == "no_alloc") &&
                        !function.exported && function.contract &&
                        function.contract->directForward && function.contract->forwardDrops.empty())
                        continue;
                    fail(locations.empty() ? function.loc : locations.front(),
                         "E_TARGET_CAPABILITY: llvm/" + target.name + " cannot verify " +
                             requirement + " for " + module.name + ":" + label(function.sourceKey));
                }
            }
            auto add = [&](std::string_view extension) {
                plan->artifacts.emplace_back(module.name + std::string(extension));
            };
            add(".o");
            add(".abi.json");
            if (!plan->lto.empty()) {
                add(".lto.bc");
                if (plan->lto == "thin" || module.name == program.entry)
                    add(".lto.obj");
            }
            if (link != options.nativeOptions.end() && module.name == program.entry) {
                add(plan->standalone ? ".run" : ".so");
                add(".link.json");
            }
            if (plan->ir) {
                add(".before.ll");
                add(".ll");
            }
            if (plan->assembly)
                add(".s");
            if (plan->layout)
                add(".layout.json");
            if (plan->allocation)
                add(".allocation.json");
            if (plan->optimization)
                add(".opt.json");
        }
        if (profiling) {
            if (options.linkInputs.empty())
                throw Error("E_LINK_INPUTS: missing profile input snapshot");
            plan->linkInputs = digest(options.linkInputs);
            plan->profile.emplace();
            plan->profile->identity =
                digest(std::string("ebi-ir-pgo-v1 LLVM " LLVM_VERSION_STRING " ") + target.abi +
                       " " + triple + " " + plan->linkInputs);
            if (!training) {
                const auto& path = use->second;
                std::error_code ec;
                if (!fs::is_regular_file(path, ec))
                    throw Error("E_LLVM_PROFILE: expected an indexed profile file " + path);
                try {
                    plan->profile->data = readFile(path);
                } catch (const Error& error) {
                    throw Error("E_LLVM_PROFILE: " + std::string(error.what()));
                }
            }
        }
        if (plan->noGcBudget && !needsBudget)
            throw Error("E_LLVM_OPTION: --no-gc-budget needs an entry requiring no_gc");
        // Reject unsupported runtime shapes before staging any artifacts.
        auto machine = makeMachine(*plan);
        bool usedHost{}, dispatched{};
        for (const auto& source : program.modules) {
            auto context = std::make_unique<llvm::LLVMContext>();
            auto ir = std::make_unique<llvm::Module>(source.name, *context);
            ir->setTargetTriple(machine->getTargetTriple());
            ir->setDataLayout(machine->createDataLayout());
            RecordReuseResult trial;
            auto lowering = plan->lowering;
            ConditionalInputs inputs;
            if (plan->conditional)
                lowering.conditionalInputs = &inputs;
            if (recordHost)
                lowering.recordReuse = &trial;
            auto report =
                translate(program, source, *ir, probe, plan->versionLoops && plan->level >= 2,
                          lowering, plan->host ? &*plan->host : nullptr);
            if (trial.applied)
                plan->recordTrial.emplace(std::move(trial.implementations),
                                          std::move(trial.countdowns), options);
            if (!plan->handoff && !report.getArray("handoffs")->empty()) {
                plan->handoff = source.loc;
                for (auto& function : source.functions) {
                    if (!function.contract)
                        continue;
                    const auto& events = function.contract->events;
                    auto it = std::ranges::find_if(events, [](const ResourceEvent& event) {
                        return event.action == Action::Move || event.action == Action::Return;
                    });
                    if (it == events.end())
                        continue;
                    plan->handoff = it->loc;
                    break;
                }
            }
            dispatched |= report.getObject("cpu_dispatch") != nullptr;
            if (!plan->fixedEntries.empty())
                prepareEntryContracts(source, plan->fixedEntries, *ir);
            if (plan->host)
                if (auto* adapter = ir->getFunction(plan->host->symbol))
                    usedHost |= adapter->isDeclaration() && !adapter->use_empty();
            check(*ir, source.loc);
            if (program.needsMemory)
                plan->cells |= auditCells(program, *ir, false, plan->lowering);
            auditTransfers(program, *ir);
            auditUpdates(program, *ir);
            plan->prepared.emplace(source.name,
                                   PreparedModule{std::move(context), std::move(ir),
                                                  std::move(report), std::move(inputs)});
        }
        if (plan->host && !usedHost)
            throw Error("E_LLVM_OPTION: --host-integer must select a used external call");
        if (plan->lowering.dispatch && !dispatched)
            throw Error("E_LLVM_OPTION: --cpu dispatch needs a verified unsigned reduction "
                        "with a safe length bound of at least 64");
        if (link != options.nativeOptions.end()) {
            if (!plan->standalone && !plan->cells && updateReport(program).empty())
                throw Error("E_LINK_UNSUPPORTED: --link-runtime requires cell operations or "
                            "a checked resource update");
            plan->runtime = runtimeArchive(link->second);
            if (options.linkInputs.empty())
                throw Error("E_LINK_INPUTS: missing source and configuration snapshot");
            plan->linkInputs = digest(options.linkInputs);
        }
        return plan;
    }

    void emit(const RuntimeProgram& program, const TargetPlan& targetPlan,
              const fs::path& staging) const override {
        const auto& plan = dynamic_cast<const Plan&>(targetPlan);
        emitBatch(program, plan, staging, plan.conditional);
    }

    void emitBatch(const RuntimeProgram& program, const Plan& plan, const fs::path& staging,
                   bool conditional) const {
        auto machine = makeMachine(plan);
        std::vector<llvm::json::Object> reports;
        const bool split = !plan.runtime.empty() && program.modules.size() > 1;
        llvm::json::Object lto, profile, group;
        llvm::json::Array records;
        std::map<std::string, std::unique_ptr<llvm::Module>> profiled;
        std::map<std::string, ConditionalInputs> inputs;
        auto clone = [&](const std::string& name) {
            const auto& prepared = plan.prepared.at(name);
            return prepared.inputs.clone(*prepared.ir, inputs[name]);
        };
        if (!plan.lto.empty()) {
            TranslationUnits units;
            for (const auto& source : program.modules) {
                const auto& member = plan.prepared.at(source.name);
                units.emplace(source.name, TranslationUnit{member.ir.get(), &member.inputs});
            }
            lto = emitLto(program, units, staging, plan.lto == "thin", plan.level,
                          plan.profile ? &*plan.profile : nullptr, records);
            lto["link_inputs_sha256"] = plan.linkInputs;
        } else if (plan.profile) {
            for (const auto& source : program.modules) {
                auto ir = clone(source.name);
                profileModule(*ir, source.name, *plan.profile, records);
                check(*ir, source.loc);
                profiled.emplace(source.name, std::move(ir));
            }
        }
        if (plan.profile) {
            validateProfile(*plan.profile, records);
            profile["mode"] = plan.profile->data ? "use" : "generate";
            profile["pipeline"] = plan.lto.empty() ? "ordinary" : plan.lto;
            profile["identity"] = plan.profile->identity;
            profile["sha256"] = nullptr;
            if (plan.profile->data)
                profile["sha256"] = digest(*plan.profile->data);
            profile["functions"] = std::move(records);
        }
        if ((!plan.lto.empty() || plan.profile) && program.modules.size() > 1) {
            llvm::json::Array members;
            for (const auto& source : program.modules)
                members.push_back(source.name);
            group["entry"] = program.entry;
            group["modules"] = std::move(members);
            auto evidence = llvm::json::Object(lto);
            if (plan.profile)
                evidence = llvm::json::Object{{"lto", llvm::json::Object(lto)},
                                              {"profile", llvm::json::Object(profile)}};
            group["link_sha256"] =
                digest(llvm::formatv("{0}", llvm::json::Value(std::move(evidence))).str());
        }
        for (const auto& source : program.modules) {
            const auto& prepared = plan.prepared.at(source.name);
            auto working =
                profiled.empty() ? clone(source.name) : std::move(profiled.at(source.name));
            auto& module = *working;
            auto report = prepared.report;
            if (!plan.lto.empty())
                report["lto"] = llvm::json::Object(lto);
            if (plan.profile)
                report["profile"] = llvm::json::Object(profile);
            if (!group.empty()) {
                report["linked_batch"] = llvm::json::Object(group);
                report["link_inputs_sha256"] = plan.linkInputs;
            }
            if (split) {
                // Every translation unit has private copies of its dependencies.
                // Keep their machine bodies distinct even when names coincide.
                auto section = unitSection(reports.size());
                for (auto& fn : module)
                    if (!fn.isDeclaration())
                        fn.setSection(section);
            }
            auto choices = specializeStacks(program, module);
            if (plan.stack || needsMailbox(program))
                protectProcessEntries(module);
            if (needsMailbox(program))
                report["mailbox_abi"] = "ebi-atom-receive-v1";
            if (module.getFunction("ebi_rt_v1_frame_cursor"))
                report["frame_abi"] = "ebi-resident-frame-v1";
            if (plan.stack)
                prepareStackContracts(program, module);
            check(module, source.loc);
            auto before = countSites(module);
            // Bind both IR stages even when --emit-llvm was not requested.
            // Verification regenerates this evidence from the checked input.
            llvm::json::Object handoffChecks;
            auto snapshot = [&](bool optimized) {
                if (!plan.ir && !plan.handoff)
                    return;
                auto text = irText(module);
                if (plan.ir)
                    writeFile(staging / (source.name + (optimized ? ".ll" : ".before.ll")), text);
                if (plan.handoff)
                    handoffChecks[optimized ? "after_sha256" : "before_sha256"] = digest(text);
            };
            snapshot(false);
            auto& bindings = inputs.at(source.name);
            optimize(module, *machine, plan, report, source.loc, bindings);
            check(module, source.loc);
            auto fixed = [&](const llvm::Function& fn) {
                return std::ranges::any_of(plan.fixedEntries, [&](const auto& entry) {
                    return entry.second.contains(fn.getName().split('.').first.str());
                });
            };
            bool converted =
                conditional && convertConditionalAccesses(module, bindings, fixed);
            if (converted)
                check(module, source.loc);
            if (!plan.fixedEntries.empty())
                auditEntryContracts(source, plan.fixedEntries, module);
            auto path = staging / (source.name + ".o");
            // Codegen mutates its input. Keep the IR intact while binding
            // each interval's stack check to actual post-optimization frames.
            if (plan.stack) {
                for (;;) {
                    auto copy = llvm::CloneModule(module);
                    generate(*copy, *machine, path, llvm::CodeGenFileType::ObjectFile);
                    if (!bindStackFrames(module, machineFrameSizes(*openObject(path).getBinary()),
                                         choices))
                        break;
                    check(module, source.loc);
                }
                report["stack_abi"] = "ebi-data-stack-v1";
                report["stack_selection"] = stackSelection(choices);
                auditStackContracts(program, module);
                report["stack_contracts"] = stackContractReport(program);
            }
            auditTransfers(program, module);
            auditUpdates(program, module);
            if (plan.cells)
                auditCells(program, module, true, plan.lowering);
            report["transfers"] = transferReport(program);
            report["updates"] = updateReport(program);
            llvm::json::Value after = countSites(module);
            snapshot(true);
            if (plan.handoff) {
                handoffChecks["method"] = "SSA identity and receiver, replayed LLVM IR and ELF";
                report["handoff_validation"] = std::move(handoffChecks);
            }
            if (plan.assembly) {
                auto copy = llvm::CloneModule(module);
                generate(*copy, *machine, staging / (source.name + ".s"),
                         llvm::CodeGenFileType::AssemblyFile);
            }
            report["target"] = triple;
            report["abi"] = plan.target.abi + (needsContext(program) ? "+resources-v1" : "");
            if (plan.host && !report.getArray("host_calls")->empty())
                report["abi"] = report.getString("abi")->str() + "+host-integer-v1";
            if (auto* create = module.getFunction("ebi_rt_v1_view_create");
                create && !create->use_empty())
                report["abi"] = report.getString("abi")->str() + "+movable-bytes-v1";
            report["optimization"] = plan.level;
            if (!report.getArray("cells")->empty()) {
                report["abi"] = report.getString("abi")->str() + "+cells-v2";
                report["cell_validation"] = "checked IR descriptors and reproduced ELF, runtime unbound";
            }
            report["compiler"] = "LLVM " LLVM_VERSION_STRING;
            report["stage"] = "relocatable ELF";
            report["cpu"] = plan.cpu;
            report["features"] = plan.features;
            report["data_layout"] = module.getDataLayoutStr();
            llvm::json::Array required;
            for (const auto& function : module)
                if (function.isDeclaration() && !function.use_empty() &&
                    runtimeSymbol(function.getName()))
                    required.push_back(function.getName().str());
            report["runtime_imports"] = std::move(required);
            std::optional<llvm::json::Array> recordBounds;
            if (const auto& trial = plan.recordTrial) {
                auto copy = llvm::CloneModule(module);
                generate(*copy, *machine, path, llvm::CodeGenFileType::ObjectFile);
                recordBounds =
                    recordReuseBounds(source, trial->implementations, trial->countdowns,
                                      *prepared.ir, module, *openObject(path).getBinary());
                if (!recordBounds) {
                    // Try the same checked private graph without address selection
                    // before giving up on the independent storage optimization.
                    if (converted)
                        return emitBatch(program, plan, staging, false);
                    // This single host object is still private staging data.
                    // Regenerate its entire batch with the same checks, but
                    // without the optional implementation. Never retry an
                    // artifact mismatch or an unsatisfied source contract.
                    auto ordinary = prepare(program, plan.target, trial->options, false);
                    return emit(program, *ordinary, staging);
                }
            } else if (!plan.stack)
                generate(module, *machine, path, llvm::CodeGenFileType::ObjectFile);
            if (!plan.fixedEntries.empty()) {
                auto entries = inspectEntries(source, path, plan);
                if (!entries.empty())
                    report["entry_contracts"] = std::move(entries);
            }
            report["object_bytes"] = fs::file_size(path);
            auto summary = [&](std::string_view suffix, llvm::json::Object extra) {
                for (auto key : {"schema", "module", "target", "abi", "cpu", "stage", "compiler",
                                 "optimization", "object_bytes", "features", "runtime_imports"})
                    extra[key] = report[key];
                if (!report.getArray("cells")->empty()) extra["cells"] = report["cells"];
                if (!report.getArray("updates")->empty()) extra["updates"] = report["updates"];
                if (plan.handoff) {
                    extra["handoffs"] = report["handoffs"];
                    extra["handoff_validation"] = report["handoff_validation"];
                }
                if (report.get("profile"))
                    extra["profile"] = report["profile"];
                if (report.get("lto"))
                    extra["lto"] = report["lto"];
                if (report.get("cpu_dispatch"))
                    extra["cpu_dispatch"] = report["cpu_dispatch"];
                if (report.get("entry_contracts"))
                    extra["entry_contracts"] = report["entry_contracts"];
                if (recordBounds && suffix == ".opt.json")
                    extra["record_reuse"] = std::move(*recordBounds);
                extra["backend"] = "llvm";
                extra["source"] = source.loc.str();
                if (report.get("mailbox_abi")) {
                    for (auto key : {"mailbox_abi", "receives", "yields", "invokes"})
                        extra[key] = report[key];
                }
                if (report.get("frame_abi"))
                    extra["frame_abi"] = report["frame_abi"];
                if (plan.stack) {
                    extra["stack_abi"] = report["stack_abi"];
                    extra["stack_sites"] = report["stack_sites"];
                    extra["stack_contracts"] = report["stack_contracts"];
                    extra["stack_selection"] = report["stack_selection"];
                    extra["logical_stack_peak_bytes"] = nullptr;
                    extra["process_stack_peak_bytes"] = nullptr;
                    extra["native_stack_peak_bytes"] = nullptr;
                }
                writeReport(staging / (source.name + std::string(suffix)), std::move(extra));
            };
            if (plan.layout)
                summary(".layout.json",
                        llvm::json::Object{{"unit", "bytes"},
                                           {"entries", report["entries"]},
                                           {"data_layout", report["data_layout"]},
                                           {"calling_convention", report["calling_convention"]}});
            if (plan.allocation)
                summary(".allocation.json",
                        llvm::json::Object{{"unit", "static LLVM IR sites"},
                                           {"operations", report["operations"]},
                                           {"ownership", report["ownership"]},
                                           {"transfers", report["transfers"]},
                                           {"after", after},
                                           {"native_allocations", nullptr},
                                           {"native_allocation_bytes", nullptr},
                                           {"cleanup_count", nullptr},
                                           {"peak_stack_bytes", nullptr},
                                           {"copied_bytes", nullptr},
                                           {"gc_heap_words", nullptr},
                                           {"evidence", "dynamic and post-link costs unknown"}});
            if (plan.optimization)
                summary(
                    ".opt.json",
                    llvm::json::Object{
                        {"unit", "static LLVM IR sites"},
                        {"before", std::move(before)},
                        {"loop_versions", report["loop_versions"]},
                        {"sequence_fusion", report["sequence_fusion"]},
                        {"sequence_loops", report["sequence_loops"]},
                        {"variant_fusion", report["variant_fusion"]},
                        {"variant_costs", report["variant_costs"]},
                        {"binds", report["binds"]},
                        {"after", std::move(after)},
                        {"operations", report["operations"]},
                        {"reason", plan.level ? "LLVM default per-module pipeline with strict FP"
                                              : "no IR optimizations requested"}});
            if (plan.runtime.empty())
                writeAbi(plan, staging, source.name, std::move(report));
            else
                reports.push_back(std::move(report));
        }
        if (plan.runtime.empty())
            return;
        auto path = staging / (program.entry + ".link.json");
        llvm::json::Object image;
#ifdef EBI_NATIVE_BINDINGS
        if (plan.standalone) {
            const auto& entry = plan.prepared.at(program.entry);
            llvm::LLVMContext context;
            llvm::Module adapter("ebi.start", context);
            adapter.setTargetTriple(machine->getTargetTriple());
            adapter.setDataLayout(machine->createDataLayout());
            auto metadata = prepareStandaloneEntry(program, adapter, entry.report);
            check(adapter, program.modules.front().loc);
            TempDir temporary;
            auto object = temporary.path() / "adapter.o";
            generate(adapter, *machine, object, llvm::CodeGenFileType::ObjectFile);
            image = linkStandalone(program, staging, plan.runtime, plan.level, plan.linkInputs,
                                   readFile(object), std::move(metadata));
        } else
#endif
            image = linkImage(program, staging, plan.runtime, plan.level);
        if (requiresUpdateBinding(program))
            reportLinkedUpdates(program, image, plan.linkInputs);
        writeReport(path, std::move(image));
        llvm::json::Object batch;
        if (split) {
            llvm::json::Array members;
            for (const auto& module : program.modules)
                members.push_back(module.name);
            batch["entry"] = program.entry;
            batch["modules"] = std::move(members);
            batch["link_sha256"] = fileDigest(path);
        }
        for (size_t i = 0; i < reports.size(); ++i) {
            auto& report = reports[i];
            report["link_inputs_sha256"] = plan.linkInputs;
            if (split)
                report["linked_batch"] = llvm::json::Object(batch);
            writeAbi(plan, staging, program.modules[i].name, std::move(report));
        }
    }

    void verifyArtifact(const RuntimeProgram& program, const TargetPlan& targetPlan,
                        const fs::path& staging, ArtifactStage stage) const override {
        const bool batch = stage == ArtifactStage::Compile || stage == ArtifactStage::Submitted;
        if (!batch && stage != ArtifactStage::Object)
            throw Error("E_LLVM_ARTIFACT: the controlled ABI verifies relocatable objects only");
        const auto& plan = dynamic_cast<const Plan&>(targetPlan);
        for (const auto& module : program.modules)
            verifyObject(program, module, staging / (module.name + ".o"), probe,
                         needsContext(program), plan.host ? &*plan.host : nullptr,
                         plan.prepared.at(module.name).report.getObject("cpu_dispatch"),
                         plan.lto.empty() && plan.profile && !plan.profile->data &&
                             &module == &program.modules.front());
        // A supplied object can still contain a private update even if
        // the replacement source has no records or now requires a context.
        // Always reproduce submitted bytes after the structural audits.
        const bool verifyHost = plan.host || plan.lowering.dispatch || !plan.fixedEntries.empty() ||
                                !plan.lto.empty() || plan.profile || plan.recordTrial;
        if (stage == ArtifactStage::Compile && !plan.conditional && !verifyHost &&
            !plan.standalone && !plan.cells && !plan.handoff && updateReport(program).empty())
            return;
        TempDir reference;
        emit(program, targetPlan, reference.path());
        for (const auto& path : plan.artifacts) {
            bool object =
                path.extension() == ".o" || path.extension() == ".obj" || path.extension() == ".bc";
            if (!object && !batch)
                continue;
            auto file = staging / path;
            auto status = fs::symlink_status(file);
            if (!fs::is_regular_file(status) ||
                (path.extension() == ".run" && status.permissions() != fs::perms(0755)) ||
                readFile(file) != readFile(reference.path() / path)) {
                std::string code = !plan.runtime.empty() ? "E_LINK_ARTIFACT: "
                                   : verifyHost          ? "E_LLVM_ARTIFACT: "
                                   : plan.cells          ? "E_CELL_ARTIFACT: "
                                   : !updateReport(program).empty() ? "E_UPDATE_ARTIFACT: "
                                   : plan.handoff        ? "E_TRANSFER_COST: "
                                                         : "E_LLVM_ARTIFACT: ";
                auto reason = code + "missing or inconsistent checked artifact " + path.string();
                if (plan.handoff)
                    fail(*plan.handoff, reason + " during ownership transfer replay");
                throw Error(reason);
            }
        }
        // Loading is limited to the private, independently emitted reference.
        if (batch && !plan.runtime.empty() && !plan.standalone)
            verifyImage(program, reference.path());
    }

    std::vector<fs::path> superseded(const RuntimeProgram& program, const TargetPlan& plan,
                                     const fs::path& dir) const override {
        requireWholeBatches(program, dir);
        std::vector<fs::path> retired;
        for (const auto& module : program.modules) {
            auto abi = dir / (module.name + ".abi.json");
            // An incomplete prior batch still owns its companions. If the
            // inventory is missing, never mix its shared image with a new .o.
            const auto status = fs::symlink_status(abi);
            std::vector<const char*> old;
            for (auto suffix : companions) {
                fs::path file = module.name + suffix;
                // An executable is also a possible user-supplied program.
                // Establish ownership before either replacement or removal.
                if ((file.extension() == ".run" || file.extension() == ".bc" ||
                     file.extension() == ".obj" ||
                     std::ranges::find(plan.artifacts, file) == plan.artifacts.end()) &&
                    fs::exists(fs::symlink_status(dir / file)))
                    old.push_back(suffix);
            }
            if (old.empty())
                continue;
            if (!fs::is_regular_file(status)) {
                if (!fs::exists(status) &&
                    !fs::exists(fs::symlink_status(dir / (module.name + ".lto.bc"))) &&
                    !fs::exists(fs::symlink_status(dir / (module.name + ".lto.obj"))) &&
                    !fs::exists(fs::symlink_status(dir / (module.name + ".o"))) &&
                    !fs::exists(fs::symlink_status(dir / (module.name + ".run"))) &&
                    !fs::exists(fs::symlink_status(dir / (module.name + ".link.json"))))
                    continue;
                throw Error("E_OUTPUT_COLLISION: missing or invalid inventory " + abi.string());
            }
            auto previous = llvm::json::parse(readFile(abi));
            if (!previous) {
                llvm::consumeError(previous.takeError());
                throw Error("E_OUTPUT_COLLISION: cannot identify prior reports for " +
                            abi.string());
            }
            auto* root = previous->getAsObject();
            auto* inventory = root ? root->getObject("companion_sha256") : nullptr;
            for (auto suffix : old) {
                fs::path file = module.name + suffix;
                auto actual = fs::symlink_status(dir / file);
                if (!inventory || root->getString("module") != llvm::StringRef(module.name) ||
                    !fs::is_regular_file(actual) ||
                    (file.extension() == ".run" && actual.permissions() != fs::perms(0755)) ||
                    inventory->getString(suffix) != llvm::StringRef(fileDigest(dir / file)))
                    throw Error("E_OUTPUT_COLLISION: cannot retire unrecognized or modified file " +
                                (dir / file).string());
                if (std::ranges::find(plan.artifacts, file) == plan.artifacts.end())
                    retired.push_back(file);
            }
        }
        return retired;
    }
};
} // namespace
} // namespace ebi::aot

namespace ebi {
const Backend& llvmBackend() {
    static const aot::AotBackend backend;
    return backend;
}
#ifdef EBI_BUILD_AOT_PROBE
const Backend& llvmProbeBackend() {
    static const aot::AotBackend backend(true);
    return backend;
}
#endif
} // namespace ebi
