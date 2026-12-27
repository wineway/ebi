#include "binding.hpp"
#include "../runtime/ebi_runtime.h"
#include "ebi/driver.hpp"
#include "lower.hpp"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>

#ifdef EBI_NATIVE_BINDINGS
#include "runtime_identity.hpp"

#include <llvm/Object/ELFObjectFile.h>

#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace ebi::aot {
bool requiresUpdateBinding(const RuntimeProgram& program) {
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            if (fn.requirements.contains("in_place") || fn.requirements.contains("no_copy"))
                return true;
    return false;
}

std::string digest(std::string_view bytes) {
    return llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(bytes)), true);
}

#ifdef EBI_NATIVE_BINDINGS
std::string runtimeArchive(const fs::path& input) {
    std::error_code ec;
    if (!fs::is_regular_file(input, ec) || fs::file_size(input, ec) != pinned::size)
        throw Error("E_RUNTIME_BINDING: expected this compiler's production runtime: " +
                    input.string());
    auto bytes = readFile(input);
    if (digest(bytes) != pinned::runtime)
        throw Error("E_RUNTIME_BINDING: runtime archive differs from this build: " +
                    input.string());
    return bytes;
}

namespace {
using namespace llvm::object;
using Names = std::set<std::string>;

void require(bool condition, const std::string& why) {
    if (!condition)
        throw Error("E_LINK_ARTIFACT: " + why);
}

template <class T>
T checked(llvm::Expected<T> result) {
    if (!result)
        throw Error("E_LINK_ARTIFACT: " + llvm::toString(result.takeError()));
    return std::move(*result);
}

Names entries(const RuntimeModule& module) {
    Names result;
    for (const auto& fn : module.functions)
        if (fn.exported)
            result.insert(symbol(module.name, fn.key));
    return result;
}

Names imports(std::string_view bytes) {
    auto object = checked(ObjectFile::createObjectFile(llvm::MemoryBufferRef(bytes, "module.o")));
    Names result;
    for (const auto& item : object->symbols()) {
        if (!(checked(item.getFlags()) & SymbolRef::SF_Undefined))
            continue;
        auto name = checked(item.getName());
        if (runtimeSymbol(name))
            result.insert(name.str());
    }
    return result;
}

// The linked image must define the actual imports used by the machine code.
// A version string in the supplied report cannot attest to a local binding.
std::map<std::string, uint64_t> definitions(const RuntimeProgram& program, const fs::path& staging,
                                            std::string_view image) {
    auto file = checked(ObjectFile::createObjectFile(llvm::MemoryBufferRef(image, "module.so")));
    const auto* elf = llvm::dyn_cast<ELF64LEObjectFile>(file.get());
    require(elf && elf->getELFFile().getHeader().e_machine == EM_X86_64 &&
                elf->getELFFile().getHeader().e_type == ET_DYN,
            "expected Linux x86-64 shared image");
    bool local = false, eager = false;
    for (auto& entry : checked(elf->getELFFile().dynamicEntries())) {
        switch (entry.getTag()) {
        case DT_FLAGS:
            local |= (entry.getVal() & DF_SYMBOLIC) != 0;
            eager |= (entry.getVal() & DF_BIND_NOW) != 0;
            require(!(entry.getVal() & DF_TEXTREL), "text relocations");
            break;
        case DT_FLAGS_1:
            eager |= (entry.getVal() & DF_1_NOW) != 0;
            break;
        case DT_SYMBOLIC:
            local = true;
            break;
        case DT_BIND_NOW:
            eager = true;
            break;
        case DT_TEXTREL:
        case DT_RPATH:
        case DT_RUNPATH:
            throw Error("E_LINK_ARTIFACT: unexpected dynamic link configuration");
        }
    }
    require(local && eager, "missing local or eager symbol binding");
    Names needed;
    for (const auto& module : program.modules) {
        needed.merge(imports(readFile(staging / (module.name + ".o"))));
        needed.merge(entries(module));
    }
    needed.insert("ebi_rt_abi_version");
    std::map<std::string, uint64_t> offsets;
    for (const auto& item : elf->getDynamicSymbolIterators()) {
        auto name = checked(item.getName());
        if (!name.starts_with("ebi_"))
            continue;
        auto section = checked(item.getSection());
        require(item.getBinding() == STB_GLOBAL && item.getELFType() == STT_FUNC &&
                    section != elf->section_end() && section->isText() && item.getSize() != 0,
                "missing local function " + name.str());
        if (!needed.erase(name.str())) {
            require(name.starts_with("ebi_rt_"), "unexpected entry " + name.str());
            continue;
        }
        offsets.emplace(name.str(), checked(item.getAddress()));
    }
    if (!needed.empty())
        throw Error("E_LINK_ARTIFACT: missing definition " + *needed.begin());
    return offsets;
}

// The file submitted for publication may be replaced after inspection.
// Load only the independently rebuilt bytes from an immutable private fd.
struct SealedFile {
    int fd = memfd_create("ebi-checked", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    ~SealedFile() {
        if (fd >= 0)
            close(fd);
    }
    SealedFile() = default;
    SealedFile(const SealedFile&) = delete;
    SealedFile& operator=(const SealedFile&) = delete;

    std::string seal(std::string_view bytes) const {
        if (fd < 0)
            throw Error("E_LINK_LOAD: cannot create a private image");
        while (!bytes.empty()) {
            auto n = write(fd, bytes.data(), bytes.size());
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                throw Error("E_LINK_LOAD: cannot write the private image");
            bytes.remove_prefix(n);
        }
        if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0)
            throw Error("E_LINK_LOAD: cannot seal the private image");
        return "/proc/self/fd/" + std::to_string(fd);
    }
};
void loadImage(const RuntimeProgram& program, const fs::path& staging, bool controlled) {
    const auto image = readFile(staging / (program.entry + ".so"));
    const auto offsets = definitions(program, staging, image);
    SealedFile copy;
    auto path = copy.seal(image);
    auto closeImage = [](void* imageHandle) noexcept {
        dlclose(imageHandle);
    };
    constexpr int mode = RTLD_NOW | RTLD_LOCAL;
    auto raw = controlled ? dlmopen(LM_ID_NEWLM, path.c_str(), mode) : dlopen(path.c_str(), mode);
    std::unique_ptr<void, decltype(closeImage)> handle(raw, closeImage);
    if (!handle)
        throw Error(std::string("E_LINK_LOAD: ") + dlerror());
    struct link_map* loaded = nullptr;
    if (dlinfo(handle.get(), RTLD_DI_LINKMAP, &loaded) || !loaded || loaded->l_name != path)
        throw Error("E_LINK_LOAD: cannot identify the loaded image");
    if (controlled)
        checkRuntimeLoad(image, handle.get());
    for (auto& [name, offset] : offsets) {
        void* actual = dlsym(handle.get(), name.c_str());
        if (!actual || reinterpret_cast<uintptr_t>(actual) != loaded->l_addr + offset)
            throw Error("E_LINK_LOAD: binding mismatch for " + name);
        if (name == "ebi_rt_abi_version" &&
            reinterpret_cast<decltype(&ebi_rt_abi_version)>(actual)() != EBI_RT_ABI_V1)
            throw Error("E_LINK_LOAD: incompatible resource ABI");
    }
}

llvm::json::Object buildImage(const RuntimeProgram& program, const fs::path& staging,
                              std::string_view archive, unsigned optimization, bool controlled) {
    using namespace llvm::json;
    TempDir scratch;
    const auto dir = fs::absolute(scratch.path());
    auto path = dir / "image.so";
    writeFile(dir / "runtime.a", archive);
    // Only generated public entries and the C resource ABI cross this boundary.
    writeFile(dir / "exports", "{ global: ebi_*; local: *; };\n");
    std::vector<std::string> command{pinned::compiler,
                                     "-shared",
                                     "-pthread",
                                     "-Wl,-Bsymbolic,-z,defs,-z,now,-z,relro,-z,noexecstack",
                                     "-Xlinker",
                                     "--version-script",
                                     "-Xlinker",
                                     (dir / "exports").string(),
                                     "-o",
                                     path.string()};
    if (controlled) {
        // The only inputs to the runtime section are members of the private,
        // checked archive. Retain static relocations to audit their final calls.
        for (auto* key : {"LD_AUDIT", "LD_PRELOAD", "LD_LIBRARY_PATH", "LD_BIND_NOT"})
            if (auto* value = std::getenv(key); value && *value)
                throw Error(std::string("E_RUNTIME_BINDING: unsupported loader setting ") + key);
        writeFile(dir / "runtime.ld",
                  "SECTIONS { .ebi.runtime : { *runtime.a:*(.text) *runtime.a:*(.text.*) } } "
                  "INSERT AFTER .text;\n");
        command.insert(command.begin(), {"/usr/bin/env", "-i", "PATH=/usr/bin:/bin", "LC_ALL=C"});
        if (fs::path(pinned::compiler).filename().string().starts_with("clang"))
            command.push_back("--no-default-config");
        command.insert(command.end(), {"-fuse-ld=bfd", "-Wl,--no-relax,--emit-relocs", "-Xlinker",
                                       "-T", "-Xlinker", (dir / "runtime.ld").string()});
    }
    std::vector<std::string> objects;
    Names required, exported;
    for (const auto& module : program.modules) {
        auto object = dir / ("module" + std::to_string(objects.size()) + ".o");
        auto& bytes = objects.emplace_back(readFile(staging / (module.name + ".o")));
        required.merge(imports(bytes));
        exported.merge(entries(module));
        writeFile(object, bytes);
        command.push_back(object.string());
    }
    if (required.empty())
        throw Error("E_LINK_UNSUPPORTED: --link-runtime requires retained native resource calls");
    if (controlled)
        command.push_back("-Wl,--whole-archive");
    command.push_back((dir / "runtime.a").string());
    if (controlled)
        command.push_back("-Wl,--no-whole-archive");
    auto linked = process(std::move(command));
    if (linked.status || !fs::is_regular_file(fs::symlink_status(path)))
        throw Error("E_LINK_ARTIFACT: controlled native link failed\n" + linked.output);
    auto output = readFile(path);
    auto units = verifyLinkCode(objects, output);
    if (controlled)
        checkRuntimeCode(archive, output);
    writeFile(staging / (program.entry + ".so"), output);
    auto list = [](const Names& names) {
        Array values;
        for (const auto& name : names)
            values.push_back(name);
        return values;
    };
    // The complete batch is checked before this report can be published.
    uint64_t total{};
    for (const auto& unit : units)
        total += unit.runtimeCalls;
    Object report{{"schema", objects.size() == 1 ? 1 : 2},
                  {"module", program.entry},
                  {"target", "x86_64-unknown-linux-gnu"},
                  {"stage", "linked ELF"},
                  {"runtime_abi", EBI_RT_ABI_V1},
                  {"optimization", optimization},
                  {"runtime_sha256", pinned::runtime},
                  {"image_sha256", digest(output)},
                  {"entries", list(exported)},
                  {"runtime_imports", list(required)},
                  {"runtime_call_sites", total},
                  {"binding", "local"},
                  {"load", "sealed image checked before publication"},
                  {"cost", nullptr},
                  {"future_loads", "unbound"}};
    if (objects.size() == 1)
        report["object_sha256"] = digest(objects.front());
    else {
        Array members;
        for (size_t i = 0; i < objects.size(); ++i) {
            const auto& module = program.modules[i];
            members.push_back(Object{
                {"module", module.name},
                {"object_sha256", digest(objects[i])},
                {"section", units[i].section.empty() ? Value(nullptr) : Value(units[i].section)},
                {"entries", list(entries(module))},
                {"runtime_imports", list(imports(objects[i]))},
                {"runtime_call_sites", units[i].runtimeCalls}});
        }
        report["members"] = std::move(members);
    }
    return report;
}
} // namespace

void verifyImage(const RuntimeProgram& program, const fs::path& staging) {
    loadImage(program, staging, requiresUpdateBinding(program));
}

llvm::json::Object linkImage(const RuntimeProgram& program, const fs::path& staging,
                             std::string_view archive, unsigned optimization) {
    bool controlled = requiresUpdateBinding(program);
    if (controlled && !pinned::reviewedUpdates)
        throw Error(std::string("E_RUNTIME_BINDING: ") + pinned::reviewFailure);
    if (controlled && digest(archive) != pinned::runtime)
        throw Error("E_RUNTIME_BINDING: mismatched reviewed archive");
    auto report = buildImage(program, staging, archive, optimization, controlled);
    if (controlled)
        report["runtime_binding"] = "reviewed-v1";
    return report;
}

#ifdef EBI_BUILD_AOT_PROBE
void probeRuntimeBinding(const RuntimeProgram& program, const fs::path& staging,
                         const fs::path& diagnostic, std::string_view archive, bool staticOnly) {
    if (staticOnly)
        return checkRuntimeCode(archive, readFile(diagnostic));
    buildImage(program, staging, archive, 0, true);
    loadImage(program, staging, true);
    writeFile(diagnostic, readFile(staging / (program.entry + ".so")));
}
#endif
#else
namespace {
[[noreturn]] void unavailable() {
    throw Error("E_LINK_UNSUPPORTED: --link-runtime requires a native Linux x86-64 build "
                "with EBI_ENABLE_RUNTIME=ON and EBI_SANITIZE=OFF");
}
} // namespace
std::string runtimeArchive(const fs::path&) {
    unavailable();
}
llvm::json::Object linkImage(const RuntimeProgram&, const fs::path&, std::string_view, unsigned) {
    unavailable();
}
void verifyImage(const RuntimeProgram&, const fs::path&) {
    unavailable();
}
#ifdef EBI_BUILD_AOT_PROBE
void probeRuntimeBinding(const RuntimeProgram&, const fs::path&, const fs::path&, std::string_view,
                         bool) {
    unavailable();
}
#endif
#endif
} // namespace ebi::aot
