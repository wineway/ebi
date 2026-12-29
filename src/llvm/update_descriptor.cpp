#include "checked_code.hpp"
#include "update_model.hpp"

#include <llvm/Support/Endian.h>

namespace ebi::aot::update {
namespace {
using namespace llvm::object;
struct Reference {
    section_iterator section;
    uint64_t offset;
    llvm::StringRef contents;
};

// Resolve only local, section-relative data. The x86 PC32 addend accounts
// for the four-byte displacement before the instruction pointer advances.
Reference resolve(const Claim& claim, const ObjectFile& object, const RelocationRef& relocation,
                  bool pcRelative) {
    auto symbol = relocation.getSymbol();
    claim.require(symbol != object.symbol_end() &&
                      ELFSymbolRef(*symbol).getELFType() == llvm::ELF::STT_SECTION &&
                      ELFSymbolRef(*symbol).getBinding() == llvm::ELF::STB_LOCAL &&
                      machine::checked(claim, symbol->getValue()) == 0,
                  "nonlocal descriptor reference");
    auto section = machine::checked(claim, symbol->getSection());
    claim.require(section != object.section_end() &&
                      ELFSectionRef(*section).getType() == llvm::ELF::SHT_PROGBITS,
                  "invalid descriptor section");
    auto flags = ELFSectionRef(*section).getFlags();
    claim.require((flags & llvm::ELF::SHF_ALLOC) &&
                      !(flags & (llvm::ELF::SHF_EXECINSTR | llvm::ELF::SHF_TLS)),
                  "invalid descriptor section flags");
    auto bias = pcRelative ? 4 : 0;
    auto addend = machine::checked(claim, ELFRelocationRef(relocation).getAddend());
    auto bytes = machine::checked(claim, section->getContents());
    claim.require(addend >= -bias && addend <= INT64_MAX - bias, "invalid descriptor addend");
    auto start = uint64_t(addend + bias);
    claim.require(start < bytes.size(), "invalid descriptor offset");
    if (!pcRelative) {
        // A string with a relocation can differ from its apparent bytes.
        // The emitter puts these literals in immutable, relocation-free data.
        claim.require(!(flags & llvm::ELF::SHF_WRITE), "mutable descriptor string");
        for (const auto& relocs : object.sections())
            claim.require(relocs.relocation_begin() == relocs.relocation_end() ||
                              machine::checked(claim, relocs.getRelocatedSection()) != section,
                          "relocated descriptor string");
    }
    return {section, start, bytes.drop_front(start)};
}
} // namespace

// A matching symbol or layout elsewhere in the batch is insufficient.
// Follow the actual LEA relocation to the descriptor and both string fields.
void Claim::checkReference(const ObjectFile& object, const RelocationRef& relocation) const {
    using namespace llvm;
    using namespace llvm::object;
    using namespace llvm::support::endian;
    require(relation.cell, "unexpected data reference");
    auto descriptor = resolve(*this, object, relocation, true);
    auto& section = descriptor.section;
    std::string subject = write.record() ? "record" : "scalar";
    static_assert(sizeof(ebi_rt_cell_type) == 32 && offsetof(ebi_rt_cell_type, identity) == 16 &&
                  offsetof(ebi_rt_cell_type, shape) == 24);
    auto* data = descriptor.contents.data();
    require(machine::checked(*this, section->getName()) == ".data.rel.ro" &&
                section->getAlignment() >= Align(8) && descriptor.offset % 8 == 0 &&
                descriptor.contents.size() >= 32 && read32le(data) == EBI_RT_CELL_ABI &&
                read32le(data + 4) == alignment && read64le(data + 8) == bytes,
            "changed ELF " + subject + " descriptor");
    bool identity{}, hasShape{};
    for (auto& relocs : object.sections()) {
        if (relocs.relocation_begin() == relocs.relocation_end() ||
            machine::checked(*this, relocs.getRelocatedSection()) != section)
            continue;
        for (const auto& rel : relocs.relocations()) {
            auto start = rel.getOffset();
            if (start < descriptor.offset) {
                require(descriptor.offset - start >= 8, "overlapping descriptor reference");
                continue;
            }
            if (start - descriptor.offset >= 32)
                continue;
            auto field = start - descriptor.offset;
            require(rel.getType() == ELF::R_X86_64_64 &&
                        ((field == 16 && !identity) || (field == 24 && !hasShape)),
                    "invalid descriptor string reference");
            auto value = resolve(*this, object, rel, false);
            auto expected = (field == 16 ? write.identity : shape) + '\0';
            require(value.contents.starts_with(expected),
                    "changed ELF " + subject + " identity or shape");
            (field == 16 ? identity : hasShape) = true;
        }
    }
    require(identity && hasShape, "missing descriptor string reference");
}
} // namespace ebi::aot::update
