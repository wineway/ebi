#include "standalone.hpp"
#include "../runtime/ebi_runtime.h"
#include "binding.hpp"
#include "ebi/contracts.hpp"
#include "integer_domain.hpp"
#include "lower.hpp"
#include "runtime_identity.hpp"
#include "standalone_image.hpp"
#include "startup_object.hpp"

#include <llvm/IR/IRBuilder.h>

#include <algorithm>
#include <limits>

namespace ebi::aot {
namespace {
using llvm::json::Array;
using llvm::json::Object;

const RuntimeFunction& entry(const RuntimeProgram& program) {
    for (const auto& module : program.modules)
        if (module.name == program.entry)
            for (const auto& fn : module.functions)
                if (fn.exported && fn.key == Key{"main", 0} && fn.inputs.empty())
                    return fn;
    throw Error("E_STANDALONE_ENTRY: " + program.entry + " must export main/0");
}

void require(bool ok, const std::string& detail) {
    if (!ok)
        throw Error("E_LINK_ARTIFACT: " + detail);
}

bool oneLine(std::string_view value) {
    return value.find_first_of("\n\r\0", 0, 3) == std::string_view::npos;
}

bool booleanResult(const Ty& result) {
    return (result->kind == K::Union && equal(result, boolean())) ||
           (result->kind == K::Literal && (result->name == "true" || result->name == "false"));
}

// Match the width of the actual native result slot. The extra format bits
// let the launcher print the value without interpreting source type names.
unsigned resultFormat(const Ty& result, int64_t bytes) {
    if (integerDomain(result)) {
        auto storage = integerStorage(result, result->loc);
        require(bytes == storage.width / 8, "invalid standalone integer width");
        return storage.width | (storage.isSigned ? 0x100u : 0u);
    }
    if (result->kind == K::Float) {
        require(bytes == (result->name == "f32" ? 4 : 8), "invalid standalone float width");
        return 0x200u | unsigned(bytes * 8);
    }
    if (booleanResult(result)) {
        require(bytes == 1, "invalid standalone boolean width");
        return 0x300;
    }
    require(result->kind == K::Literal && bytes == 4, "invalid standalone atom result");
    return 0x400;
}

const Object& entryDescriptor(const Object& abi, const std::string& name) {
    auto* entries = abi.getArray("entries");
    require(entries, "missing standalone entry descriptors");
    for (const auto& row : *entries) {
        auto* fn = row.getAsObject();
        if (!fn || fn->getString("symbol") != llvm::StringRef(name))
            continue;
        auto* args = fn->getArray("parameters");
        require(fn->getString("visibility") == "external" && fn->getBoolean("tagged") == false &&
                    args && args->empty() && fn->getObject("payload"),
                "invalid standalone calling convention");
        return *fn;
    }
    throw Error("E_LINK_ARTIFACT: missing entry descriptor for " + name);
}

// Stable order matters both for the jump table and for the linked bytes.
// Status zero is reserved for the literal return value, never an exception.
std::map<int32_t, std::string> labels(const Object& abi) {
    std::map<int32_t, std::string> result;
    for (const auto* key : {"status", "error_atoms"}) {
        auto* table = abi.getObject(key);
        require(table, "missing standalone status table");
        for (const auto& [name, value] : *table) {
            auto code = value.getAsInteger();
            require(code && *code >= INT32_MIN && *code < FirstReason,
                    "invalid standalone exception status");
            if (!*code)
                continue;
            auto text = name.str();
            require(oneLine(text) && result.emplace(int32_t(*code), text).second,
                    "invalid standalone exception label");
        }
    }
    return result;
}
} // namespace

void validateStandaloneEntry(const RuntimeProgram& program) {
    const auto& fn = entry(program);
    auto result = scalarDomain(fn.output);
    if (modeType(fn.output) ||
        !(integerDomain(result) || result->kind == K::Float || booleanResult(result) ||
          (result->kind == K::Literal && oneLine(result->name))))
        fail(fn.loc, "E_STANDALONE_ENTRY: main/0 requires an integer, float, boolean or literal "
                     "atom result, got " +
                         show(fn.output));
}

Object prepareStandaloneEntry(const RuntimeProgram& program, llvm::Module& adapter,
                              const Object& abi) {
    const auto& fn = entry(program);
    const auto name = symbol(program.entry, fn.key);
    const auto& descriptor = entryDescriptor(abi, name);
    const auto& payload = *descriptor.getObject("payload");
    const auto result = scalarDomain(fn.output);
    const auto format = resultFormat(result, payload.getInteger("bytes").value_or(0));
    const bool contextual = needsContext(program);
    require(abi.getBoolean("resource_context") == contextual, "mismatched standalone context");

    auto& context = adapter.getContext();
    llvm::IRBuilder<> b(context);
    auto* word = b.getInt32Ty();
    auto* ptr = b.getPtrTy();
    auto define = [&](const char* symbol, llvm::Type* type, llvm::ArrayRef<llvm::Type*> args) {
        auto* wrapper = llvm::Function::Create(llvm::FunctionType::get(type, args, false),
                                               llvm::GlobalValue::ExternalLinkage, symbol, adapter);
        wrapper->setDSOLocal(true);
        b.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", wrapper));
        return wrapper;
    };
    // Adapt the signature explicitly. In particular, context-free entries
    // must be called through their one-argument type.
    auto* start = define("ebi_boot_main", word, {ptr, ptr});
    auto* target =
        contextual ? start->getFunctionType() : llvm::FunctionType::get(word, {ptr}, false);
    auto source = adapter.getOrInsertFunction(name, target);
    std::vector<llvm::Value*> args{start->getArg(0)};
    if (contextual)
        args.push_back(start->getArg(1));
    b.CreateRet(b.CreateCall(source, args));

    define("ebi_boot_format", word, {});
    b.CreateRet(b.getInt32(format));
    auto* reason = define("ebi_boot_label", ptr, {word});
    auto* unknown = llvm::BasicBlock::Create(context, "unknown", reason);
    auto table = labels(abi);
    if (format == 0x400)
        table.emplace(0, result->name);
    auto* dispatch = b.CreateSwitch(reason->getArg(0), unknown, table.size());
    for (const auto& [number, text] : table) {
        auto* code = llvm::BasicBlock::Create(context, "label", reason);
        dispatch->addCase(b.getInt32(number), code);
        b.SetInsertPoint(code);
        b.CreateRet(b.CreateGlobalString(text));
    }
    b.SetInsertPoint(unknown);
    b.CreateRet(llvm::ConstantPointerNull::get(ptr));

    return Object{{"entry", program.entry + ":main/0"},
                  {"symbol", name},
                  {"result", Object(payload)},
                  {"resource_context", contextual},
                  {"format", format},
                  {"error_atoms", Object(*abi.getObject("error_atoms"))}};
}

Object linkStandalone(const RuntimeProgram& program, const fs::path& staging,
                      std::string_view archive, unsigned level, std::string_view inputs,
                      std::string_view adapter, Object metadata) {
    require(digest(archive) == pinned::runtime, "standalone runtime mismatch");
    const std::string_view startup(reinterpret_cast<const char*>(pinned::startup),
                                   sizeof(pinned::startup));
    TempDir temp;
    auto dir = fs::absolute(temp.path());
    const auto image = dir / "application";
    writeFile(dir / "startup.o", startup);
    const std::string_view scheduler(reinterpret_cast<const char*>(pinned::processes),
                                     sizeof(pinned::processes));
    writeFile(dir / "processes.a", scheduler);
    writeFile(dir / "adapter.o", adapter);
    writeFile(dir / "runtime.a", archive);
    // Only generated files enter the linker. The source, output directory
    // and submitted program are never passed as linker options or inputs.
    const std::vector<std::string> clean{"/usr/bin/env", "-i", "PATH=/usr/bin:/bin", "LC_ALL=C"};
    auto command = clean;
    command.push_back(pinned::compiler);
    if (fs::path(pinned::compiler).filename().string().starts_with("clang"))
        command.push_back("--no-default-config");
    command.insert(command.end(),
                   {"-fuse-ld=bfd", "-pie", "-pthread",
                    "-Wl,-z,defs,-z,now,-z,relro,-z,noexecstack,--build-id=none", "-o",
                    image.string(), (dir / "startup.o").string(), (dir / "adapter.o").string()});
    Array members;
    for (const auto& module : program.modules) {
        auto file = dir / ("unit" + std::to_string(members.size()) + ".o");
        const auto object = readFile(staging / (module.name + ".o"));
        writeFile(file, object);
        command.push_back(file.string());
        members.push_back(Object{{"module", module.name}, {"object_sha256", digest(object)}});
    }
    command.insert(command.end(),
                   {(dir / "processes.a").string(), (dir / "runtime.a").string(), "-ldl"});
    auto link = process(std::move(command));
    require(!link.status && fs::is_regular_file(fs::symlink_status(image)),
            "standalone native link failed\n" + link.output);
    auto bytes = readFile(image);
    inspectExecutable(program, bytes);
    fs::permissions(image, fs::perms::owner_all);
    auto probe = clean;
    probe.insert(probe.end(), {image.string(), "--ebi-dependencies"});
    auto loaded = process(std::move(probe));
    require(!loaded.status, "cannot inspect standalone library dependencies\n" + loaded.output);
    auto report = inspectExecutable(program, bytes, loaded.output);
    require(readFile(image) == bytes, "standalone image changed during dependency inspection");
    auto executable = staging / (program.entry + ".run");
    writeFile(executable, bytes);
    fs::permissions(executable, fs::perms(0755));

    for (auto& [name, item] : metadata)
        report[name] = std::move(item);
    report["schema"] = 3;
    report["module"] = program.entry;
    report["target"] = "x86_64-unknown-linux-gnu";
    report["stage"] = "standalone ELF";
    report["runtime_abi"] = EBI_RT_ABI_V1;
    report["optimization"] = level;
    report["members"] = std::move(members);
    report["input_sha256"] = std::string(inputs);
    report["runtime_sha256"] = pinned::runtime;
    report["startup_sha256"] = digest(startup);
    report["processes_sha256"] = digest(scheduler);
    report["adapter_sha256"] = digest(adapter);
    report["image_sha256"] = digest(bytes);
    report["load"] = "private dependency probe";
    report["future_loads"] = "unbound";
    report["scheduler"] = "cooperative process group";
    report["system_fibers_per_group"] = 1;
    report["process_affinity"] = "lifetime";
    report["work_stealing"] = false;
    report["process_group"] = needsProcesses(program);
#ifdef EBI_WITH_GC
    report["movable_bytes"] = true;
#else
    report["movable_bytes"] = false;
#endif
    report["mailbox"] = needsMailbox(program);
    report["stack"] = needsStack(program);
    return report;
}
} // namespace ebi::aot
