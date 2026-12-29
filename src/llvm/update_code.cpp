#include "checked_code.hpp"
#include "update_model.hpp"

#include <algorithm>

namespace ebi::aot {
namespace update {
namespace {
// Keep partial-register writes distinct. In particular setcc %al cannot
// manufacture a known %rax, and a 32-bit move cannot forward a 64-bit owner.
struct Register {
    std::string name;
    unsigned bits;
};
struct Part {
    Word word;
    unsigned bits{};
};

Word truncate(Word w, unsigned bits) {
    // A zero-extending load can carry several complete fields through a
    // wider register. Keep the original width as the provenance boundary.
    if (w.kind == Word::Packed)
        return bits >= w.value ? w : Word{};
    if (bits == 64 || (w.kind == Word::Scalar && bits >= w.value))
        return w;
    if (w.kind != Word::Number || bits > 64)
        return {};
    return number(w.value & ((uint64_t(1) << bits) - 1));
}

class Machine {
    Trace path;
    const llvm::MCRegisterInfo& names;
    std::map<std::string, Part> registers;
    std::map<int64_t, Part> slots;
    int64_t sp{};
    static constexpr std::array preserved{"RBX", "RBP", "R12", "R13", "R14", "R15"};
    bool flags{}, zero{}, carry{};
    std::optional<bool> nonnegative, withinLimit;

    Register reg(const llvm::MCOperand& operand) const {
        path.require(operand.isReg() && operand.getReg(), "expected register");
        std::string name(names.getName(operand.getReg()));
        if (name.starts_with("XMM") || name.starts_with("YMM") || name.starts_with("ZMM"))
            return {"V" + name.substr(3), name[0] == 'X' ? 128u : name[0] == 'Y' ? 256u : 512u};
        static constexpr std::array<std::array<const char*, 4>, 16> families{
            {{"RAX", "EAX", "AX", "AL"},
             {"RBX", "EBX", "BX", "BL"},
             {"RCX", "ECX", "CX", "CL"},
             {"RDX", "EDX", "DX", "DL"},
             {"RSI", "ESI", "SI", "SIL"},
             {"RDI", "EDI", "DI", "DIL"},
             {"RBP", "EBP", "BP", "BPL"},
             {"RSP", "ESP", "SP", "SPL"},
             {"R8", "R8D", "R8W", "R8B"},
             {"R9", "R9D", "R9W", "R9B"},
             {"R10", "R10D", "R10W", "R10B"},
             {"R11", "R11D", "R11W", "R11B"},
             {"R12", "R12D", "R12W", "R12B"},
             {"R13", "R13D", "R13W", "R13B"},
             {"R14", "R14D", "R14W", "R14B"},
             {"R15", "R15D", "R15W", "R15B"}}};
        for (auto& family : families)
            for (size_t i = 0; i < family.size(); ++i)
                if (name == family[i])
                    return {family[0], 64u >> i};
        path.require(false, "unsupported register " + name);
        return {};
    }

    Word read(const Register& r) const {
        if (r.name == "RSP" && r.bits == 64 && sp < 0)
            return {Word::Field, uint64_t(-sp)};
        auto value = registers.find(r.name);
        if (value == registers.end() || value->second.bits < r.bits)
            return {};
        return truncate(value->second.word, r.bits);
    }
    void write(const Register& r, Word word) {
        path.require(r.name != "RSP", "untracked stack change");
        registers[r.name] = {truncate(word, r.bits), r.bits == 32 ? 64u : r.bits};
    }
    void spill(int64_t at, Part value) {
        auto bytes = int64_t(value.bits / 8);
        auto alignment =
            value.word.kind == Word::Packed ? path.claim.write.bits(value.word.index) / 8 : bytes;
        path.require(at >= sp && at <= -bytes && at % alignment == 0, "invalid stack spill");
        auto first = slots.lower_bound(at);
        if (first != slots.begin()) {
            auto prev = std::prev(first);
            if (prev->first + int64_t(prev->second.bits / 8) > at)
                first = prev;
        }
        slots.erase(first, slots.lower_bound(at + bytes));
        slots.emplace(at, value);
    }
    Word reload(int64_t at, unsigned bits) const {
        auto it = slots.upper_bound(at);
        path.require(it != slots.begin(), "untracked stack input");
        auto& [start, part] = *--it;
        if (start == at && part.bits == bits)
            return part.word;
        path.require(part.word.kind == Word::Packed && part.bits >= part.word.value &&
                         uint64_t(at - start) + bits / 8 <= part.word.value / 8,
                     "changed field slot or spill width");
        return path.load({Word::Record}, path.claim.offsets.at(part.word.index) + (at - start),
                         bits);
    }
    void adjust(int64_t amount) {
        path.require(amount >= -INT32_MAX && amount <= INT32_MAX && amount % 8 == 0,
                     "invalid frame adjustment");
        sp += amount;
        path.require(sp <= 0 && sp >= -INT32_MAX, "invalid frame extent");
        slots.erase(slots.begin(), slots.lower_bound(sp));
    }
    void compare(Word lhs, Word rhs) {
        flags = true;
        nonnegative.reset();
        withinLimit.reset();
        if (lhs.kind == Word::Length && (rhs == number(INT64_MAX) || rhs.kind == Word::Remaining)) {
            // The span model knows <=, but need not distinguish < from ==.
            const auto& range = path.boundary();
            withinLimit = rhs.kind == Word::Remaining ? !range.wraps : !range.oversized;
            return;
        }
        if (rhs == number(0) && (lhs.kind == Word::Data || lhs.kind == Word::Length)) {
            const auto& range = path.boundary();
            zero = lhs.kind == Word::Data ? range.null : range.empty;
            carry = false;
            if (lhs.kind == Word::Length)
                nonnegative = !range.oversized;
            return;
        }
        if (lhs.nonnull() && rhs == number(0)) {
            zero = carry = false;
            return;
        }
        auto x = path.integer(lhs), y = path.integer(rhs);
        zero = x == y;
        carry = x < y;
    }
    void test(Word lhs, Word rhs) {
        if (lhs == rhs && (lhs.nonnull() || lhs.kind == Word::Length || lhs.kind == Word::Data))
            compare(lhs, number(0));
        else
            compare(number(path.integer(lhs) & path.integer(rhs)), number(0));
    }
    bool condition(int64_t cc) const {
        path.require(flags, "conditional operation with unknown flags");
        if (withinLimit) {
            path.require(cc == 6 || cc == 7, "invalid binary bound condition");
            return cc == 6 ? *withinLimit : !*withinLimit;
        }
        if (nonnegative && (cc == 8 || cc == 9))
            return cc == 9 ? *nonnegative : !*nonnegative;
        switch (cc) {
        case 2:
            return carry;
        case 3:
            return !carry;
        case 4:
            return zero;
        case 5:
            return !zero;
        case 6:
            return zero || carry;
        case 7:
            return !zero && !carry;
        default:
            path.require(false, "unsupported x86 condition");
            return false;
        }
    }
    void call(const std::string& target) {
        path.require(-sp % 16 == 8, "stack misaligned at call");
        std::array<Word, 5> actual{read({"RDI", 64}), read({"RSI", 64}), read({"RDX", 64}),
                                   read({"RCX", 64}), read({"R8", 64})};
        size_t count = target == "ebi_rt_v1_drop" ? 2 : 5;
        std::vector<Word> fields;
        if (target == "ebi_rt_v1_cell_store") {
            count = 4;
            path.require(actual[3].kind == Word::Field, "untracked cell image");
            auto at = -int64_t(actual[3].value);
            auto n = path.claim.offsets.size();
            const auto extent = std::max<uint64_t>(1, path.claim.bytes);
            path.require(at >= sp && at % path.claim.alignment == 0 && at < 0 &&
                             uint64_t(-at) >= extent,
                         "invalid cell image extent");
            for (size_t i = 0; i < n; ++i)
                fields.push_back(
                    reload(at + int64_t(path.claim.offsets[i]), path.claim.write.bits(i)));
        }
        auto result = path.call(target, std::span(actual).first(count), fields);
        std::erase_if(registers, [](const auto& item) { return item.first.starts_with("V"); });
        for (auto* r : {"RAX", "RCX", "RDX", "RDI", "RSI", "R8", "R9", "R10", "R11"})
            registers.erase(r);
        registers["RAX"] = {result, 32};
        flags = false;
    }

    std::optional<uint64_t> step(const machine::Decoded& insn) {
        auto& x = insn.inst;
        auto op = insn.opcode;
        auto regAt = [&](unsigned i) {
            return reg(x.getOperand(i));
        };
        auto val = [&](unsigned i) {
            return read(regAt(i));
        };
        auto imm = [&](unsigned i) {
            auto& operand = x.getOperand(i);
            path.require(operand.isImm(), "expected immediate");
            return operand.getImm();
        };
        auto base = [&](unsigned i) {
            path.require(imm(i + 1) == 1 && !x.getOperand(i + 2).getReg() &&
                             !x.getOperand(i + 4).getReg(),
                         "indexed or segmented address");
            auto r = regAt(i);
            path.require(r.bits == 64, "unexpected address width");
            return r;
        };
        auto vectorMove = [](llvm::StringRef name) {
            if (!name.ends_with("rm") && !name.ends_with("mr"))
                return false;
            auto opcode = name.drop_back(2);
            return opcode == "MOVUPS" || opcode == "VMOVUPS" || opcode == "VMOVUPSY" ||
                   opcode == "VMOVUPSZ" || opcode == "VMOVUPSZ128" || opcode == "VMOVUPSZ256";
        };
        if (op == "MOV64rr" || op == "MOV32rr" || op == "MOV8rr")
            write(regAt(0), val(1));
        else if (op == "MOV8ri" || op == "MOV32ri" || op == "MOV64ri" || op == "MOV64ri32")
            write(regAt(0), number(imm(1)));
        else if (op == "MOVZX32rr8" && path.claim.relation.cell)
            write(regAt(0), val(1));
        else if (op == "MOV64rm" || op == "MOV32rm" || op == "MOV64mr" || op == "MOV32mr" ||
                 (path.claim.relation.cell &&
                  (op == "MOV8mr" || op == "MOV8rm" || op == "MOVZX32rm8" || op == "MOV16mr" ||
                   op == "MOV16rm" || op == "MOVZX32rm16" || vectorMove(op)))) {
            bool load = op.ends_with("rm") || op == "MOVZX32rm8" || op == "MOVZX32rm16";
            unsigned i = load ? 1 : 0;
            auto address = base(i), data = regAt(load ? 0 : 5);
            auto displacement = imm(i + 3);
            unsigned bits = op == "MOVZX32rm8" ? 8 : op == "MOVZX32rm16" ? 16 : data.bits;
            if (address.name == "RSP") {
                if (load)
                    write(data, reload(sp + displacement, bits));
                else
                    spill(sp + displacement, {read(data), data.bits});
            } else if (load) {
                write(data, path.load(read(address), displacement, bits));
            } else {
                path.require(displacement == 0 && data.bits == 64,
                             "unverified memory access");
                path.store(read(address), read(data));
            }
        } else if (op == "VZEROUPPER" && path.claim.write.record()) {
            std::erase_if(registers, [](const auto& item) { return item.second.bits > 128; });
        } else if (op == "PUSH64r") {
            adjust(-8);
            spill(sp, {val(0), 64});
        } else if (op == "POP64r") {
            write(regAt(0), reload(sp, 64));
            adjust(8);
        } else if (op == "SUB64ri8" || op == "SUB64ri32" || op == "ADD64ri8" || op == "ADD64ri32") {
            path.require(regAt(0).name == "RSP" && regAt(1).name == "RSP" && imm(2) > 0,
                         "unexpected arithmetic");
            adjust(op.starts_with("SUB") ? -imm(2) : imm(2));
            flags = false;
        } else if (op == "SHL64ri" && imm(2) == 0 && val(1).kind == Word::Length) {
            write(regAt(0), val(1));
        } else if (op == "NOT64r" || (op == "XOR64ri8" && imm(2) == -1)) {
            path.require(path.range && val(1).kind == Word::Data, "invalid binary range check");
            write(regAt(0), {Word::Remaining});
            if (op != "NOT64r")
                flags = false;
        } else if (op == "XOR32rr") {
            path.require(regAt(1).name == regAt(2).name, "unverified xor");
            write(regAt(0), number(0));
            compare(number(0), number(0));
        } else if (op == "OR8rr" || op == "AND8rr") {
            auto a = path.integer(val(1)), b = path.integer(val(2));
            auto value = number(op == "OR8rr" ? a | b : a & b);
            write(regAt(0), value);
            compare(value, number(0));
        } else if (op == "LEA64r") {
            path.require(path.claim.relation.cell, "unexpected pointer computation");
            if (insn.localReference) {
                path.require(x.getOperand(1).isReg() &&
                                 llvm::StringRef(names.getName(x.getOperand(1).getReg())) ==
                                     "RIP" &&
                                 imm(2) == 1 && !x.getOperand(3).getReg() && imm(4) == 0 &&
                                 !x.getOperand(5).getReg(),
                             "invalid descriptor address");
                write(regAt(0), {Word::Descriptor});
            } else {
                auto at = sp + imm(4);
                path.require(base(1).name == "RSP" && at >= sp && at < 0 &&
                                 at % path.claim.alignment == 0,
                             "invalid field slot address");
                write(regAt(0), {Word::Field, uint64_t(-at)});
            }
        } else if (op == "LEA64_32r") {
            auto r = base(1);
            write(regAt(0), number(path.integer(read({r.name, 32})) + uint64_t(imm(4))));
        } else if (op == "CMP64rr")
            compare(val(0), val(1));
        else if (op == "CMP8i8")
            compare(read({"RAX", 8}), number(uint8_t(imm(0))));
        else if (op == "CMP64ri8" || op == "CMP32ri8" || op == "CMP32ri" || op == "CMP64ri32" ||
                 op == "CMP8ri")
            compare(val(0), truncate(number(imm(1)), regAt(0).bits));
        else if (op == "TEST8rr" || op == "TEST32rr" || op == "TEST64rr")
            test(val(0), val(1));
        else if (op == "TEST8ri")
            test(val(0), number(uint8_t(imm(1))));
        else if (op == "TEST32ri")
            test(val(0), number(uint32_t(imm(1))));
        else if (op == "TEST8i8")
            test(read({"RAX", 8}), number(uint8_t(imm(0))));
        else if (op == "CMOV32rr")
            write(regAt(0), condition(imm(3)) ? val(2) : val(1));
        else if (op == "SETCCr")
            write(regAt(0), number(condition(imm(1))));
        else if (op == "JMP_1" || op == "JMP_4" || op == "JCC_1" || op == "JCC_4") {
            if (op.starts_with("JMP") || condition(imm(1)))
                return insn.next + imm(0);
        } else if (op == "CALL64pcrel32")
            call(insn.target);
        else if (op == "RET64") {
            path.require(sp == 0, "unbalanced frame");
            for (size_t i = 0; i < preserved.size(); ++i)
                path.require(read({preserved[i], 64}) == Word{Word::Saved, i},
                             "clobbered callee-saved register");
            path.finish(read({"RAX", 32}));
            return {};
        } else
            path.require(false, "unsupported instruction " + op.str());
        return insn.next;
    }

public:
    Machine(Trace trace, const llvm::MCRegisterInfo& info) : path(std::move(trace)), names(info) {
        auto args = path.arguments();
        constexpr std::array params{"RDI", "RSI", "RDX", "RCX", "R8", "R9"};
        static_assert(params.size() == std::tuple_size_v<decltype(args)>);
        for (size_t i = 0; i < args.size(); ++i) {
            // The ABI does not specify the high bits of narrow arguments.
            if (args[i].kind == Word::Scalar)
                registers[params[i]] = {args[i], unsigned(args[i].value)};
            else
                write({params[i], 64}, args[i]);
        }
        for (size_t i = 0; i < preserved.size(); ++i)
            write({preserved[i], 64}, {Word::Saved, i});
    }
    void run(const machine::Code& code, std::set<uint64_t>& reached) {
        std::set<uint64_t> seen;
        std::optional<uint64_t> pc(0);
        while (pc) {
            path.where = "ELF +" + std::to_string(*pc);
            path.require(seen.insert(*pc).second && code.contains(*pc),
                         "loop or invalid branch destination");
            reached.insert(*pc);
            pc = step(code.at(*pc));
        }
    }
};
} // namespace
} // namespace update

void auditUpdates(const RuntimeProgram& program, const RuntimeModule& source,
                  const llvm::object::ObjectFile& object, bool probe) {
    machine::inspect(update::claims(program), object,
                     [&](const update::Claim& claim, const llvm::MCRegisterInfo& registers,
                         const machine::Code& code) {
                         std::set<uint64_t> reached;
                         const bool boundary =
                             source.name == claim.module &&
                             (claim.fn.exported || (probe && claim.fn.checkedExport));
                         update::eachExit(claim, boundary, [&](update::Trace trace) {
                             update::Machine(std::move(trace), registers).run(code, reached);
                         });
                         // At -O0 a constant branch can retain the jump to a folded-away
                         // bounds rejection. No executable effects may hide in a dead block.
                         for (auto& [pc, insn] : code)
                             claim.require(reached.contains(pc) || insn.opcode == "JMP_1" ||
                                               insn.opcode == "JMP_4",
                                           "unaccounted ELF instruction at +" + std::to_string(pc));
                     });
}
} // namespace ebi::aot
