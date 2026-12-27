#include "standalone_image.hpp"

#include "binding.hpp"
#include "lower.hpp"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Object/ELF.h>
#include <llvm/Support/MemoryBuffer.h>

#include <algorithm>
#include <bit>
#include <elf.h>
#include <limits>

namespace ebi::aot {
namespace {
using namespace llvm::ELF;
using File = llvm::object::ELF64LEFile;
using Segment = llvm::object::ELF64LE::Phdr;
using Section = llvm::object::ELF64LE::Shdr;
using Rela = llvm::object::ELF64LE::Rela;
using Names = std::vector<std::string>;

void require(bool ok, const std::string& reason) {
    if (!ok)
        throw Error("E_LINK_ARTIFACT: " + reason);
}

template <class T>
T checked(llvm::Expected<T> result) {
    if (!result)
        throw Error("E_LINK_ARTIFACT: " + llvm::toString(result.takeError()));
    return std::move(*result);
}

constexpr auto loader = "ld-linux-x86-64.so.2";
const std::set<std::string> platform{loader,           "libc.so.6",     "libm.so.6",
                                     "libstdc++.so.6", "libgcc_s.so.1", "libpthread.so.0",
                                     "libdl.so.2",     "librt.so.1"};

struct Library {
    std::string soname;
    fs::path file;
};

// Match both the loader spelling and the real file behind a packaged
// SONAME. An arbitrary file with the right basename is insufficient.
Library systemLibrary(const fs::path& path) {
    require(path.is_absolute() && path.native() == path.lexically_normal().native(),
            "invalid system library path");
    for (const auto* dir : {"/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu", "/lib64",
                            "/usr/lib64", "/lib", "/usr/lib"}) {
        for (const auto& name : platform) {
            const auto candidate = fs::path(dir) / name;
            std::error_code ec;
            const auto file = fs::canonical(candidate, ec);
            if (!ec && (path == candidate || path == file) && fs::is_regular_file(file, ec))
                return {name, file};
        }
    }
    throw Error("E_LINK_ARTIFACT: unexpected system library " + path.string());
}

bool covers(uint64_t start, uint64_t extent, uint64_t address, uint64_t length) {
    return address >= start && length <= extent && address - start <= extent - length;
}

using Headers = llvm::ArrayRef<Segment>;

const Segment& segment(Headers headers, unsigned type) {
    const Segment* found{};
    for (const auto& h : headers)
        if (h.p_type == type) {
            require(!found, "duplicate program header " + std::to_string(type));
            found = &h;
        }
    require(found, "missing program header " + std::to_string(type));
    return *found;
}

// Use the file-backed part of the actual load mapping. A section header
// alone cannot establish which bytes the kernel will map at an address.
uint64_t offset(Headers headers, uint64_t address, uint64_t size, unsigned flags = PF_R) {
    for (const auto& h : headers)
        if (h.p_type == PT_LOAD && (h.p_flags & flags) == flags &&
            covers(h.p_vaddr, h.p_filesz, address, size))
            return h.p_offset + (address - h.p_vaddr);
    throw Error("E_LINK_ARTIFACT: invalid ELF load mapping");
}

File parse(llvm::StringRef bytes) {
    auto file = checked(File::create(bytes));
    const auto& h = file.getHeader();
    require(h.checkMagic() && h.getFileClass() == ELFCLASS64 &&
                h.getDataEncoding() == ELFDATA2LSB && h.e_machine == EM_X86_64 &&
                h.e_type == ET_DYN && h.e_ehsize == sizeof(h) && h.e_version == EV_CURRENT &&
                h.e_ident[EI_VERSION] == EV_CURRENT &&
                (h.e_ident[EI_OSABI] == ELFOSABI_NONE || h.e_ident[EI_OSABI] == ELFOSABI_LINUX),
            "expected a Linux x86-64 dynamic ELF image");
    uint64_t end{};
    for (const auto& p : checked(file.program_headers())) {
        (void)checked(file.getSegmentContents(p));
        require(p.p_vaddr <= std::numeric_limits<uint64_t>::max() - p.p_memsz,
                "overflowing ELF segment");
        if (p.p_type != PT_LOAD)
            continue;
        require(p.p_filesz <= p.p_memsz && p.p_vaddr >= end &&
                    std::has_single_bit(uint64_t(p.p_align)) &&
                    p.p_vaddr % p.p_align == p.p_offset % p.p_align &&
                    p.p_vaddr % 4096 == p.p_offset % 4096 &&
                    (p.p_flags & (PF_W | PF_X)) != (PF_W | PF_X),
                "invalid or writable executable load segment");
        end = p.p_vaddr + p.p_memsz;
    }
    return file;
}

struct Imports {
    Names needed;
    std::string soname;
    std::map<uint64_t, uint64_t> tags;
};

// Read PT_DYNAMIC for the executable and for every observed shared object.
// Resolve its string table by virtual address, independently of section names.
Imports imports(const File& file, llvm::StringRef bytes) {
    const auto headers = checked(file.program_headers());
    const auto& dynamic = segment(headers, PT_DYNAMIC);
    require(dynamic.p_filesz && dynamic.p_filesz == dynamic.p_memsz &&
                dynamic.p_filesz % sizeof(llvm::object::ELF64LE::Dyn) == 0 &&
                offset(headers, dynamic.p_vaddr, dynamic.p_filesz) == dynamic.p_offset,
            "invalid dynamic table");
    Imports result;
    auto& tags = result.tags;
    std::vector<uint64_t> needed;
    bool terminated{};
    for (const auto& entry : checked(file.dynamicEntries())) {
        const auto tag = entry.getTag();
        const auto value = entry.getVal();
        if (tag == DT_NULL) {
            terminated = true;
            continue;
        }
        require(!terminated && tag != DT_FILTER && tag != DT_AUXILIARY && tag != DT_AUDIT &&
                    tag != DT_DEPAUDIT && tag != DT_RPATH && tag != DT_RUNPATH &&
                    tag != DT_TEXTREL && !(tag == DT_FLAGS && (value & DF_TEXTREL)),
                "unexpected dynamic loader configuration");
        if (tag == DT_NEEDED)
            needed.push_back(value);
        else
            require(tags.emplace(tag, value).second, "duplicate dynamic tag");
    }
    require(terminated && tags.contains(DT_STRTAB) && tags[DT_STRSZ], "incomplete dynamic table");
    const auto strings =
        bytes.substr(offset(headers, tags[DT_STRTAB], tags[DT_STRSZ]), tags[DT_STRSZ]);
    require(strings.front() == '\0' && strings.back() == '\0', "invalid dynamic string table");
    auto library = [&](uint64_t index) {
        require(index < strings.size(), "invalid dependency name offset");
        auto name = strings.drop_front(index).split('\0').first.str();
        require(platform.contains(name), "unexpected dynamic dependency " + name);
        return name;
    };
    std::set<std::string> seen;
    for (auto index : needed) {
        auto name = library(index);
        require(seen.insert(name).second, "duplicate dependency " + name);
        result.needed.push_back(std::move(name));
    }
    if (tags.contains(DT_SONAME))
        result.soname = library(tags[DT_SONAME]);
    return result;
}

struct Executable {
    std::string interpreter;
    Names needed;
    llvm::json::Object offsets;
    uint64_t entry{};
};

// Follow the relocation ranges selected by the dynamic loader. A section
// named .got inside RELRO does not establish where the loader writes the
// actual function pointers.
void relocations(const File& file, Imports& deps, const Section& dynsym, auto sealed) {
    auto& tags = deps.tags;
    require(!tags.contains(DT_REL) && !tags.contains(DT_RELR) && tags[DT_PLTREL] == DT_RELA &&
                tags[DT_RELAENT] == sizeof(Rela),
            "unexpected dynamic relocation format");
    const auto headers = checked(file.program_headers());
    const auto sections = checked(file.sections());
    const auto symbols = checked(file.symbols(&dynsym));
    for (bool plt : {false, true}) {
        const auto address = tags[plt ? DT_JMPREL : DT_RELA];
        const auto size = tags[plt ? DT_PLTRELSZ : DT_RELASZ];
        auto table = std::ranges::find_if(sections, [&](const auto& sec) {
            return sec.sh_type == SHT_RELA && sec.sh_addr == address && sec.sh_size == size;
        });
        require(size && table != sections.end() &&
                    checked(file.getSection(table->sh_link)) == &dynsym &&
                    offset(headers, address, size) == table->sh_offset,
                "inconsistent dynamic relocation table");
        for (const auto& rel : checked(file.relas(*table))) {
            const auto type = rel.getType(false);
            const auto index = rel.getSymbol(false);
            require(index < symbols.size() && plt == (type == R_X86_64_JUMP_SLOT),
                    "invalid dynamic relocation");
            const auto width =
                type == R_X86_64_COPY ? uint64_t(symbols[index].st_size) : sizeof(uint64_t);
            require(width && std::ranges::any_of(headers,
                                                 [&](const auto& h) {
                                                     return h.p_type == PT_LOAD &&
                                                            (h.p_flags & PF_W) &&
                                                            covers(h.p_vaddr, h.p_memsz,
                                                                   rel.r_offset, width);
                                                 }),
                    "dynamic relocation outside writable storage");
            if (plt || type == R_X86_64_GLOB_DAT)
                require(index && symbols[index].st_shndx == SHN_UNDEF && !rel.r_addend &&
                            sealed(rel.r_offset, width),
                        "unprotected dynamic binding");
        }
    }
}

llvm::json::Object definitions(const RuntimeProgram& program, const File& file, Imports& deps) {
    const auto headers = checked(file.program_headers());
    const auto& relro = segment(headers, PT_GNU_RELRO);
    const auto& dynamic = segment(headers, PT_DYNAMIC);
    // The loader only protects complete pages up to the end of RELRO.
    const uint64_t end = (relro.p_vaddr + relro.p_memsz) & ~uint64_t(4095);
    auto sealed = [&](uint64_t address, uint64_t length) {
        return length && address >= relro.p_vaddr && address <= end && length <= end - address;
    };
    require(sealed(dynamic.p_vaddr, dynamic.p_memsz) && !(relro.p_flags & (PF_X | PF_W)),
            "unprotected dynamic table");
    auto& tags = deps.tags;
    const auto sections = checked(file.sections());
    const Section *symbols{}, *external{};
    bool got{};
    for (const auto& part : sections) {
        if (part.sh_type == SHT_SYMTAB) {
            require(!symbols, "duplicate static symbol table");
            symbols = &part;
        } else if (part.sh_type == SHT_DYNSYM) {
            require(!external, "duplicate dynamic symbol table");
            external = &part;
        }
        auto name = checked(file.getSectionName(part));
        if (name == ".got" || name == ".got.plt") {
            require(sealed(part.sh_addr, part.sh_size) && part.sh_type == SHT_PROGBITS &&
                        offset(headers, part.sh_addr, part.sh_size, PF_R | PF_W) == part.sh_offset,
                    "unprotected global offset table");
            got |= covers(part.sh_addr, part.sh_size, tags[DT_PLTGOT], sizeof(uint64_t));
        }
    }
    require(got && symbols && external && external->sh_addr == tags[DT_SYMTAB] &&
                tags[DT_SYMENT] == sizeof(llvm::object::ELF64LE::Sym) &&
                offset(headers, external->sh_addr, external->sh_size) == external->sh_offset,
            "missing or inconsistent ELF symbol tables");
    const auto* strings = checked(file.getSection(external->sh_link));
    require(strings->sh_addr == tags[DT_STRTAB] && strings->sh_size == tags[DT_STRSZ] &&
                offset(headers, strings->sh_addr, strings->sh_size) == strings->sh_offset,
            "inconsistent dynamic string table");
    const auto dynstr = checked(file.getStringTableForSymtab(*external));
    for (const auto& sym : checked(file.symbols(external))) {
        const auto name = checked(sym.getName(dynstr));
        require(!name.starts_with("ebi_") && name != "main" && name != "_start",
                "dynamic binding of " + name.str());
    }
    relocations(file, deps, *external, sealed);

    std::set<std::string> required{"_start",
                                   "main",
                                   "ebi_boot_main",
                                   "ebi_boot_format",
                                   "ebi_boot_label",
                                   "ebi_rt_abi_version",
                                   "ebi_process_v1_run"};
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            if (fn.exported)
                require(required.insert(symbol(module.name, fn.key)).second,
                        "duplicate public entry");
    require(required.contains(symbol(program.entry, {"main", 0})), "missing public Ebi main/0");
    llvm::json::Object offsets;
    std::set<std::string> globals;
    const auto names = checked(file.getStringTableForSymtab(*symbols));
    for (const auto& sym : checked(file.symbols(symbols))) {
        // LLVM also records the source module name as a local file symbol.
        // A module named main or ebi_example has no binding at that entry.
        if (sym.getBinding() == STB_LOCAL && sym.getType() == STT_FILE && sym.st_shndx == SHN_ABS)
            continue;
        const auto name = checked(sym.getName(names));
        if (!name.starts_with("ebi_") && name != "main" && name != "_start")
            continue;
        require(sym.st_shndx != SHN_UNDEF && sym.st_shndx < sections.size() &&
                    sym.getType() == STT_FUNC && sym.st_size &&
                    (sym.getBinding() == STB_LOCAL || sym.getBinding() == STB_GLOBAL),
                "missing or invalid function " + name.str());
        const auto& code = sections[sym.st_shndx];
        require(code.sh_type == SHT_PROGBITS &&
                    (code.sh_flags & (SHF_ALLOC | SHF_EXECINSTR | SHF_WRITE | SHF_TLS)) ==
                        (SHF_ALLOC | SHF_EXECINSTR) &&
                    covers(code.sh_addr, code.sh_size, sym.st_value, sym.st_size) &&
                    offset(headers, code.sh_addr, code.sh_size, PF_R | PF_X) == code.sh_offset,
                "invalid code mapping for " + name.str());
        // Different objects can retain private copies with the same spelling.
        // Only a unique global definition can satisfy an entry obligation.
        if (sym.getBinding() == STB_LOCAL)
            continue;
        require(globals.insert(name.str()).second, "duplicate entry " + name.str());
        if (required.erase(name.str()))
            offsets[name.str()] = uint64_t(sym.st_value);
        else
            require(name.starts_with("ebi_rt_"), "unexpected entry " + name.str());
        if (name == "_start")
            require(sym.st_value == file.getHeader().e_entry, "wrong ELF entry address");
    }
    if (!required.empty())
        throw Error("E_LINK_ARTIFACT: missing standalone entry " + *required.begin());
    return offsets;
}

Executable inspect(const RuntimeProgram& program, std::string_view image) {
    auto file = parse(image);
    const auto headers = checked(file.program_headers());
    const auto& interp = segment(headers, PT_INTERP);
    auto path = llvm::toStringRef(checked(file.getSegmentContents(interp)));
    require(interp.p_filesz == interp.p_memsz &&
                offset(headers, interp.p_vaddr, interp.p_filesz) == interp.p_offset &&
                path.consume_back(llvm::StringRef("\0", 1)) && !path.contains('\0') &&
                systemLibrary(path.str()).soname == loader,
            "invalid program interpreter");
    const auto& stack = segment(headers, PT_GNU_STACK);
    require(!(stack.p_flags & PF_X), "executable process stack");
    auto deps = imports(file, image);
    auto& tags = deps.tags;
    require((tags[DT_FLAGS_1] & DF_1_PIE) &&
                (tags.contains(DT_BIND_NOW) || (tags[DT_FLAGS] & DF_BIND_NOW) ||
                 (tags[DT_FLAGS_1] & DF_1_NOW)),
            "expected a PIE with eager binding");
    require(deps.soname.empty() &&
                std::ranges::find(deps.needed, std::string("libc.so.6")) != deps.needed.end(),
            "expected a standalone program linked with the system C runtime");
    auto offsets = definitions(program, file, deps);
    return {path.str(), std::move(deps.needed), std::move(offsets), file.getHeader().e_entry};
}

llvm::json::Array names(const Names& list) {
    llvm::json::Array result;
    for (const auto& name : list)
        result.push_back(name);
    return result;
}

llvm::json::Array dependencies(const Executable& exe, llvm::StringRef loaded) {
    std::map<std::string, Names> edges;
    std::map<std::string, llvm::json::Object> reports;
    while (!loaded.empty()) {
        auto [line, rest] = loaded.split('\n');
        require(!line.empty() && !line.contains('\0') && !line.contains('\r'),
                "invalid dependency probe output");
        const auto lib = systemLibrary(line.str());
        require(!edges.contains(lib.soname), "duplicate loaded library " + lib.soname);
        if (lib.soname == loader)
            require(lib.file == systemLibrary(exe.interpreter).file,
                    "unexpected loaded interpreter");
        auto buffer = llvm::MemoryBuffer::getFile(lib.file.string(), false, false, true);
        require(bool(buffer), "cannot read loaded library " + line.str());
        auto bytes = (*buffer)->getBuffer();
        auto metadata = imports(parse(bytes), bytes);
        require(metadata.soname == lib.soname, "incorrect loaded SONAME " + lib.soname);
        auto& report = reports[lib.soname];
        report["path"] = line.str();
        report["real_path"] = lib.file.string();
        report["soname"] = lib.soname;
        report["sha256"] = digest(bytes);
        report["needed"] = names(metadata.needed);
        edges.emplace(lib.soname, std::move(metadata.needed));
        loaded = rest;
    }

    Names pending = exe.needed;
    pending.emplace_back(loader);
    std::set<std::string> reached;
    while (!pending.empty()) {
        auto name = std::move(pending.back());
        pending.pop_back();
        if (!reached.insert(name).second)
            continue;
        auto it = edges.find(name);
        require(it != edges.end(), "missing loaded dependency " + name);
        pending.insert(pending.end(), it->second.begin(), it->second.end());
    }
    require(reached.size() == edges.size(), "unrelated loaded library");
    llvm::json::Array result;
    for (auto& [_, report] : reports)
        result.push_back(std::move(report));
    return result;
}
} // namespace

void inspectExecutable(const RuntimeProgram& program, std::string_view image) {
    inspect(program, image);
}

llvm::json::Object inspectExecutable(const RuntimeProgram& program, std::string_view image,
                                     std::string_view loaded) {
    auto exe = inspect(program, image);
    return llvm::json::Object{{"interpreter", exe.interpreter},
                              {"needed", names(exe.needed)},
                              {"loaded", dependencies(exe, loaded)},
                              {"pie", true},
                              {"eager_binding", true},
                              {"relro", true},
                              {"executable_stack", false},
                              {"elf_entry", exe.entry},
                              {"entry_offsets", std::move(exe.offsets)}};
}
} // namespace ebi::aot
