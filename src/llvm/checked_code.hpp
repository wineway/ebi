#pragma once

#include <llvm/MC/MCAsmInfo.h>
#include <llvm/MC/MCContext.h>
#include <llvm/MC/MCDisassembler/MCDisassembler.h>
#include <llvm/MC/MCInst.h>
#include <llvm/MC/MCInstrInfo.h>
#include <llvm/MC/MCRegisterInfo.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/TargetSelect.h>

#include <map>
#include <set>
#include <vector>

namespace ebi::aot::machine {
// The transfer and update audits use the same function boundaries, decoded
// instructions and call relocations. Each checks its own allowed operations.
struct Decoded {
    llvm::MCInst inst;
    llvm::StringRef opcode;
    uint64_t next;
    std::string target;
    bool localReference{};
};
using Code = std::map<uint64_t, Decoded>;

template <class T, class Claim>
T checked(const Claim& claim, llvm::Expected<T> value) {
    if (!value)
        claim.require(false, llvm::toString(value.takeError()));
    return std::move(*value);
}

using Object = llvm::object::ObjectFile;
using Symbol = llvm::object::ELFSymbolRef;

template <class Claim, class Visit>
void checkCode(const Claim& claim, const Object& object, Symbol symbol,
               const llvm::MCDisassembler& disasm, const llvm::MCRegisterInfo& registers,
               const llvm::MCInstrInfo& instructions, Visit& visit) {
    auto section = checked(claim, symbol.getSection());
    claim.require(section != object.section_end() && section->isText() &&
                      symbol.getELFType() == llvm::ELF::STT_FUNC,
                  "invalid function symbol");
    const auto data = checked(claim, section->getContents());
    const auto start = checked(claim, symbol.getAddress()) - section->getAddress();
    const auto length = symbol.getSize();
    claim.require(start <= data.size() && length <= data.size() - start, "invalid symbol range");
    llvm::ArrayRef<uint8_t> code(reinterpret_cast<const uint8_t*>(data.data()) + start, length);

    // Check relocation type, target, addend and the corresponding decoded
    // instruction. A symbol name without an exact call site is insufficient.
    std::map<uint64_t, std::string> calls;
    std::set<uint64_t> references;
    for (const auto& relocations : object.sections()) {
        if (relocations.relocation_begin() == relocations.relocation_end() ||
            checked(claim, relocations.getRelocatedSection()) != section)
            continue;
        for (const auto& relocation : relocations.relocations()) {
            auto offset = relocation.getOffset();
            if (offset < start || offset - start >= length)
                continue;
            if constexpr (requires { claim.checkReference(object, relocation); }) {
                if (relocation.getType() == llvm::ELF::R_X86_64_PC32) {
                    claim.checkReference(object, relocation);
                    claim.require(references.insert(offset - start).second,
                                  "duplicate data reference");
                    continue;
                }
            }
            auto destination = relocation.getSymbol();
            claim.require(
                relocation.getType() == llvm::ELF::R_X86_64_PLT32 &&
                    checked(claim, llvm::object::ELFRelocationRef(relocation).getAddend()) == -4 &&
                    destination != object.symbol_end() &&
                    checked(claim, destination->getSection()) == object.section_end() &&
                    calls.emplace(offset - start, checked(claim, destination->getName()).str())
                        .second,
                "unverified external operation");
        }
    }

    Code codeMap;
    for (uint64_t at = 0; at < length;) {
        llvm::MCInst inst;
        uint64_t size{};
        auto status = disasm.getInstruction(inst, size, code.drop_front(at), at, llvm::nulls());
        claim.require(status == llvm::MCDisassembler::Success && size && size <= length - at,
                      "invalid instruction");
        auto opcode = instructions.getName(inst.getOpcode());
        std::string target;
        if (opcode == "CALL64pcrel32") {
            auto relocation = calls.find(at + 1);
            claim.require(size == 5 && relocation != calls.end(), "unverified call");
            target = std::move(relocation->second);
            calls.erase(relocation);
        }
        bool reference = opcode == "LEA64r" && size == 7 && references.erase(at + 3);
        codeMap.emplace(at,
                        Decoded{std::move(inst), opcode, at + size, std::move(target), reference});
        at += size;
    }
    claim.require(calls.empty() && references.empty(), "unaccounted relocation");
    visit(claim, registers, codeMap);
}
template <class Claim, class Visit>
void inspect(const std::vector<Claim>& required, const Object& object, Visit visit) {
    if (required.empty())
        return;
    static const bool ready = !llvm::InitializeNativeTargetDisassembler();
    const auto triple = object.makeTriple();
    std::string reason;
    const auto* target = llvm::TargetRegistry::lookupTarget(triple, reason);
    required.front().require(ready && target, "missing x86-64 disassembler");
    std::unique_ptr<llvm::MCRegisterInfo> registers(target->createMCRegInfo(triple.str()));
    std::unique_ptr<llvm::MCInstrInfo> instructions(target->createMCInstrInfo());
    std::unique_ptr<llvm::MCSubtargetInfo> cpu(
        target->createMCSubtargetInfo(triple.str(), "x86-64", ""));
    required.front().require(registers && instructions && cpu, "missing target information");
    std::unique_ptr<llvm::MCAsmInfo> assembly(
        target->createMCAsmInfo(*registers, triple.str(), {}));
    llvm::MCContext context(triple, assembly.get(), registers.get(), cpu.get());
    std::unique_ptr<llvm::MCDisassembler> disasm(target->createMCDisassembler(*cpu, context));
    required.front().require(bool(disasm), "x86-64 disassembly unavailable");
    std::map<std::string, Symbol> functions;
    for (const auto& sym : object.symbols()) {
        Symbol elf(sym);
        if (elf.getELFType() == llvm::ELF::STT_FUNC)
            required.front().require(
                functions.emplace(checked(required.front(), sym.getName()).str(), elf).second,
                "duplicate function");
    }
    for (const auto& claim : required) {
        auto found = functions.find(claim.name());
        claim.require(found != functions.end(), "missing function symbol");
        checkCode(claim, object, found->second, *disasm, *registers, *instructions, visit);
    }
}

} // namespace ebi::aot::machine
