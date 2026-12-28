#include "transfers.hpp"
#include "ebi/contracts.hpp"

#include "checked_code.hpp"
#include <array>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>

namespace ebi::aot {
namespace {
struct Claim {
    std::string module;
    const RuntimeFunction& fn;
    size_t input;
    const std::vector<size_t>& drops;
    std::string name() const { return symbol(module, fn.key); }
    void require(bool condition, std::string_view detail, bool origin = false) const {
        if (!condition)
            fail(fn.loc, std::string(origin ? "E_TRANSFER_ORIGIN" : "E_TRANSFER_COST") + " in " +
                             module + ":" + label(fn.sourceKey) +
                             " (LLVM): " + std::string(detail));
    }
};

std::vector<Claim> claims(const RuntimeProgram& program) {
    std::vector<Claim> result;
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            if (fn.contract && fn.contract->directForward)
                result.push_back(
                    {module.name, fn, *fn.contract->directForward, fn.contract->forwardDrops});
    return result;
}

// Only straight-line checked buffer transfers qualify. This audit is deliberately
// independent of the ordinary owner stack and result construction in the emitter.
void checkIr(const Claim& claim, const llvm::Function& fn) {
    claim.require(fn.arg_size() == claim.fn.inputs.size() + 2 &&
                      claim.input < claim.fn.inputs.size(),
                  "parameter layout changed", true);
    size_t dropped{};
    bool stored{}, returned{};
    for (const auto& block : fn) {
        if (&block != &fn.getEntryBlock()) {
            claim.require(block.size() == 1 && llvm::isa<llvm::UnreachableInst>(block.front()),
                          "unexpected control flow");
            continue;
        }
        for (const auto& inst : block) {
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
                auto* callee = call->getCalledFunction();
                claim.require(callee && callee->getName() == "ebi_rt_v1_drop" &&
                                  call->arg_size() == 2 && !stored && dropped < claim.drops.size(),
                              "unexpected operation in IR");
                size_t input = claim.drops[dropped++];
                claim.require(input < claim.fn.inputs.size() &&
                                  call->getArgOperand(0) == fn.getArg(1) &&
                                  call->getArgOperand(1) == fn.getArg(input + 2),
                              "destructor input changed in IR", true);
            } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                claim.require(!stored && store->isSimple() && dropped == claim.drops.size(),
                              "unexpected result write in IR");
                claim.require(store->getPointerOperand() == fn.getArg(0) &&
                                  store->getValueOperand() == fn.getArg(claim.input + 2),
                              "result input changed in IR", true);
                stored = true;
            } else if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
                auto* value = llvm::dyn_cast_or_null<llvm::ConstantInt>(ret->getReturnValue());
                claim.require(stored && value && value->isZero(), "unexpected return in IR");
                returned = true;
            } else
                claim.require(false, "unsupported instruction in direct transfer IR");
        }
    }
    claim.require(returned, "missing return in IR");
}

// Track the System V argument registers and fixed stack slots by identity.
// Unknown values (including the result of a destructor) can never become
// a verified owner. No jumps, indirect calls or reads of user storage qualify.
class Trace {
    const Claim& claim;
    const llvm::MCRegisterInfo& info;
    static constexpr int Unknown = 0, Result = -1, Context = -2, SuccessCode = -3;
    static constexpr std::array saved{"RBX", "RBP", "R12", "R13", "R14", "R15"};
    static constexpr std::array arguments{"RDX", "RCX", "R8", "R9"};
    std::map<std::string, int> registers{{"RDI", Result}, {"RSI", Context}};
    std::map<int64_t, int> slots;
    int64_t sp{};
    size_t dropped{};
    bool stored{}, returned{};

    void write(const std::string& reg, int origin) {
        claim.require(reg != "RSP", "untracked stack change");
        registers[reg] = origin;
    }

public:
    Trace(const Claim& c, const llvm::MCRegisterInfo& registersInfo)
        : claim(c), info(registersInfo) {
        for (size_t i = 0; i < saved.size(); ++i)
            registers[saved[i]] = -10 - int(i);
        for (size_t i = 0; i < c.fn.inputs.size(); ++i) {
            if (i < arguments.size())
                registers[arguments[i]] = int(i + 1);
            else
                slots[int64_t(8 * (i - arguments.size() + 1))] = int(i + 1);
        }
    }

    void step(const llvm::MCInst& inst, llvm::StringRef op, bool destructor) {
        claim.require(!returned, "trailing instruction");
        auto reg = [&](unsigned i) -> std::string {
            return info.getName(inst.getOperand(i).getReg());
        };
        auto imm = [&](unsigned i) {
            return inst.getOperand(i).getImm();
        };
        claim.require((op == "CALL64pcrel32") == destructor, "unexpected relocation or call");
        if (op == "MOV64rr")
            write(reg(0), registers[reg(1)]);
        else if (op == "MOV64rm" || op == "MOV64mr") {
            bool load = op == "MOV64rm";
            unsigned first = load ? 1 : 0;
            auto base = reg(first);
            auto offset = imm(first + 3);
            claim.require(imm(first + 1) == 1 && !inst.getOperand(first + 2).getReg() &&
                              !inst.getOperand(first + 4).getReg(),
                          "unsupported memory operand");
            if (base == "RSP") {
                auto address = sp + offset;
                claim.require(address % 8 == 0, "unaligned spill");
                if (load) {
                    claim.require(slots.contains(address), "unknown stack input", true);
                    write(reg(0), slots.at(address));
                } else {
                    claim.require(address < 0 && address >= sp - 128, "invalid spill address");
                    slots[address] = registers[reg(5)];
                }
            } else {
                claim.require(!load && !stored && dropped == claim.drops.size(),
                              "unexpected memory operation");
                claim.require(registers[base] == Result && offset == 0 &&
                                  registers[reg(5)] == int(claim.input + 1),
                              "result is not the required input", true);
                stored = true;
            }
        } else if (op == "PUSH64r") {
            sp -= 8;
            slots[sp] = registers[reg(0)];
        } else if (op == "POP64r") {
            claim.require(sp < 0 && slots.contains(sp), "unexpected pop");
            write(reg(0), slots.at(sp));
            sp += 8;
        } else if (op == "SUB64ri8" || op == "SUB64ri32" || op == "ADD64ri8" || op == "ADD64ri32") {
            claim.require(reg(0) == "RSP" && reg(1) == "RSP" && imm(2) > 0 && imm(2) % 8 == 0,
                          "unexpected register arithmetic");
            sp += op.starts_with("SUB") ? -imm(2) : imm(2);
            claim.require(sp <= 0 && sp >= -4096, "unexpected stack size");
        } else if (op == "XOR32rr") {
            claim.require(reg(0) == "EAX" && reg(1) == "EAX" && reg(2) == "EAX", "unknown xor");
            registers["RAX"] = SuccessCode;
        } else if (op == "CALL64pcrel32") {
            claim.require(!stored && dropped < claim.drops.size() && (-sp % 16 == 8),
                          "extra or misaligned call");
            claim.require(registers["RDI"] == Context &&
                              registers["RSI"] == int(1 + claim.drops[dropped++]),
                          "destructor input changed in machine code", true);
            for (const auto* r : {"RAX", "RCX", "RDX", "RDI", "RSI", "R8", "R9", "R10", "R11"})
                registers[r] = Unknown;
            slots.erase(slots.begin(), slots.lower_bound(sp));
        } else if (op == "RET64") {
            claim.require(stored && sp == 0 && registers["RAX"] == SuccessCode,
                          "incomplete transfer or unbalanced stack");
            for (size_t i = 0; i < saved.size(); ++i)
                claim.require(registers[saved[i]] == -10 - int(i), "callee-saved register changed");
            returned = true;
        } else
            claim.require(false, "unverified instruction " + op.str());
    }
    void finish() const { claim.require(returned, "missing return in machine code"); }
};

} // namespace

void auditTransfers(const RuntimeProgram& program, const llvm::Module& ir) {
    for (const auto& claim : claims(program)) {
        auto* fn = ir.getFunction(claim.name());
        claim.require(fn && !fn->isDeclaration(), "missing transfer IR");
        checkIr(claim, *fn);
    }
}

void auditTransfers(const RuntimeProgram& program, const llvm::object::ObjectFile& object) {
    machine::inspect(
        claims(program), object,
        [](const Claim& claim, const llvm::MCRegisterInfo& registers, const machine::Code& code) {
            Trace trace(claim, registers);
            for (const auto& [_, instruction] : code) {
                claim.require(instruction.target.empty() || instruction.target == "ebi_rt_v1_drop",
                              "unverified external operation");
                trace.step(instruction.inst, instruction.opcode, !instruction.target.empty());
            }
            trace.finish();
        });
}

llvm::json::Array transferReport(const RuntimeProgram& program) {
    llvm::json::Array records;
    for (const auto& claim : claims(program)) {
        llvm::json::Array drops;
        for (auto index : claim.drops)
            drops.push_back(index + 1);
        const auto& requirements = claim.fn.requirements;
        llvm::json::Value requirement(nullptr);
        if (requirements.contains("no_alloc"))
            requirement = "no_alloc";
        else if (requirements.contains("zero_alloc"))
            requirement = "zero_alloc";
        llvm::json::Object zero{{"native_allocations", 0},
                                {"payload_bytes_copied", 0},
                                {"resource_table_updates", 0},
                                {"gc_heap_words", 0}};
        auto whole = zero;
        if (!claim.drops.empty())
            for (auto& item : whole)
                item.second = nullptr;
        records.push_back(llvm::json::Object{{"module", claim.module},
                                             {"function", claim.fn.key.first},
                                             {"arity", claim.fn.key.second},
                                             {"symbol", claim.name()},
                                             {"source", claim.fn.loc.str()},
                                             {"input", claim.input + 1},
                                             {"destructor_inputs", std::move(drops)},
                                             {"requirement", std::move(requirement)},
                                             {"evidence", "LLVM IR before/after and x86-64 ELF"},
                                             {"transfer", std::move(zero)},
                                             {"whole_function", std::move(whole)}});
    }
    return records;
}
} // namespace ebi::aot
