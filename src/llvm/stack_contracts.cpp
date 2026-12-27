#include "stack_contracts.hpp"

#include "ebi/contracts.hpp"
#include "frame_audit.hpp"

#include <llvm/IR/Constants.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/MC/MCAsmInfo.h>
#include <llvm/MC/MCContext.h>
#include <llvm/MC/MCDisassembler/MCDisassembler.h>
#include <llvm/MC/MCInst.h>
#include <llvm/MC/MCInstrAnalysis.h>
#include <llvm/MC/MCInstrInfo.h>
#include <llvm/MC/MCRegisterInfo.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace ebi::aot {
namespace {
using Names = std::set<std::string>;
using Object = llvm::object::ObjectFile;

struct Claim {
    std::string owner;
    const RuntimeFunction& fn;
    Names permitted;
    std::string name() const { return symbol(owner, fn.key); }
    const Loc& location() const {
        auto& places = fn.requirements.at("zero_alloc");
        return places.empty() ? fn.loc : places.front();
    }
    void require(bool ok, const std::string& why) const {
        if (!ok)
            fail(location(),
                 "E_TARGET_CAPABILITY: llvm/linux-x86_64 cannot verify zero_alloc for " + owner +
                     ":" + label(fn.sourceKey) + " (" + why + ")");
    }
    template <typename T>
    T get(llvm::Expected<T> result) const {
        if (!result)
            require(false, llvm::toString(result.takeError()));
        return std::move(*result);
    }
};

// Scope this extension to real stack constructors and their direct callers.
// In particular, a declaration elsewhere in the module cannot qualify a new
// entry. Existing ownership-only contracts remain the transfer audit's job.
bool requested(const RuntimeFunction& fn) {
    return fn.requirements.contains("zero_alloc") && !(fn.contract && fn.contract->directForward);
}

bool intrinsic(const RuntimeExpr& e) {
    if (e.module == "ebi_mem")
        return e.stack && e.text == "buffer";
    if (e.module == "ebi_array")
        return e.stack ? e.text == "fill" || e.text == "from_tuple"
                       : e.text == "get" || e.text == "at" || e.text == "length";
    if (e.module == "ebi_num")
        return e.text == "checked";
    static const Names scalar{"is_integer", "is_number", "is_float",  "is_boolean", "is_atom",
                              "tuple_size", "element",   "byte_size", "min"};
    return (e.module.empty() || e.module == "erlang") && scalar.contains(e.text);
}

Names closure(const RuntimeProgram& program, const RuntimeFunction& root) {
    std::map<std::string, const RuntimeFunction*> index;
    std::string entry;
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions) {
            auto key = symbol(module.name, fn.key);
            index.emplace(key, &fn);
            if (&fn == &root)
                entry = key;
        }
    Names seen;
    bool stack = false;
    std::vector<std::string> queue{entry};
    std::vector<const RuntimeExpr*> terms;
    auto collect = [&](const RuntimeNodes& nodes) {
        for (const auto& e : nodes)
            terms.push_back(e.get());
    };
    auto clauses = [&](const RuntimeClauses& alternatives) {
        for (const auto& branch : alternatives) {
            collect(branch.patterns);
            for (const auto& guard : branch.guards)
                collect(guard);
            collect(branch.body);
        }
    };
    while (!queue.empty()) {
        auto key = queue.back();
        queue.pop_back();
        if (!seen.insert(key).second)
            continue;
        if (!index.contains(key))
            return {};
        clauses(index.at(key)->clauses);
        while (!terms.empty()) {
            const auto& e = *terms.back();
            terms.pop_back();
            collect(e.args);
            clauses(e.clauses);
            switch (e.op) {
            case Op::Call:
                if (e.target && !e.target->external)
                    queue.push_back(symbol(e.target->module, e.target->key));
                else if (e.target || !intrinsic(e))
                    return {};
                break;
            case Op::Try:
                // A terminal try/after has an empty Catch marker. Both the body
                // and all cleanup expressions are on the same work list.
                if (e.args.size() != 3 || !e.clauses.empty() || e.args[1]->op != Op::Catch)
                    return {};
                break;
            case Op::Catch:
                if (!e.args.empty() || !e.clauses.empty())
                    return {};
                break;
            case Op::BinaryOp:
                if (e.text == "!" || e.text == "++" || e.text == "--")
                    return {};
                break;
            case Op::Int:
            case Op::Float:
            case Op::Atom:
            case Op::Var:
            case Op::Tuple:
            case Op::Unary:
            case Op::Match:
            case Op::Block:
            case Op::If:
            case Op::Case:
                break;
            default:
                return {};
            }
            stack |= e.stack.has_value();
        }
    }
    return stack ? seen : Names{};
}

std::vector<Claim> claims(const RuntimeProgram& program) {
    std::vector<Claim> result;
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            if (requested(fn)) {
                auto& c = result.emplace_back(module.name, fn, closure(program, fn));
                c.require(!c.permitted.empty(), "unverified stack path");
            }
    return result;
}

// These versioned helpers operate only on process metadata and raw stack
// bytes. A process stack can grow in native memory, outside the GC heap.
std::string_view helper(llvm::StringRef name) {
    if (!name.consume_front("ebi_rt_v1_"))
        return {};
    if (name == "process_enter" || name == "process_leave" || name == "sync_leave")
        return "p";
    if (name == "sync_enter")
        return "pll";
    if (name == "stack_push")
        return "ppllp";
    if (name == "stack_pop")
        return "pp";
    return {};
}

bool approved(const llvm::CallInst& call, const llvm::Function& fn) {
    auto signature = helper(fn.getName());
    if (signature.empty() || !fn.hasExternalLinkage() || fn.isVarArg() ||
        fn.getCallingConv() != llvm::CallingConv::C || !call.getType()->isIntegerTy(32) ||
        call.arg_size() != signature.size())
        return false;
    for (unsigned i = 0; i < signature.size(); ++i) {
        auto* arg = call.getArgOperand(i);
        if (signature[i] == 'p'
                ? !arg->getType()->isPointerTy() || arg->getType()->getPointerAddressSpace() != 0
                : (!arg->getType()->isIntegerTy(64) || !llvm::isa<llvm::ConstantInt>(arg)))
            return false;
    }
    return true;
}

bool variant(llvm::StringRef name, const std::string& root) {
    return name.split('.').first == root;
}

void verifyIR(const Claim& c, const llvm::Module& module) {
    auto root = c.name();
    std::vector<const llvm::Function*> queue;
    for (const auto& fn : module)
        if (variant(fn.getName(), root))
            queue.push_back(&fn);
    c.require(module.getFunction(root), "missing required IR entry");
    std::set<const llvm::Function*> seen;
    while (!queue.empty()) {
        auto* fn = queue.back();
        queue.pop_back();
        if (!seen.insert(fn).second)
            continue;
        auto name = fn->getName().str();
        c.require(c.permitted.contains(fn->getName().split('.').first.str()) &&
                      !fn->isDeclarationForLinker() && !fn->hasGC() && !fn->hasPersonalityFn(),
                  "unverified IR body " + name);
        for (const auto& inst : llvm::instructions(fn)) {
            if (auto* alloc = llvm::dyn_cast<llvm::AllocaInst>(&inst))
                c.require(alloc->isStaticAlloca(), name + " has dynamic stack memory");
            if (!llvm::isa<llvm::CallBase>(inst))
                continue;
            auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
            auto* to = call ? call->getCalledFunction() : nullptr;
            c.require(to && !call->hasOperandBundles() &&
                          call->getCallingConv() == to->getCallingConv(),
                      name + " has an indirect or unknown operation");
            if (inlineStackOperation(*to))
                continue;
            if (to->isDeclaration())
                c.require(approved(*call, *to), name + " calls " + to->getName().str());
            else {
                c.require(to->isDSOLocal() && !to->isInterposable(),
                          name + " has a replaceable target");
                queue.push_back(to);
            }
        }
    }
}

// Direct calls between local functions need no relocation on x86-64. Inspect
// the actual machine edges, including tail jumps, and match each imported
// call to one approved relocation. Ignore unrelated functions in this ELF.
using Address = std::pair<uint64_t, uint64_t>;
using Symbol = llvm::object::ELFSymbolRef;

struct References {
    std::set<uint64_t> imports, constants;
};

References references(const Claim& c, const Object& object, const Symbol& fn, uint64_t start) {
    References refs;
    auto section = c.get(fn.getSection());
    for (const auto& rels : object.sections()) {
        if (rels.relocation_begin() == rels.relocation_end() ||
            c.get(rels.getRelocatedSection()) != section)
            continue;
        for (const auto& rel : rels.relocations()) {
            auto offset = rel.getOffset();
            if (offset < start || offset - start >= fn.getSize())
                continue;
            auto to = rel.getSymbol();
            c.require(to != object.symbol_end() &&
                          c.get(llvm::object::ELFRelocationRef(rel).getAddend()) == -4,
                      "invalid machine relocation in " + c.get(fn.getName()).str());
            auto target = c.get(to->getSection());
            if (target == object.section_end()) {
                c.require(rel.getType() == llvm::ELF::R_X86_64_PLT32 &&
                              !helper(c.get(to->getName())).empty() &&
                              refs.imports.insert(offset - start).second,
                          "unverified machine import " + c.get(to->getName()).str());
            } else {
                // LLVM can combine scalar stores into a load from its local
                // constant pool. This relocation must later match a load, and
                // can never authorize an external reference, call or jump.
                using namespace llvm::ELF;
                const llvm::object::ELFSectionRef data(*target);
                auto flags = data.getFlags();
                c.require(rel.getType() == R_X86_64_PC32 && Symbol(*to).getBinding() == STB_LOCAL &&
                              data.getType() == SHT_PROGBITS && (flags & SHF_ALLOC) &&
                              !(flags & (SHF_WRITE | SHF_EXECINSTR | SHF_TLS)) &&
                              c.get(data.getName()).starts_with(".rodata.cst") &&
                              c.get(to->getAddress()) - data.getAddress() < data.getSize() &&
                              refs.constants.insert(offset - start).second,
                          "unverified machine reference " + c.get(to->getName()).str());
            }
        }
    }
    return refs;
}

struct Code {
    const Object& object;
    const llvm::MCDisassembler& decoder;
    const llvm::MCInstrAnalysis& analysis;
    const llvm::MCInstrInfo& instructions;
    const llvm::MCRegisterInfo& registers;
    std::map<Address, Symbol> functions;

    void verify(const Claim& c) const {
        auto root = c.name();
        std::vector<Address> queue;
        bool found = false;
        for (const auto& [pc, fn] : functions) {
            auto key = c.get(fn.getName());
            found |= key == root;
            if (variant(key, root))
                queue.push_back(pc);
        }
        c.require(found, "missing required ELF entry");
        std::set<Address> seen;
        while (!queue.empty()) {
            auto pc = queue.back();
            queue.pop_back();
            if (!seen.insert(pc).second)
                continue;
            c.require(functions.contains(pc), "machine call has no verified entry");
            auto fn = functions.at(pc);
            auto name = c.get(fn.getName());
            c.require(c.permitted.contains(name.split('.').first.str()),
                      "unexpected machine target " + name.str());
            auto section = c.get(fn.getSection());
            auto bytes = c.get(section->getContents());
            auto start = pc.second;
            auto length = fn.getSize();
            c.require(length && start < bytes.size() && length <= bytes.size() - start,
                      "invalid machine range for " + name.str());
            auto* data = reinterpret_cast<const uint8_t*>(bytes.data()) + start;
            llvm::ArrayRef<uint8_t> code(data, length);
            auto refs = references(c, object, fn, start);
            std::set<uint64_t> boundaries, branches;
            bool end = false;
            for (uint64_t at = 0; at < length;) {
                boundaries.insert(start + at);
                llvm::MCInst inst;
                uint64_t n{};
                auto result =
                    decoder.getInstruction(inst, n, code.drop_front(at), start + at, llvm::nulls());
                c.require(result == llvm::MCDisassembler::Success && n && n <= length - at,
                          "cannot verify machine instruction in " + name.str());
                auto op = instructions.getName(inst.getOpcode());
                end = analysis.isReturn(inst) || analysis.isUnconditionalBranch(inst);
                if (analysis.isCall(inst) || analysis.isBranch(inst)) {
                    uint64_t destination{};
                    c.require(!analysis.isIndirectBranch(inst) &&
                                  analysis.evaluateBranch(inst, start + at, n, destination),
                              "unknown machine call or jump " + op.str() + " in " + name.str());
                    if (n == 5 && (data[at] == 0xe8 || data[at] == 0xe9) &&
                        refs.imports.erase(at + 1)) {
                        c.require(destination == start + at + n, "nonzero import operand");
                    } else if (!analysis.isCall(inst) && destination >= start &&
                               destination - start < length) {
                        branches.insert(destination);
                    } else {
                        queue.emplace_back(pc.first, destination);
                    }
                } else if (analysis.isReturn(inst)) {
                    c.require(op == "RET64", "unverified machine return");
                } else {
                    const auto& desc = instructions.get(inst.getOpcode());
                    c.require(!op.starts_with("SYS") && !op.starts_with("INT") &&
                                  !desc.isTerminator(),
                              "unsupported control operation " + op.str());
                    if (n >= 5 && refs.constants.erase(at + n - 4)) {
                        // A PC32 addend of -4 must cover the final disp32 of
                        // a RIP-relative load (ModRM mod=00, r/m=101).
                        bool rip = std::ranges::any_of(inst, [&](const llvm::MCOperand& opnd) {
                            return opnd.isReg() && opnd.getReg() &&
                                   llvm::StringRef(registers.getName(opnd.getReg())) == "RIP";
                        });
                        c.require(desc.mayLoad() && !desc.mayStore() && rip &&
                                      (data[at + n - 5] & 0xc7) == 5 &&
                                      llvm::support::endian::read32le(data + at + n - 4) == 0,
                                  "unverified constant load in " + name.str());
                    }
                }
                at += n;
            }
            c.require(end && refs.imports.empty() && refs.constants.empty() &&
                          std::ranges::includes(boundaries, branches),
                      "unaccounted machine edge in " + name.str());
        }
    }
};
} // namespace

bool stackZeroCandidate(const RuntimeProgram& program, const RuntimeFunction& fn) {
    return requested(fn) && !closure(program, fn).empty();
}

void prepareStackContracts(const RuntimeProgram& program, llvm::Module& module) {
    for (const auto& claim : claims(program)) {
        verifyIR(claim, module);
        auto* root = module.getFunction(claim.name());
        root->addFnAttr(llvm::Attribute::NoInline);
        if (root->hasLocalLinkage())
            llvm::appendToCompilerUsed(module, {root});
    }
}

void auditStackContracts(const RuntimeProgram& program, const llvm::Module& module) {
    for (const auto& claim : claims(program))
        verifyIR(claim, module);
}

void auditStackContracts(const RuntimeProgram& program, const Object& object) {
    auto required = claims(program);
    if (required.empty())
        return;
    const auto& c = required.front();
    static const bool ready = !llvm::InitializeNativeTargetDisassembler();
    auto triple = object.makeTriple();
    std::string reason;
    const auto* target = llvm::TargetRegistry::lookupTarget(triple, reason);
    c.require(ready && target && object.isELF() && object.isRelocatableObject() &&
                  triple.getArch() == llvm::Triple::x86_64,
              "expected relocatable x86-64 ELF");
    std::unique_ptr<llvm::MCRegisterInfo> registers(target->createMCRegInfo(triple.str()));
    std::unique_ptr<llvm::MCInstrInfo> instructions(target->createMCInstrInfo());
    std::unique_ptr<llvm::MCSubtargetInfo> cpu(
        target->createMCSubtargetInfo(triple.str(), "x86-64", ""));
    c.require(registers && instructions && cpu, "missing machine information");
    std::unique_ptr<llvm::MCAsmInfo> assembly(
        target->createMCAsmInfo(*registers, triple.str(), {}));
    llvm::MCContext context(triple, assembly.get(), registers.get(), cpu.get());
    std::unique_ptr<llvm::MCDisassembler> decoder(target->createMCDisassembler(*cpu, context));
    std::unique_ptr<llvm::MCInstrAnalysis> analysis(
        target->createMCInstrAnalysis(instructions.get()));
    c.require(decoder && analysis, "missing x86-64 instruction analysis");
    Code code{object, *decoder, *analysis, *instructions, *registers};
    for (const auto& item : object.symbols()) {
        Symbol fn(item);
        if (fn.getELFType() != llvm::ELF::STT_FUNC)
            continue;
        auto section = c.get(fn.getSection());
        if (section == object.section_end() || !section->isText())
            continue;
        Address address{section->getIndex(), c.get(fn.getAddress()) - section->getAddress()};
        code.functions.emplace(address, fn);
    }
    for (const auto& claim : required)
        code.verify(claim);
}

llvm::json::Array stackContractReport(const RuntimeProgram& program) {
    llvm::json::Array result;
    for (const auto& claim : claims(program))
        result.push_back(llvm::json::Object{{"module", claim.owner},
                                            {"function", claim.fn.key.first},
                                            {"arity", claim.fn.key.second},
                                            {"symbol", claim.name()},
                                            {"source", claim.location().str()},
                                            {"requirement", "zero_alloc"},
                                            {"gc_heap_words", 0},
                                            {"native_allocations", nullptr},
                                            {"native_allocation_bytes", nullptr},
                                            {"evidence", "LLVM IR before/after and x86-64 ELF"}});
    return result;
}
} // namespace ebi::aot
