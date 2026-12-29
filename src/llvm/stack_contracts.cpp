#include "stack_contracts.hpp"

#include "ebi/contracts.hpp"
#include "entry_contracts.hpp"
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

struct UnsupportedRecordPath {};

struct Claim {
    std::string owner;
    const RuntimeFunction& fn;
    Names permitted;
    const std::string* fixedProperty{};
    bool recordReuse{};
    bool fixed() const { return fixedProperty || recordReuse; }
    std::string name() const { return symbol(owner, fn.key); }
    std::string property() const { return fixedProperty ? *fixedProperty : "zero_alloc"; }
    const Loc& location() const {
        auto& places = fn.requirements.at(property());
        return places.empty() ? fn.loc : places.front();
    }
    void require(bool ok, const std::string& why) const {
        if (!ok && recordReuse)
            throw UnsupportedRecordPath{};
        if (!ok)
            fail(location(), "E_TARGET_CAPABILITY: llvm/linux-x86_64 cannot verify " + property() +
                                 " for " + owner + ":" + label(fn.sourceKey) + " (" + why + ")");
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

// A direct call within one text section can have no relocation on x86-64.
// Inspect the actual machine edges, including tail jumps, and match each
// relocated call to its approved target. Ignore unrelated functions.
using Address = std::pair<uint64_t, uint64_t>;
using Symbol = llvm::object::ELFSymbolRef;

struct References {
    std::set<uint64_t> imports, constants;
    std::map<uint64_t, Address> localTransfers;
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
            c.require(to != object.symbol_end(),
                      "invalid machine relocation in " + c.get(fn.getName()).str());
            const auto addend = c.get(llvm::object::ELFRelocationRef(rel).getAddend());
            auto target = c.get(to->getSection());
            if (c.fixed() && target != object.section_end() && target->isText()) {
                // A different text section needs a relocation even for a
                // private callee. The PC follows the four-byte displacement.
                // A section symbol carries the function offset in its addend.
                using namespace llvm::ELF;
                const Symbol local(*to);
                auto value = c.get(to->getAddress()) - target->getAddress();
                c.require((rel.getType() == R_X86_64_PC32 || rel.getType() == R_X86_64_PLT32) &&
                              local.getBinding() == STB_LOCAL &&
                              ((local.getELFType() == STT_FUNC && addend == -4) ||
                               (local.getELFType() == STT_SECTION && !value && addend >= -4 &&
                                addend <= INT64_MAX - 4)),
                          "unverified machine transfer in " + c.get(fn.getName()).str());
                value += uint64_t(addend + 4);
                c.require(value < target->getSize() &&
                              refs.localTransfers
                                  .emplace(offset - start, Address{target->getIndex(), value})
                                  .second,
                          "invalid machine transfer in " + c.get(fn.getName()).str());
                continue;
            }
            c.require(addend == -4, "invalid machine relocation in " + c.get(fn.getName()).str());
            if (target == object.section_end()) {
                c.require(!c.fixed() && rel.getType() == llvm::ELF::R_X86_64_PLT32 &&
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

// Layout can put a cold return block before its predecessors. Check the
// graph itself rather than rejecting every backward branch. Acyclicity
// makes the size of the decoded body an upper bound on executed instructions.
using Edges = std::map<uint64_t, std::vector<uint64_t>>;
using Countdowns = std::map<std::string, uint64_t>;
using Instructions = std::map<uint64_t, llvm::MCInst>;

bool acyclic(const Edges& edges, std::vector<uint64_t>* order = nullptr) {
    std::map<uint64_t, size_t> degree;
    for (const auto& [point, successors] : edges) {
        degree.try_emplace(point, 0);
        for (auto target : successors) {
            if (!edges.contains(target))
                return false;
            ++degree[target];
        }
    }
    std::vector<uint64_t> ready;
    for (const auto& [point, count] : degree)
        if (!count)
            ready.push_back(point);
    size_t visited{};
    while (!ready.empty()) {
        auto point = ready.back();
        ready.pop_back();
        if (order)
            order->push_back(point);
        ++visited;
        for (auto target : edges.at(point))
            if (!--degree.at(target))
                ready.push_back(target);
    }
    return visited == edges.size();
}

struct Code {
    const Object& object;
    const llvm::MCDisassembler& decoder;
    const llvm::MCInstrAnalysis& analysis;
    const llvm::MCInstrInfo& instructions;
    const llvm::MCRegisterInfo& registers;
    const Countdowns& countdowns;
    std::map<Address, Symbol> functions;
    std::set<Address> ambiguous;

    // Cutting the continuation of a checked decrement must leave a DAG.
    // DEC tests the result for zero. SUB by one can also test the input
    // for zero via the borrow flag. Even an arbitrary initial register
    // value permits at most 2^width visits to any one instruction.
    uint64_t countdown(Edges& edges, const Instructions& code,
                       const std::set<uint64_t>& branches) const {
        auto step = code.end(), guard = code.end();
        unsigned bits{}, continuation{};
        for (auto it = code.begin(); it != code.end(); ++it) {
            const auto& dec = it->second;
            const auto op = instructions.getName(dec.getOpcode());
            const unsigned width = op == "DEC8r" || op == "SUB8ri"      ? 8
                                   : op == "DEC16r" || op == "SUB16ri8" ? 16
                                   : op == "DEC32r" || op == "SUB32ri8" ? 32
                                                                        : 0;
            if (!width || std::next(it) == code.end())
                continue;
            const bool sub = op.starts_with("SUB");
            if (sub && (dec.getNumOperands() != 3 || !dec.getOperand(2).isImm() ||
                        dec.getOperand(2).getImm() != 1))
                continue;
            // Register allocation can schedule a reload between the
            // decrement and the flag consumer. No jump may bypass either.
            auto test = std::next(it);
            while (test != code.end() && !branches.contains(test->first)) {
                const auto move = instructions.getName(test->second.getOpcode());
                if (move != "MOV64rm" && move != "MOV64rr" && move != "MOV64mr")
                    break;
                ++test;
            }
            if (test == code.end())
                continue;
            const auto& [pc, jump] = *test;
            const auto branch = instructions.getName(jump.getOpcode());
            if ((branch != "JCC_1" && branch != "JCC_4") || branches.contains(pc) ||
                edges.at(pc).size() != 2 || jump.getNumOperands() != 2 ||
                !jump.getOperand(1).isImm())
                continue;
            const auto cc = jump.getOperand(1).getImm();
            // E/NE test zero. B/AE test borrow after SUB. The first
            // successor is fallthrough and the second is the jump target.
            if (cc != 4 && cc != 5 && !(sub && (cc == 2 || cc == 3)))
                continue;
            if (step != code.end())
                return 0;
            step = it;
            guard = test;
            bits = width;
            continuation = cc == 5 || cc == 3;
        }
        if (step == code.end())
            return 0;
        const auto& dec = step->second;
        if (dec.getNumOperands() < 2 || !dec.getOperand(0).isReg() || !dec.getOperand(1).isReg() ||
            dec.getOperand(0).getReg() != dec.getOperand(1).getReg())
            return 0;
        const auto counter = dec.getOperand(0).getReg();
        auto& next = edges.at(guard->first);
        std::set<uint64_t> reachable{next[continuation]};
        next.erase(next.begin() + continuation);
        std::vector<uint64_t> order;
        if (!acyclic(edges, &order))
            return 0;

        // A rotated loop can span disjoint address ranges. Check exactly
        // those instructions on a path from continuation to decrement.
        for (auto pc : order)
            if (reachable.contains(pc))
                reachable.insert(edges.at(pc).begin(), edges.at(pc).end());
        if (!reachable.contains(step->first))
            return 0;
        bool preserved = false;
        for (auto reg : registers.superregs_inclusive(counter)) {
            llvm::StringRef name = registers.getName(reg);
            if (name == "RSP")
                return 0;
            preserved |= name == "RBX" || name == "RBP" || name == "R12" || name == "R13" ||
                         name == "R14" || name == "R15";
        }
        auto clobber = [&](llvm::MCRegister reg) {
            if (!reg)
                return false;
            if (registers.regsOverlap(reg, counter))
                return true;
            for (auto parent : registers.superregs_inclusive(reg))
                if (llvm::StringRef(registers.getName(parent)) == "RSP")
                    return true;
            return false;
        };
        std::set<uint64_t> loop{guard->first};
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            auto pc = *it;
            if (!reachable.contains(pc) ||
                !std::ranges::any_of(edges.at(pc), [&](auto to) { return loop.contains(to); }))
                continue;
            loop.insert(pc);
            if (pc == step->first)
                continue;
            const auto& inst = code.at(pc);
            // Only closed, compiler-generated C/Fast calls qualify. Their
            // x86-64 ABI preserves RSP and the saved registers above. This
            // decoder cannot certify arbitrary callee bytes. Submitted
            // objects must also match an independent build byte for byte.
            if (analysis.isCall(inst)) {
                if (!preserved)
                    return 0;
                continue;
            }
            const auto& desc = instructions.get(inst.getOpcode());
            if (desc.isVariadic() || desc.hasUnmodeledSideEffects() ||
                desc.getNumDefs() > inst.getNumOperands() ||
                std::ranges::any_of(desc.implicit_defs(), clobber))
                return 0;
            for (unsigned i = 0; i < desc.getNumDefs(); ++i)
                if (!inst.getOperand(i).isReg() || clobber(inst.getOperand(i).getReg()))
                    return 0;
        }
        return uint64_t{1} << bits;
    }

    EntryBodies verify(const Claim& c) const {
        auto root = c.name();
        std::vector<Address> queue;
        bool found = false;
        for (const auto& [pc, fn] : functions) {
            auto key = c.get(fn.getName());
            found |= key == root;
            if (c.fixed() ? key == root : variant(key, root))
                queue.push_back(pc);
        }
        c.require(found, "missing required ELF entry");
        c.require(!c.fixed() || queue.size() == 1, "ambiguous fixed entry");
        std::set<Address> seen;
        EntryBodies bodies;
        while (!queue.empty()) {
            auto pc = queue.back();
            queue.pop_back();
            if (!seen.insert(pc).second)
                continue;
            c.require(functions.contains(pc), "machine call has no verified entry");
            auto fn = functions.at(pc);
            auto name = c.get(fn.getName());
            c.require(c.permitted.contains(c.recordReuse ? name.str() : name.split('.').first.str()),
                      "unexpected machine target " + name.str());
            if (c.fixed()) {
                const bool binding = name == root ? fn.getBinding() == llvm::ELF::STB_GLOBAL &&
                                                        fn.getOther() == llvm::ELF::STV_DEFAULT
                                                  : fn.getBinding() == llvm::ELF::STB_LOCAL;
                c.require(!ambiguous.contains(pc) && binding,
                          "unverified machine binding for " + name.str());
            }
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
            Edges edges;
            const auto limit = c.recordReuse ? countdowns.find(name.str()) : countdowns.end();
            Instructions loop;
            EntryBody body;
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
                if (c.fixed()) {
                    c.require(!op.starts_with("REP") && !op.starts_with("LOOP"),
                              "unsupported native operation " + op.str());
                    auto& next = edges[start + at];
                    if (!end)
                        next.push_back(start + at + n);
                }
                if (analysis.isCall(inst) || analysis.isBranch(inst)) {
                    uint64_t destination{};
                    c.require(!analysis.isIndirectBranch(inst) &&
                                  analysis.evaluateBranch(inst, start + at, n, destination),
                              "unknown machine call or jump " + op.str() + " in " + name.str());
                    if (n == 5 && (data[at] == 0xe8 || data[at] == 0xe9) &&
                        refs.imports.erase(at + 1)) {
                        c.require(destination == start + at + n, "nonzero import operand");
                    } else {
                        Address target{pc.first, destination};
                        if (n >= 5) {
                            auto rel = refs.localTransfers.extract(at + n - 4);
                            if (rel) {
                                c.require(destination == start + at + n,
                                          "nonzero local transfer operand");
                                target = rel.mapped();
                            }
                        }
                        if (!analysis.isCall(inst) && target.first == pc.first &&
                            target.second >= start && target.second - start < length) {
                            branches.insert(target.second);
                            if (c.fixed())
                                edges.at(start + at).push_back(target.second);
                        } else {
                            if (c.fixed()) {
                                auto callee = functions.find(target);
                                c.require(callee != functions.end() &&
                                              callee->second.getBinding() == llvm::ELF::STB_LOCAL,
                                          "unverified machine call or tail jump in " + name.str());
                                // Charge each site, even when several reach the
                                // same helper. Only decoding is deduplicated.
                                body.calls.push_back(c.get(callee->second.getName()).str());
                            }
                            queue.push_back(target);
                        }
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
                if (limit != countdowns.end())
                    loop.emplace(start + at, std::move(inst));
                at += n;
            }
            c.require(end && refs.imports.empty() && refs.constants.empty() &&
                          refs.localTransfers.empty() &&
                          std::ranges::includes(boundaries, branches),
                      "unaccounted machine edge in " + name.str());
            if (c.fixed()) {
                if (!acyclic(edges)) {
                    c.require(limit != countdowns.end(), "unbounded machine path");
                    body.iterations = countdown(edges, loop, branches);
                    c.require(body.iterations && body.iterations <= limit->second,
                              "unverified machine countdown");
                }
                c.require(!edges.empty(), "empty machine path");
                body.instructions = edges.size();
                c.require(bodies.emplace(name.str(), std::move(body)).second,
                          "ambiguous machine body " + name.str());
            }
        }
        return bodies;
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

namespace {
std::map<std::string, EntryBodies> auditMachine(const std::vector<Claim>& required,
                                                const Object& object,
                                                const Countdowns& countdowns = {}) {
    if (required.empty())
        return {};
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
    Code code{object, *decoder, *analysis, *instructions, *registers, countdowns};
    for (const auto& item : object.symbols()) {
        Symbol fn(item);
        if (fn.getELFType() != llvm::ELF::STT_FUNC)
            continue;
        auto section = c.get(fn.getSection());
        if (section == object.section_end() || !section->isText())
            continue;
        Address address{section->getIndex(), c.get(fn.getAddress()) - section->getAddress()};
        if (!code.functions.emplace(address, fn).second)
            code.ambiguous.insert(address);
    }
    std::map<std::string, EntryBodies> result;
    for (const auto& claim : required)
        result.emplace(claim.name(), code.verify(claim));
    return result;
}
} // namespace

void auditStackContracts(const RuntimeProgram& program, const Object& object) {
    auditMachine(claims(program), object);
}

MachineEntries entryMachineBodies(const RuntimeModule& source, const EntryClosures& closures,
                                  const Object& object) {
    std::vector<Claim> required;
    for (const auto& fn : source.functions)
        if (auto root = closures.find({source.name, fn.key}); root != closures.end())
            required.emplace_back(source.name, fn, root->second, fixedEntryRequest(fn));
    return auditMachine(required, object);
}

std::optional<MachineEntries> recordMachineBodies(const RuntimeModule& source,
                                                  const EntryClosures& closures,
                                                  const Object& object,
                                                  const Countdowns& countdowns) {
    std::vector<Claim> required;
    for (const auto& fn : source.functions)
        if (auto root = closures.find({source.name, fn.key}); root != closures.end())
            required.emplace_back(source.name, fn, root->second, nullptr, true);
    try {
        return auditMachine(required, object, countdowns);
    } catch (const UnsupportedRecordPath&) {
        return {};
    }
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
