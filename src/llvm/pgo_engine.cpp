#include "pgo_engine.hpp"

#include "ebi/source.hpp"

#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/ProfileData/InstrProfReader.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/Transforms/Instrumentation/InstrProfiling.h>
#include <llvm/Transforms/Instrumentation/PGOInstrumentation.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <algorithm>
#include <map>
#include <vector>

namespace ebi::aot {
namespace {
constexpr auto path = "/ebi.profdata";
constexpr auto rawVersion = "__llvm_profile_raw_version";

[[noreturn]] void reject(const std::string& reason) {
    throw Error("E_LLVM_PROFILE: " + reason);
}

template <class T>
T checked(llvm::Expected<T> result) {
    if (!result)
        reject(llvm::toString(result.takeError()));
    return std::move(*result);
}

void run(llvm::Module& ir, auto pass) {
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager scc;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder builder;
    builder.registerModuleAnalyses(modules);
    builder.registerCGSCCAnalyses(scc);
    builder.registerFunctionAnalyses(functions);
    builder.registerLoopAnalyses(loops);
    builder.crossRegisterProxies(loops, functions, scc, modules);
    llvm::ModulePassManager passes;
    passes.addPass(std::move(pass));
    passes.run(ir, modules);
}

auto read(const std::string& bytes) {
    using Header = llvm::IndexedInstrProf::Header;
    if (bytes.size() < sizeof(Header))
        reject("incomplete indexed profile header");
    auto reader = checked(
        llvm::IndexedInstrProfReader::create(llvm::MemoryBuffer::getMemBuffer(bytes, path)));
    if (reader->getVersion() != llvm::IndexedInstrProf::Version ||
        reader->getProfileKind() != llvm::InstrProfKind::IRInstrumentation)
        reject("expected an indexed LLVM IR instrumentation profile");
    // LLVM 21 ends a scalar IR profile with an empty vtable names section.
    // The reader otherwise silently accepts a second file appended to it.
    auto header =
        checked(Header::readFromBuffer(reinterpret_cast<const unsigned char*>(bytes.data())));
    if (header.VTableNamesOffset != bytes.size() - sizeof(uint64_t) ||
        llvm::support::endian::read64le(bytes.data() + header.VTableNamesOffset) != 0)
        reject("unexpected data at the end of the profile");
    return reader;
}

bool observed(const llvm::NamedInstrProfRecord& profile) {
    if (!profile.BitmapBytes.empty() || profile.getNumValueKinds() ||
        std::ranges::any_of(profile.Counts,
                            [](auto n) { return n > llvm::getInstrMaxCountValue(); }))
        reject("expected scalar counters for " + profile.Name.str());
    return std::ranges::any_of(profile.Counts, [](auto n) { return n != 0; });
}

struct Site {
    llvm::Function* function;
    std::string symbol;
    std::string record;
    uint64_t hash = 0;
    uint32_t counters = 0;
    bool trained = false;
};

// Derive each record from the actual instrumentation, including LLVM's
// file qualification of local symbols and its control-flow hash.
void describe(Site& site, llvm::Module& instrumented) {
    auto* function = instrumented.getFunction(site.function->getName());
    if (!function)
        reject("lost definition of " + site.symbol);
    site.record = llvm::getIRPGOFuncName(*function);
    if (!llvm::StringRef(site.record).ends_with(site.function->getName()))
        reject("profile name does not identify " + site.symbol);
    std::vector<bool> seen;
    for (auto& instruction : llvm::instructions(function)) {
        if (!llvm::isa<llvm::InstrProfInstBase>(instruction))
            continue;
        auto* counter = llvm::dyn_cast<llvm::InstrProfIncrementInst>(&instruction);
        if (!counter || llvm::getPGOFuncNameVarInitializer(counter->getName()) != site.record)
            reject("unexpected instrumentation for " + site.symbol);
        auto hash = counter->getHash()->getZExtValue();
        auto count = counter->getNumCounters()->getZExtValue();
        auto index = counter->getIndex()->getZExtValue();
        if (seen.empty()) {
            site.hash = hash;
            site.counters = count;
            seen.resize(count);
        }
        if (site.hash != hash || site.counters != count || index >= count || seen[index])
            reject("inconsistent counter layout for " + site.symbol);
        seen[index] = true;
    }
    if (seen.empty() || std::ranges::find(seen, false) != seen.end())
        reject("missing instrumentation for " + site.symbol);
}

void lower(llvm::Module& ir, bool first) {
    llvm::InstrProfOptions options;
    options.Atomic = true;
    run(ir, llvm::InstrProfilingLoweringPass(options));
    // One hidden definition selects the IR format over compiler-rt's weak
    // default. Give the LTO resolver exactly one prevailing definition.
    auto* version = ir.getNamedGlobal(rawVersion);
    if (!version || !version->hasHiddenVisibility() || !version->hasExternalLinkage() ||
        !version->use_empty())
        reject("invalid IR instrumentation version symbol");
    if (!first)
        version->eraseFromParent();
}

void annotate(llvm::Module& ir, const std::string& bytes, std::vector<Site>& sites) {
    auto reader = read(bytes);
    for (auto& site : sites) {
        auto profile = checked(reader->getInstrProfRecord(site.record, site.hash));
        if (profile.Name != site.record || profile.Hash != site.hash ||
            profile.Counts.size() != site.counters)
            reject("incompatible counters for " + site.symbol);
        site.trained = observed(profile);
    }
    auto files = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
    files->addFile(path, 0, llvm::MemoryBuffer::getMemBuffer(bytes, path));
    run(ir, llvm::PGOInstrumentationUse(path, "", false, files));
    if (!ir.getProfileSummary(false))
        reject("LLVM did not apply the profile summary");
    for (const auto& site : sites) {
        auto count = site.function->getEntryCount();
        if (!count || (count->getCount() != 0) != site.trained)
            reject("LLVM did not apply the profile for " + site.symbol);
    }
}
} // namespace

void profileModule(llvm::Module& ir, const std::string& module, const ProfileInput& input,
                   llvm::json::Array& records) {
    if (input.identity.empty() || module.empty() || ir.getProfileSummary(false) ||
        ir.getNamedValue(rawVersion))
        reject("expected a fresh module and a training identity");
    // LLVM's CFG hash alone does not distinguish different constants or
    // build options. Bind the checked snapshot to the profile names while
    // preserving the final callable symbols.
    auto prefix =
        "ebi_pgo_" + input.identity + "_" + std::to_string(module.size()) + "_" + module + "_";
    std::vector<Site> sites;
    for (auto& function : ir) {
        if (function.isDeclaration() || function.isIntrinsic())
            continue;
        auto symbol = function.getName().str();
        function.setName(prefix + symbol);
        if (function.getName() != prefix + symbol)
            reject("duplicate profile name for " + symbol);
        sites.push_back({&function, std::move(symbol), {}});
    }
    if (sites.empty())
        reject("no functions to profile in " + module);

    auto clone = input.data ? llvm::CloneModule(ir) : nullptr;
    auto& instrumented = clone ? *clone : ir;
    run(instrumented, llvm::PGOInstrumentationGen());
    for (auto& site : sites)
        describe(site, instrumented);
    if (input.data)
        annotate(ir, *input.data, sites);
    else
        lower(ir, records.empty());

    for (const auto& site : sites) {
        site.function->setName(site.symbol);
        if (site.function->getName() != site.symbol)
            reject("cannot restore symbol " + site.symbol);
        llvm::json::Object row{{"module", module},
                               {"symbol", site.symbol},
                               {"record", site.record},
                               {"hash", std::to_string(site.hash)},
                               {"counters", site.counters}};
        if (input.data)
            row["observed"] = site.trained;
        records.push_back(std::move(row));
    }
    std::string reason;
    llvm::raw_string_ostream stream(reason);
    if (llvm::verifyModule(ir, &stream))
        reject("invalid profile IR for " + module + "\n" + reason);
}

void validateProfile(const ProfileInput& input, const llvm::json::Array& records) {
    if (records.empty())
        reject("no profile records");
    std::map<llvm::StringRef, const llvm::json::Object*> expected;
    for (const auto& record : records) {
        auto* row = record.getAsObject();
        auto name = row ? row->getString("record") : std::nullopt;
        if (!name || !expected.emplace(*name, row).second)
            reject("invalid or duplicate profile record");
    }
    if (!input.data)
        return;

    // Lookups above check the selected functions. Traverse the whole index
    // once to also catch mixed profiles and additional hashes of old versions.
    auto reader = read(*input.data);
    bool trained = false;
    for (const auto& profile : *reader) {
        auto found = expected.find(profile.Name);
        if (found == expected.end())
            reject("unexpected profile record " + profile.Name.str());
        auto& row = *found->second;
        bool active = observed(profile);
        if (row.getString("hash") != std::to_string(profile.Hash) ||
            row.getInteger("counters") != static_cast<int64_t>(profile.Counts.size()) ||
            row.getBoolean("observed") != active)
            reject("inconsistent profile record " + profile.Name.str());
        trained |= active;
        expected.erase(found);
    }
    if (auto error = reader->getError())
        reject(llvm::toString(std::move(error)));
    if (!expected.empty())
        reject("incomplete profile");
    if (!trained)
        reject("no observed profile counts");
}
} // namespace ebi::aot
