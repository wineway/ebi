#include "binding.hpp"

#ifdef EBI_NATIVE_BINDINGS
#include <llvm/Object/Archive.h>
#include <llvm/Object/ELF.h>
#include <llvm/Support/Endian.h>

#include <bit>
#include <cstring>
#include <dlfcn.h>
#include <link.h>

namespace ebi::aot {
namespace {
using namespace llvm::object;
using File = ELF64LEFile;
using Section = ELF64LE::Shdr;
using Address = uint64_t;

void require(bool ok, const std::string& reason) {
    if (!ok)
        throw Error("E_RUNTIME_BINDING: " + reason);
}

template <class T>
T checked(llvm::Expected<T> result) {
    if (!result)
        throw Error("E_RUNTIME_BINDING: " + llvm::toString(result.takeError()));
    return std::move(*result);
}

File parse(llvm::StringRef bytes, unsigned type) {
    auto file = checked(File::create(bytes));
    const auto& header = file.getHeader();
    require(header.getFileClass() == ELFCLASS64 && header.getDataEncoding() == ELFDATA2LSB &&
                header.e_machine == EM_X86_64 && header.e_type == type,
            "expected a Linux x86-64 ELF");
    return file;
}

const Section& section(const File& file, llvm::StringRef name) {
    for (const auto& part : checked(file.sections()))
        if (checked(file.getSectionName(part)) == name)
            return part;
    throw Error("E_RUNTIME_BINDING: missing " + name.str());
}

bool covers(Address start, Address length, Address address, Address bytes) {
    return length >= bytes && address >= start && address - start <= length - bytes;
}

// External services are confined to the platform C/C++ runtime. Versions
// come from the linked image's symbol requirements, not hard-coded releases.
const std::set<std::string> platform{"libc.so.6",     "libm.so.6",       "libstdc++.so.6",
                                     "libgcc_s.so.1", "libpthread.so.0", "ld-linux-x86-64.so.2"};

struct Slot {
    unsigned type;
    Address addend;
    std::string name, library, version;
};
using Slots = std::map<Address, Slot>;

Slots dynamicSlots(const File& file) {
    const auto& table = section(file, ".dynsym");
    auto symbols = checked(file.symbols(&table));
    auto strings = checked(file.getStringTableForSymtab(table));
    auto indices =
        checked(file.getSectionContentsAsArray<ELF64LE::Versym>(section(file, ".gnu.version")));
    require(indices.size() == symbols.size(), "missing dynamic symbol versions");
    std::map<unsigned, std::pair<std::string, std::string>> versions;
    auto needed = checked(file.getVersionDependencies(section(file, ".gnu.version_r")));
    for (const auto& dep : needed) {
        require(platform.contains(dep.File), "unexpected dependency " + dep.File);
        for (const auto& v : dep.AuxV)
            require(versions.emplace(v.Other, std::pair{dep.File, v.Name}).second,
                    "ambiguous version requirement");
    }

    std::map<uint64_t, Address> tags;
    for (const auto& entry : checked(file.dynamicEntries())) {
        auto key = entry.getTag();
        auto value = entry.getVal();
        if (key == DT_NEEDED) {
            require(value < strings.size() &&
                        platform.contains(strings.drop_front(value).split('\0').first.str()),
                    "unexpected dynamic dependency");
            continue;
        }
        require(key != DT_FILTER && key != DT_AUXILIARY && key != DT_AUDIT && key != DT_DEPAUDIT &&
                    key != DT_TEXTREL && key != DT_RPATH && key != DT_RUNPATH && key != DT_REL &&
                    key != DT_RELR && !(key == DT_FLAGS && (value & DF_TEXTREL)),
                "unexpected dynamic loader configuration");
        if (key != DT_NULL)
            require(tags.emplace(key, value).second, "duplicate dynamic tag");
    }
    require(tags[DT_RELAENT] == sizeof(ELF64LE::Rela) && tags[DT_PLTREL] == DT_RELA &&
                tags[DT_SYMTAB] == table.sh_addr &&
                tags[DT_STRTAB] == section(file, ".dynstr").sh_addr,
            "inconsistent dynamic tables");

    Slots slots;
    auto headers = checked(file.program_headers());
    for (bool plt : {false, true}) {
        const auto& relocs = section(file, plt ? ".rela.plt" : ".rela.dyn");
        require(tags[plt ? DT_JMPREL : DT_RELA] == relocs.sh_addr &&
                    tags[plt ? DT_PLTRELSZ : DT_RELASZ] == relocs.sh_size &&
                    checked(file.getSection(relocs.sh_link)) == &table,
                "inconsistent dynamic relocations");
        for (const auto& rel : checked(file.relas(relocs))) {
            auto type = rel.getType(false);
            auto address = rel.r_offset;
            bool data = false, sealed = false;
            for (const auto& header : headers)
                if (covers(header.p_vaddr, header.p_memsz, address, sizeof(Address))) {
                    data |= header.p_type == PT_LOAD && (header.p_flags & PF_W) &&
                            !(header.p_flags & PF_X);
                    sealed |= header.p_type == PT_GNU_RELRO;
                }
            require(data && ((type != R_X86_64_GLOB_DAT && type != R_X86_64_JUMP_SLOT) || sealed),
                    "invalid dynamic relocation storage");
            Slot slot{type, Address(rel.r_addend)};
            auto index = rel.getSymbol(false);
            if (type == R_X86_64_RELATIVE || type == R_X86_64_DTPMOD64) {
                require(!index, "unexpected named relative relocation");
            } else {
                require((type == R_X86_64_GLOB_DAT || type == R_X86_64_JUMP_SLOT ||
                         type == R_X86_64_64) &&
                            (type == R_X86_64_64 || !slot.addend) && index &&
                            index < symbols.size() && symbols[index].st_shndx == SHN_UNDEF,
                        "unexpected external relocation");
                const auto& sym = symbols[index];
                slot.name = checked(sym.getName(strings)).str();
                require(!slot.name.starts_with("ebi_"), "external Ebi definition " + slot.name);
                auto version = versions.find(indices[index].vs_index);
                if (version != versions.end())
                    std::tie(slot.library, slot.version) = version->second;
                else
                    require(sym.getBinding() == STB_WEAK &&
                                (slot.name == "__gmon_start__" ||
                                 slot.name == "_ITM_registerTMCloneTable" ||
                                 slot.name == "_ITM_deregisterTMCloneTable"),
                            "unversioned external definition " + slot.name);
            }
            require(slots.emplace(address, std::move(slot)).second, "duplicate dynamic relocation");
        }
    }
    return slots;
}

// GNU ld retains a static relocation table for the reviewed archive section.
// Check direct calls, GOT references and PLT stubs against the definitions
// actually selected by the linker, including the anonymous C++ helpers.
void checkTarget(const File& file, const Section& code, const Slots& slots,
                 const ELF64LE::Rela& rel, const ELF64LE::Sym& target, llvm::StringRef name,
                 const uint8_t* field) {
    auto type = rel.getType(false);
    auto disp = std::bit_cast<int32_t>(llvm::support::endian::read32le(field));
    Address dest = Address(rel.r_offset) + 4 + disp;
    if (type == R_X86_64_DTPOFF32) {
        require(uint32_t(disp) == uint32_t(target.st_value + rel.r_addend), "wrong TLS offset");
        return;
    }
    if (type == R_X86_64_PC32 || (type == R_X86_64_PLT32 && target.st_shndx != SHN_UNDEF)) {
        require(target.st_shndx != SHN_UNDEF && dest == target.st_value + rel.r_addend + 4,
                "wrong local destination for " + name.str());
        // glibc supplies a hidden pthread_atfork wrapper from libc_nonshared.a.
        if (type == R_X86_64_PLT32)
            require(covers(code.sh_addr, code.sh_size, dest, 1) ||
                        (name == "pthread_atfork" && target.getBinding() == STB_LOCAL),
                    "call outside the reviewed runtime for " + name.str());
        return;
    }
    if (type == R_X86_64_PLT32) {
        const auto& plt = section(file, ".plt");
        require(covers(plt.sh_addr, plt.sh_size, dest, 6),
                "wrong PLT destination for " + name.str());
        auto* stub = checked(file.getSectionContents(plt)).data() + (dest - plt.sh_addr);
        require(stub[0] == 0xff && stub[1] == 0x25, "unexpected PLT stub");
        dest += 6 + std::bit_cast<int32_t>(llvm::support::endian::read32le(stub + 2));
    }
    auto slot = slots.find(dest);
    require(slot != slots.end(), "missing dynamic relocation for " + name.str());
    if (type == R_X86_64_TLSLD)
        require(slot->second.type == R_X86_64_DTPMOD64, "wrong TLS module reference");
    else if (target.st_shndx == SHN_UNDEF)
        require(slot->second.name == name && (slot->second.type == R_X86_64_JUMP_SLOT ||
                                              slot->second.type == R_X86_64_GLOB_DAT),
                "unexpected external destination for " + name.str());
    else
        require(slot->second.type == R_X86_64_RELATIVE && slot->second.addend == target.st_value,
                "wrong local GOT entry for " + name.str());
}

using Function = std::pair<std::string, std::optional<Address>>;
using Bodies = std::map<Function, std::set<std::pair<Address, std::string>>>;

// Compare every retained function with an archived definition. C++ templates
// can occur in several members and COMDAT selection can keep just one copy.
// Normalize only relocation words, keeping their offsets, kinds and callees.
void checkBodies(const File& file, Bodies& bodies, Address& cursor, const Slots* loaded = nullptr) {
    const auto& symtab = section(file, ".symtab");
    auto symbols = checked(file.symbols(&symtab));
    auto strings = checked(file.getStringTableForSymtab(symtab));
    auto sections = checked(file.sections());
    const auto* runtime = loaded ? &section(file, ".ebi.runtime") : nullptr;
    // The script concatenates ordinary .text sections in archive order before
    // any COMDAT subsections. Preserve the layout of non-relocated branches.
    const auto* text = loaded ? nullptr : &section(file, ".text");
    if (text)
        cursor = llvm::alignTo(cursor, std::max<Address>(1, text->sh_addralign));
    if (runtime)
        require(runtime->sh_type == SHT_PROGBITS &&
                    runtime->sh_flags == (SHF_ALLOC | SHF_EXECINSTR),
                "invalid runtime code section");
    using Fields = std::map<Address, const ELF64LE::Rela*>;
    std::map<unsigned, Fields> fields;
    for (const auto& part : sections) {
        if (part.sh_type != SHT_RELA || part.sh_info >= sections.size())
            continue;
        const auto& code = sections[part.sh_info];
        if (!(code.sh_flags & SHF_EXECINSTR) || (runtime && &code != runtime))
            continue;
        require(checked(file.getSection(part.sh_link)) == &symtab,
                "wrong runtime relocation table");
        for (const auto& rel : checked(file.relas(part))) {
            auto type = rel.getType(false);
            require(type == R_X86_64_PC32 || type == R_X86_64_PLT32 || type == R_X86_64_GOTPCREL ||
                        type == R_X86_64_REX_GOTPCRELX || type == R_X86_64_GOTPCRELX ||
                        type == R_X86_64_TLSLD || type == R_X86_64_DTPOFF32,
                    "unsupported runtime text relocation " + std::to_string(type));
            require(rel.getSymbol(false) < symbols.size() &&
                        fields[part.sh_info].emplace(rel.r_offset, &rel).second,
                    "invalid runtime text relocation");
        }
    }
    std::set<Address> visited;
    std::map<std::string, const ELF64LE::Sym*> exported;
    std::set<std::string> roots{"ebi_rt_v1_cell_store", "ebi_rt_v1_write", "ebi_rt_v1_drop"};
    for (const auto& sym : symbols) {
        if (sym.getType() != STT_FUNC || sym.st_shndx == SHN_UNDEF)
            continue;
        require(sym.st_shndx < sections.size(), "invalid function section");
        const auto& code = sections[sym.st_shndx];
        auto name = checked(sym.getName(strings)).str();
        if (runtime && &code != runtime) {
            require(!name.starts_with("ebi_rt_"),
                    "runtime definition outside the reviewed section");
            continue;
        }
        if (runtime) {
            require(sym.getBinding() == STB_LOCAL ||
                        (sym.getBinding() == STB_GLOBAL && name.starts_with("ebi_rt_")),
                    "nonlocal runtime helper " + name);
            if (sym.getBinding() == STB_GLOBAL) {
                require(exported.emplace(name, &sym).second, "duplicate runtime export " + name);
                roots.erase(name);
            }
        }
        auto bytes = checked(file.getSectionContents(code));
        require(sym.st_size && covers(code.sh_addr, bytes.size(), sym.st_value, sym.st_size),
                "invalid runtime function size for " + name);
        auto first = bytes.data() + (sym.st_value - code.sh_addr);
        std::string normalized(reinterpret_cast<const char*>(first), sym.st_size);
        Function key{name, std::nullopt};
        if (&code == text)
            key.second = cursor + sym.st_value;
        else if (runtime && sym.st_value - code.sh_addr < cursor)
            key.second = sym.st_value - code.sh_addr;
        const auto& refs = fields[sym.st_shndx];
        Address next{};
        for (auto it = refs.lower_bound(sym.st_value);
             it != refs.end() && it->first - sym.st_value < sym.st_size; ++it) {
            auto offset = it->first - sym.st_value;
            require(offset >= next && sym.st_size - offset >= 4, "overlapping runtime relocation");
            next = offset + 4;
            const auto& rel = *it->second;
            const auto& target = symbols[rel.getSymbol(false)];
            auto callee = checked(target.getName(strings)).split('@').first;
            auto type = rel.getType(false);
            if (runtime) {
                checkTarget(file, code, *loaded, rel, target, callee, first + offset);
                visited.insert(it->first);
            }
            normalized.replace(offset, 4, 4, '\0');
            normalized += ":" + std::to_string(offset) + ":" + std::to_string(type);
            if (type == R_X86_64_PLT32 && target.getType() == STT_SECTION) {
                // The linker folds private labels into section+addend. Keep the
                // original target offset, even when the final symbol is unnamed.
                require(target.st_shndx < sections.size() &&
                            &sections[target.st_shndx] == (runtime ? runtime : text),
                        "unknown private call target");
                normalized += "@" + std::to_string((runtime ? 0 : cursor) + rel.r_addend);
            } else if (type == R_X86_64_PLT32 || type == R_X86_64_GOTPCREL ||
                       type == R_X86_64_GOTPCRELX || type == R_X86_64_REX_GOTPCRELX)
                normalized += ":" + callee.str() + ":" + std::to_string(int64_t(rel.r_addend));
        }
        if (runtime) {
            auto expected = bodies.find(key);
            require(expected != bodies.end() &&
                        expected->second.contains({sym.st_size, std::move(normalized)}),
                    "changed runtime function " + name);
            bodies.erase(expected);
        } else
            bodies[key].emplace(sym.st_size, std::move(normalized));
    }
    if (text) {
        cursor += text->sh_size;
        return;
    }
    require(bodies.empty() && roots.empty() && !visited.empty() && fields.size() == 1 &&
                visited.size() == fields.begin()->second.size(),
            "missing runtime function or unmatched relocation");
    const auto& dynamic = section(file, ".dynsym");
    auto names = checked(file.getStringTableForSymtab(dynamic));
    for (const auto& sym : checked(file.symbols(&dynamic))) {
        auto name = checked(sym.getName(names));
        if (!name.starts_with("ebi_rt_"))
            continue;
        auto expected = exported.find(name.str());
        require(expected != exported.end() && sym.getBinding() == STB_GLOBAL &&
                    sym.getType() == STT_FUNC && sym.st_shndx == expected->second->st_shndx &&
                    sym.st_value == expected->second->st_value &&
                    sym.st_size == expected->second->st_size,
                "inconsistent runtime export " + name.str());
        exported.erase(expected);
    }
    require(exported.empty(), "incomplete runtime exports");
}

// Check the actual provider in the new namespace, including the loader and
// transitive imports. A basename alone cannot establish a system library.
bool systemLibrary(const fs::path& path) {
    if (!platform.contains(path.filename().string()))
        return false;
    for (auto* dir : {"/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu", "/lib64", "/usr/lib64",
                      "/lib", "/usr/lib"}) {
        std::error_code ec;
        if (fs::equivalent(path, fs::path(dir) / path.filename(), ec))
            return true;
    }
    return false;
}
} // namespace

void checkRuntimeLoad(std::string_view image, void* handle) {
    auto file = parse(image, ET_DYN);
    link_map* root{};
    Lmid_t id{};
    require(!dlinfo(handle, RTLD_DI_LMID, &id) && id != LM_ID_BASE &&
                !dlinfo(handle, RTLD_DI_LINKMAP, &root) && root && !root->l_prev,
            "runtime must have its own loader namespace");
    std::map<std::string, Address> libraries;
    for (auto* map = root->l_next; map; map = map->l_next) {
        fs::path path = map->l_name;
        require(systemLibrary(path) &&
                    libraries.emplace(path.filename().string(), map->l_addr).second,
                "unexpected system library " + path.string());
    }
    for (const auto& ph : checked(file.program_headers())) {
        if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X))
            continue;
        require(!(ph.p_flags & PF_W) && ph.p_filesz == ph.p_memsz &&
                    covers(0, image.size(), ph.p_offset, ph.p_filesz) &&
                    std::memcmp(reinterpret_cast<const void*>(root->l_addr + ph.p_vaddr),
                                image.data() + ph.p_offset, ph.p_filesz) == 0,
                "loaded executable bytes differ");
    }
    for (const auto& [address, slot] : dynamicSlots(file)) {
        Address expected{};
        if (slot.type == R_X86_64_RELATIVE)
            expected = root->l_addr + slot.addend;
        else if (slot.type == R_X86_64_DTPMOD64)
            require(!dlinfo(handle, RTLD_DI_TLS_MODID, &expected), "unknown TLS module");
        else if (!slot.version.empty()) {
            auto* target = dlvsym(handle, slot.name.c_str(), slot.version.c_str());
            Dl_info provider{};
            auto library = libraries.find(slot.library);
            require(target && library != libraries.end() && dladdr(target, &provider) &&
                        reinterpret_cast<Address>(provider.dli_fbase) == library->second,
                    "wrong provider for " + slot.name + "@" + slot.version);
            expected = reinterpret_cast<Address>(target) + slot.addend;
        }
        // The three optional, unversioned startup hooks must remain absent.
        auto value =
            llvm::support::endian::read64le(reinterpret_cast<void*>(root->l_addr + address));
        require(value == expected, "unexpected loaded relocation for " + slot.name);
    }
}

void checkRuntimeCode(std::string_view archive, std::string_view image) {
    auto library = checked(Archive::create(llvm::MemoryBufferRef(archive, "runtime.a")));
    require(!library->isThin(), "expected a self-contained runtime archive");
    Bodies bodies;
    Address cursor{};
    llvm::Error error = llvm::Error::success();
    for (const auto& member : library->children(error))
        checkBodies(parse(checked(member.getBuffer()), ET_REL), bodies, cursor);
    if (error)
        throw Error("E_RUNTIME_BINDING: " + llvm::toString(std::move(error)));
    auto output = parse(image, ET_DYN);
    auto slots = dynamicSlots(output);
    checkBodies(output, bodies, cursor, &slots);
}
} // namespace ebi::aot
#endif
