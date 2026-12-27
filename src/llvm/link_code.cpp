#include "binding.hpp"
#include "lower.hpp"

#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/Endian.h>

#include <bit>

namespace ebi::aot {
std::string unitSection(size_t index) {
    return ".ebi.unit." + std::to_string(index);
}

namespace {
using namespace llvm::object;
void require(bool ok, const std::string& message) {
    if (!ok)
        throw Error("E_LINK_ARTIFACT: " + message);
}
template <class T>
T checked(llvm::Expected<T> value) {
    if (!value)
        throw Error("E_LINK_ARTIFACT: " + llvm::toString(value.takeError()));
    return std::move(*value);
}

struct FunctionBody {
    uint64_t section, start, address;
    llvm::StringRef bytes;
    bool local;
};

using Functions = std::map<std::string, FunctionBody>;
struct Code {
    // A public entry in one object can be private in every other object.
    std::map<std::string, Functions> units;
    Functions runtime;
};

Code functions(const ObjectFile& file, bool split) {
    Code result;
    for (const auto& raw : file.symbols()) {
        ELFSymbolRef item(raw);
        if (item.getELFType() != llvm::ELF::STT_FUNC)
            continue;
        auto name = checked(item.getName());
        if (!name.starts_with("ebi_"))
            continue;
        auto section = checked(item.getSection());
        if (section == file.section_end())
            continue;
        auto flags = ELFSectionRef(*section).getFlags();
        require(ELFSectionRef(*section).getType() == llvm::ELF::SHT_PROGBITS &&
                    (flags & llvm::ELF::SHF_ALLOC) && (flags & llvm::ELF::SHF_EXECINSTR) &&
                    !(flags & (llvm::ELF::SHF_WRITE | llvm::ELF::SHF_TLS)),
                "invalid executable section for " + name.str());
        auto address = checked(item.getAddress());
        auto data = checked(section->getContents());
        uint64_t start = address - section->getAddress(), length = item.getSize();
        require(length && start <= data.size() && length <= data.size() - start,
                "invalid function bounds for " + name.str());
        bool local = item.getBinding() == llvm::ELF::STB_LOCAL;
        require(local || item.getBinding() == llvm::ELF::STB_GLOBAL,
                "unexpected binding for " + name.str());
        FunctionBody body{section->getIndex(), start, address, data.substr(start, length), local};
        auto key = split ? checked(section->getName()).str() : "";
        const bool runtime = name.starts_with("ebi_rt_");
        auto& table = runtime ? result.runtime : result.units[key];
        if (split && !runtime && !table.empty())
            require(table.begin()->second.section == body.section,
                    "ambiguous generated code section " + key);
        require(table.emplace(name.str(), body).second, "duplicate definition of " + name.str());
    }
    return result;
}

// Collect once per object and consume each field exactly once. In particular,
// a second reference to an already checked import cannot hide in padding.
using Relocations = std::map<uint64_t, std::map<uint64_t, RelocationRef>>;
Relocations textRelocations(const ObjectFile& object) {
    Relocations fields;
    for (const auto& section : object.sections()) {
        if (section.relocation_begin() == section.relocation_end())
            continue;
        auto target = checked(section.getRelocatedSection());
        require(target != object.section_end(), "missing relocation target section");
        for (const auto& rel : section.relocations()) {
            auto symbol = rel.getSymbol();
            require(symbol != object.symbol_end(), "missing relocation symbol");
            if (!target->isText()) {
                require(!runtimeSymbol(checked(symbol->getName())),
                        "resource relocation outside executable code");
                continue;
            }
            require(fields[target->getIndex()].emplace(rel.getOffset(), rel).second,
                    "duplicate text relocation");
        }
    }
    return fields;
}

// The checked object uses x86-64 rel32 calls. Reconcile every such reference
// with the linked address, including calls made by private checked functions.
// Internal branches without relocations rely on the text retaining its layout.
uint64_t checkUnit(const ObjectFile& object, const Code& output, const std::string& key) {
    const auto input = functions(object, !key.empty());
    require(input.runtime.empty(), "unexpected resource definition in an input object");
    const Functions empty;
    auto unit = [&](const Code& code) -> const Functions& {
        auto found = code.units.find(key);
        return found == code.units.end() ? empty : found->second;
    };
    const auto& from = unit(input);
    const auto& linked = unit(output);
    require((input.units.empty() || (input.units.size() == 1 && !from.empty())) &&
                from.size() == linked.size(),
            "missing or inconsistent generated code in " + key);
    std::map<uint64_t, uint64_t> bases;
    std::set<std::string> pending;
    for (const auto& symbol : object.symbols()) {
        if (!(checked(symbol.getFlags()) & SymbolRef::SF_Undefined))
            continue;
        auto name = checked(symbol.getName());
        if (runtimeSymbol(name))
            pending.insert(name.str());
    }
    auto relocations = textRelocations(object);
    uint64_t calls{};
    for (const auto& [name, body] : from) {
        auto found = linked.find(name);
        require(found != linked.end(), "missing linked function " + name);
        const auto& target = found->second;
        require(body.bytes.size() == target.bytes.size(), "changed function size for " + name);
        require(body.local == target.local && (key.empty() || body.start == target.start),
                "changed binding or section offset for " + name);
        auto delta = target.address - body.start;
        require(bases.emplace(body.section, delta).first->second == delta,
                "changed relative code layout in " + name);
        std::string applied = target.bytes.str();
        auto& fields = relocations[body.section];
        auto field = fields.lower_bound(body.start);
        uint64_t next{};
        while (field != fields.end() && field->first - body.start < body.bytes.size()) {
            const auto& rel = field->second;
            auto offset = field->first - body.start;
            auto type = rel.getType();
            require(offset >= next && body.bytes.size() - offset >= 4 &&
                        (type == llvm::ELF::R_X86_64_PLT32 || type == llvm::ELF::R_X86_64_PC32),
                    "overlapping or unsupported text relocation in " + name);
            next = offset + 4;
            auto symbol = rel.getSymbol();
            auto callee = checked(symbol->getName());
            if (callee.starts_with("ebi_")) {
                bool resource = runtimeSymbol(callee);
                const auto& definitions = resource ? output.runtime : linked;
                auto entry = definitions.find(callee.str());
                require(entry != definitions.end() && (!resource || !entry->second.local) &&
                            offset && checked(ELFRelocationRef(rel).getAddend()) == -4 &&
                            (body.bytes[offset - 1] == '\xe8' || body.bytes[offset - 1] == '\xe9'),
                        "expected a direct call or tail jump to " + callee.str());
                const auto word = llvm::support::endian::read32le(applied.data() + offset);
                const auto after = target.address + offset + 4;
                require(after + std::bit_cast<int32_t>(word) == entry->second.address,
                        "wrong destination in " + name + " for " + callee.str());
                if (resource) {
                    pending.erase(callee.str());
                    ++calls;
                }
            }
            // Rebuild the original bytes only over the checked relocation
            // fields. Complete image reproduction also covers linked data.
            applied.replace(offset, 4, body.bytes.data() + offset, 4);
            field = fields.erase(field);
        }
        require(applied == body.bytes, "changed instructions in " + name);
    }
    for (const auto& [_, fields] : relocations)
        require(fields.empty(), "unaccounted text relocation");
    if (!pending.empty())
        throw Error("E_LINK_ARTIFACT: missing call to " + *pending.begin());
    return calls;
}
} // namespace

std::vector<LinkedUnit> verifyLinkCode(const std::vector<std::string>& objects,
                                       std::string_view image) {
    auto output = checked(ObjectFile::createObjectFile(llvm::MemoryBufferRef(image, "module.so")));
    auto* elf = llvm::dyn_cast<ELF64LEObjectFile>(output.get());
    require(elf && output->getArch() == llvm::Triple::x86_64 &&
                elf->getELFFile().getHeader().e_type == llvm::ELF::ET_DYN,
            "expected an x86-64 shared image");
    bool split = objects.size() > 1;
    const auto linked = functions(*output, split);
    require(!linked.units.empty(), "missing generated functions");
    std::vector<LinkedUnit> units;
    size_t sections{};
    for (const auto& bytes : objects) {
        auto input =
            checked(ObjectFile::createObjectFile(llvm::MemoryBufferRef(bytes, "module.o")));
        require(llvm::isa<ELF64LEObjectFile>(input.get()) && input->isRelocatableObject() &&
                    input->getArch() == llvm::Triple::x86_64,
                "expected an x86-64 relocatable object");
        auto key = split ? unitSection(units.size()) : std::string();
        bool retained = linked.units.contains(key);
        sections += retained;
        units.push_back({retained ? key : "", checkUnit(*input, linked, key)});
    }
    require(linked.units.size() == sections, "unaccounted linked code section");
    return units;
}

void verifyLinkCode(const RuntimeProgram& program, const fs::path& dir) {
    std::vector<std::string> objects;
    for (const auto& module : program.modules)
        objects.push_back(readFile(dir / (module.name + ".o")));
    verifyLinkCode(objects, readFile(dir / (program.entry + ".so")));
}
} // namespace ebi::aot
