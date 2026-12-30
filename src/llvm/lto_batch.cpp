#include "lto_batch.hpp"

#include "binding.hpp"
#include "if_conversion.hpp"
#include "integer_division.hpp"
#include "lto_engine.hpp"
#include "pgo_engine.hpp"

#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <algorithm>

namespace ebi::aot {
namespace {
using Names = std::set<std::string>;
struct Export {
    std::string module;
    const RuntimeFunction& function;
    const llvm::Function& definition;
};
using Exports = std::map<std::string, Export>;

struct DispatchSymbols {
    std::map<std::string, std::string> selectors, kernels;
};

[[noreturn]] void unsupported(const std::string& reason) {
    throw Error("E_LLVM_OPTION: --lto " + reason);
}

void require(bool valid, const std::string& reason) {
    if (!valid)
        throw Error("E_LLVM_LTO: " + reason);
}

template <class T>
T checked(llvm::Expected<T> value) {
    if (!value)
        throw Error("E_LLVM_LTO: " + llvm::toString(value.takeError()));
    return std::move(*value);
}

Exports collect(const RuntimeProgram& program, const TranslationUnits& units) {
    Exports exports;
    for (const auto& source : program.modules) {
        bool found{};
        for (const auto& fn : source.functions) {
            if (!fn.exported)
                continue;
            auto name = symbol(source.name, fn.key);
            auto* def = units.at(source.name).ir->getFunction(name);
            require(def && def->hasExternalLinkage() && !def->isDeclaration() &&
                        def->hasDefaultVisibility() &&
                        exports.emplace(name, Export{source.name, fn, *def}).second,
                    "missing or ambiguous definition " + name);
            found = true;
        }
        if (!found)
            unsupported("requires ordinary public entries in each module");
    }
    return exports;
}

// Collect symbols from the original LLVM definitions. A submitted JSON
// report can neither introduce a selector nor authorize a machine variant.
DispatchSymbols dispatchSymbols(const TranslationUnits& units) {
    DispatchSymbols result;
    for (const auto& [owner, unit] : units) {
        const auto* ir = unit.ir;
        const auto name = cpuSelectorName(owner);
        auto* query = ir->getFunction(name);
        if (!query)
            continue;
        require(query->hasExternalLinkage() && !query->isDeclaration() &&
                    query->hasDefaultVisibility() && query->arg_empty() &&
                    query->getReturnType()->isIntegerTy(32) && !query->isVarArg(),
                "invalid CPU selector for " + owner);
        result.selectors.emplace(name, owner);
        bool baseline{};
        for (const auto& fn : *ir) {
            auto symbol = fn.getName();
            if (!(symbol.ends_with(".baseline") || symbol.ends_with(".avx2") ||
                  symbol.ends_with(".avx512")))
                continue;
            require(fn.hasInternalLinkage() && !fn.isDeclaration() &&
                        fn.hasFnAttribute(llvm::Attribute::NoInline) &&
                        result.kernels.emplace(symbol.str(), owner).second,
                    "unexpected CPU body " + symbol.str());
            baseline |= symbol.ends_with(".baseline");
        }
        require(baseline, "missing baseline kernel for " + owner);
    }
    return result;
}

bool sameScalar(const llvm::Type* a, const llvm::Type* b) {
    // The types are owned by different LLVM contexts.
    return (a->isIntegerTy() && b->isIntegerTy(a->getIntegerBitWidth())) ||
           (a->isFloatTy() && b->isFloatTy()) || (a->isDoubleTy() && b->isDoubleTy());
}

bool compatible(const Export& target, const llvm::Function& copy) {
    auto scalar = [](const Ty& t) {
        return integerDomain(t) || t->kind == K::Float || equal(t, boolean());
    };
    auto& fn = target.function;
    auto abi = [](const llvm::Function& f) {
        return !f.isVarArg() && f.getCallingConv() == llvm::CallingConv::C &&
               f.getReturnType()->isIntegerTy(32) && !f.arg_empty() &&
               f.getArg(0)->getType() == llvm::PointerType::getUnqual(f.getContext());
    };
    if (!scalar(fn.output) || !std::ranges::all_of(fn.inputs, scalar) || !abi(copy) ||
        !abi(target.definition) || copy.arg_size() != fn.inputs.size() + 1 ||
        copy.arg_size() != target.definition.arg_size())
        return false;
    for (unsigned i = 1; i < copy.arg_size(); ++i)
        if (!sameScalar(copy.getArg(i)->getType(), target.definition.getArg(i)->getType()))
            return false;
    return true;
}

// Walk only bodies reachable in this translation unit. The ordinary lowering
// contains transitive private copies. Traversing one after declaring its
// import would misattribute its own dependencies to this caller.
Names separate(const std::string& name, llvm::Module& module, const Exports& exports) {
    Names imports;
    std::set<llvm::Function*> seen;
    std::vector<llvm::Function*> pending;
    for (auto& fn : module)
        if (!fn.isDeclaration() && fn.hasExternalLinkage()) {
            fn.setDSOLocal(true);
            pending.push_back(&fn);
        }
    while (!pending.empty()) {
        auto* fn = pending.back();
        pending.pop_back();
        if (!seen.insert(fn).second)
            continue;
        for (auto& inst : llvm::instructions(fn)) {
            auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
            if (!call)
                continue;
            // Only the compiler's guarded detector emits hardware queries.
            if (call->isInlineAsm() && fn->getName() == "ebi.cpu.detect" &&
                module.getFunction(cpuSelectorName(name))) {
                const auto& text =
                    llvm::cast<llvm::InlineAsm>(call->getCalledOperand())->getAsmString();
                if (text == "cpuid" || text == "xgetbv")
                    continue;
            }
            auto* callee = call->getCalledFunction();
            if (!callee)
                unsupported("requires direct calls");
            if (callee->isIntrinsic())
                continue;
            const auto symbol = callee->getName().str();
            if (auto it = exports.find(symbol); it != exports.end() && it->second.module != name) {
                if (!callee->hasInternalLinkage() || !compatible(it->second, *callee) ||
                    call->getFunctionType() != callee->getFunctionType() ||
                    call->getCallingConv() != callee->getCallingConv())
                    unsupported("requires a compatible public scalar entry for " + symbol);
                imports.insert(symbol);
            } else {
                if (callee->isDeclaration())
                    unsupported("cannot bind " + symbol);
                pending.push_back(callee);
            }
        }
    }
    for (const auto& symbol : imports) {
        auto* fn = module.getFunction(symbol);
        fn->deleteBody();
        fn->setLinkage(llvm::GlobalValue::ExternalLinkage);
        fn->setDSOLocal(true);
    }
    expandLtoDivisions(module);
    require(!llvm::verifyModule(module), "invalid link input for " + name);
    return imports;
}

// Verify the actual native outputs as a group. A ThinLTO object may keep a
// reference to a peer when a call was not inlined. The link must be closed.
void audit(const std::map<std::string, std::string>& objects, const Exports& exports, bool thin,
           bool training, const DispatchSymbols& dispatch) {
    Names seen, kernels;
    bool version{};
    for (const auto& [module, bytes] : objects) {
        using namespace llvm::object;
        auto image = checked(ObjectFile::createObjectFile(llvm::MemoryBufferRef(bytes, module)));
        require(image->isELF() && image->isRelocatableObject() &&
                    image->getArch() == llvm::Triple::x86_64,
                "expected a relocatable x86-64 ELF for " + module);
        for (auto& symbol : image->symbols()) {
            auto flags = checked(symbol.getFlags());
            if (!(flags & SymbolRef::SF_Global)) {
                if (!dispatch.kernels.empty()) {
                    auto name = checked(symbol.getName()).str();
                    auto it = dispatch.kernels.find(name);
                    if (it != dispatch.kernels.end())
                        require((!thin || it->second == module) &&
                                    checked(symbol.getType()) == SymbolRef::ST_Function &&
                                    kernels.insert(name).second,
                                "invalid CPU body " + name);
                }
                continue;
            }
            auto name = checked(symbol.getName()).str();
            if (auto it = dispatch.selectors.find(name); it != dispatch.selectors.end()) {
                require((!thin || it->second == module) &&
                            !(flags & (SymbolRef::SF_Undefined | SymbolRef::SF_Hidden |
                                       SymbolRef::SF_Weak)) &&
                            checked(symbol.getType()) == SymbolRef::ST_Function &&
                            seen.insert(name).second,
                        "invalid CPU selector " + name);
                continue;
            }
            if (training && name == "__llvm_profile_raw_version") {
                require(!version && (flags & SymbolRef::SF_Hidden) &&
                            !(flags & SymbolRef::SF_Undefined) &&
                            checked(symbol.getType()) == SymbolRef::ST_Data,
                        "invalid instrumentation version");
                version = true;
                continue;
            }
            auto it = exports.find(name);
            require(it != exports.end() && !(flags & SymbolRef::SF_Weak),
                    "unexpected symbol " + name + " in " + module);
            if (flags & SymbolRef::SF_Undefined)
                require(thin && it->second.module != module, "unresolved import " + name);
            else
                require((!thin || it->second.module == module) && !(flags & SymbolRef::SF_Hidden) &&
                            checked(symbol.getType()) == SymbolRef::ST_Function &&
                            seen.insert(name).second,
                        "invalid export " + name);
        }
    }
    require(seen.size() == exports.size() + dispatch.selectors.size(),
            "incomplete native export set");
    require(kernels.size() == dispatch.kernels.size(), "incomplete CPU kernel set");
    require(training == version, "missing instrumentation version");
}
} // namespace

llvm::json::Object emitLto(const RuntimeProgram& program, const TranslationUnits& units,
                           const fs::path& staging, bool thin, unsigned level,
                           const ProfileInput* profile, llvm::json::Array& records) {
    const auto exports = collect(program, units);
    const auto dispatch = dispatchSymbols(units);
    std::map<std::string, std::string> inputs;
    llvm::json::Object hashes;
    llvm::json::Array imports, bitcode, native;
    auto record = [&](llvm::json::Array& paths, const std::string& path, const std::string& bytes) {
        paths.push_back(path);
        hashes[path] = digest(bytes);
        writeFile(staging / path, bytes);
    };
    for (const auto& [name, original] : units) {
        ConditionalInputs copy;
        auto module = original.inputs->clone(*original.ir, copy);
        auto candidates = separate(name, *module, exports);
        if (profile)
            profileModule(*module, name, *profile, records);
        inputs[name] = ltoBitcode(*module, thin, level, copy);
        // Pre-link optimization can fold an entire branch. Record only
        // calls that actually survived into this module's bitcode.
        for (const auto& symbol : candidates) {
            auto* fn = module->getFunction(symbol);
            if (!fn || fn->use_empty())
                continue;
            require(fn->isDeclaration() && fn->hasExternalLinkage(),
                    "private body at import " + symbol);
            imports.push_back(llvm::json::Object{
                {"module", name}, {"from", exports.at(symbol).module}, {"symbol", symbol}});
        }
        record(bitcode, name + ".lto.bc", inputs.at(name));
    }
    if (imports.empty())
        unsupported("requires a cross-module call to an ordinary scalar export");
    auto objects = runLto(inputs, program.entry, thin, level);
    require(thin ? objects.size() == units.size()
                 : objects.size() == 1 && objects.contains(program.entry),
            "unexpected native output count");
    audit(objects, exports, thin, profile && !profile->data, dispatch);
    for (const auto& [name, bytes] : objects) {
        require(units.contains(name), "unknown output module " + name);
        record(native, name + ".lto.obj", bytes);
    }
    llvm::json::Object report{{"mode", thin ? "thin" : "full"}, {"entry", program.entry},
                              {"inputs", std::move(bitcode)},   {"objects", std::move(native)},
                              {"imports", std::move(imports)},  {"sha256", std::move(hashes)}};
    if (!dispatch.selectors.empty()) {
        llvm::json::Array selectors;
        for (const auto& [name, ir] : units) {
            auto query = cpuSelectorName(name);
            if (dispatch.selectors.contains(query))
                selectors.push_back(query);
        }
        report["selectors"] = std::move(selectors);
    }
    return report;
}
} // namespace ebi::aot
