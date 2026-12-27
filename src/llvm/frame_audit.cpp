#include "frame_audit.hpp"

#include "ebi/source.hpp"

#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/LEB128.h>

#include <algorithm>
#include <set>
#include <vector>

namespace ebi::aot {
namespace {
using Address = std::pair<unsigned, uint64_t>; // section index, section-relative PC

[[noreturn]] void invalid(const std::string& detail) {
    throw Error("E_LLVM_ARTIFACT: invalid x86-64 stack evidence: " + detail);
}

template <typename T>
T checked(llvm::Expected<T> result) {
    if (!result)
        invalid(llvm::toString(result.takeError()));
    return std::move(*result);
}

bool runtimeHelper(llvm::StringRef name) {
    return name == "ebi_rt_v1_stack_push" || name == "ebi_rt_v1_stack_pop";
}

bool helperSignature(const llvm::Function& fn) {
    bool push = fn.getName() == "ebi_rt_v1_stack_push";
    return fn.isDeclaration() && fn.getCallingConv() == llvm::CallingConv::C && !fn.isVarArg() &&
           fn.getReturnType()->isIntegerTy(32) && fn.arg_size() == (push ? 5u : 2u) &&
           fn.getArg(0)->getType()->isPointerTy() && fn.getArg(1)->getType()->isPointerTy() &&
           (!push ||
            (fn.getArg(2)->getType()->isIntegerTy(64) && fn.getArg(3)->getType()->isIntegerTy(64) &&
             fn.getArg(4)->getType()->isPointerTy()));
}

// LLVM omits an entry for a variable-sized frame. Do not pair the nth entry
// with the nth symbol. Also, different function sections can all start at 0.
struct Function {
    std::vector<std::string> names;
    uint64_t length;
    bool unverified{};
};
using Functions = std::map<Address, Function>;

void readSizes(llvm::ArrayRef<uint8_t> bytes, const std::map<uint64_t, Address>& relocations,
               const Functions& functions, FrameSizes& sizes) {
    // Each record has a relocated 64-bit function address and a variable-sized
    // stack size. In ELF RELA the address addend is in the relocation itself.
    size_t at = 0;
    for (const auto& [offset, pc] : relocations) {
        if (offset != at || bytes.size() - at < 9 ||
            llvm::support::endian::read64le(bytes.data() + at) != 0)
            invalid("unexpected .stack_sizes record boundary");
        at += 8;
        auto data = bytes.drop_front(at).take_front(10);
        const char* error = nullptr;
        unsigned used{};
        uint64_t frame = llvm::decodeULEB128(data.begin(), &used, data.end(), &error);
        if (error || used != llvm::getULEB128Size(frame))
            invalid("malformed .stack_sizes ULEB128");
        at += used;
        // Private labels can be omitted from .symtab. Leave those entries
        // unknown without disabling unrelated published functions.
        auto it = functions.find(pc);
        if (it == functions.end() || it->second.unverified)
            continue;
        for (const auto& name : it->second.names)
            if (!sizes.emplace(name, frame).second)
                invalid("duplicate frame for " + name);
    }
    if (at != bytes.size())
        invalid("missing .stack_sizes relocation");
}

bool inlineOperation(llvm::Intrinsic::ID id) {
    switch (id) {
    case llvm::Intrinsic::lifetime_start:
    case llvm::Intrinsic::lifetime_end:
    case llvm::Intrinsic::memset_inline:
    case llvm::Intrinsic::memcpy_inline:
    case llvm::Intrinsic::assume:
    case llvm::Intrinsic::expect:
    case llvm::Intrinsic::smax:
    case llvm::Intrinsic::smin:
    case llvm::Intrinsic::umax:
    case llvm::Intrinsic::umin:
    case llvm::Intrinsic::sadd_with_overflow:
    case llvm::Intrinsic::ssub_with_overflow:
    case llvm::Intrinsic::smul_with_overflow:
    case llvm::Intrinsic::uadd_with_overflow:
    case llvm::Intrinsic::usub_with_overflow:
    case llvm::Intrinsic::umul_with_overflow:
    case llvm::Intrinsic::abs:
    case llvm::Intrinsic::fabs:
    case llvm::Intrinsic::bswap:
    case llvm::Intrinsic::ctpop:
    case llvm::Intrinsic::ctlz:
    case llvm::Intrinsic::cttz:
        return true;
    default:
        return false;
    }
}

// The SysV scalar ABI can pass six integer and eight FP register arguments.
// Some machine passes emit outgoing pushes outside the reported fixed frame.
// Charge all arguments at their maximum aligned size if anything can spill.
std::optional<uint64_t> stackArguments(const llvm::Function& fn) {
    if (fn.isVarArg() || (fn.getCallingConv() != llvm::CallingConv::C &&
                          fn.getCallingConv() != llvm::CallingConv::Fast))
        return std::nullopt;
    unsigned integer = 0, fp = 0;
    for (const auto& arg : fn.args()) {
        auto* type = arg.getType();
        if (arg.hasPassPointeeByValueCopyAttr() || fn.getParamStackAlign(arg.getArgNo()))
            return std::nullopt;
        if (type->isFloatTy() || type->isDoubleTy())
            ++fp;
        else if (type->isPointerTy())
            ++integer;
        else if (type->isIntegerTy() && type->getIntegerBitWidth() <= 128)
            integer += type->getIntegerBitWidth() <= 64 ? 1 : 2;
        else
            return std::nullopt;
    }
    return (integer > 6 || fp > 8) ? uint64_t(fn.arg_size()) * 16 : 0;
}
} // namespace

bool inlineStackOperation(const llvm::Function& function) {
    return function.isIntrinsic() && inlineOperation(function.getIntrinsicID());
}

FrameSizes machineFrameSizes(const llvm::object::ObjectFile& object) {
    using namespace llvm::ELF;
    const auto* file = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(&object);
    if (!file || !object.isRelocatableObject() || object.getArch() != llvm::Triple::x86_64)
        invalid("expected relocatable ELF");
    const auto& elf = file->getELFFile();
    auto sections = checked(elf.sections());
    Functions functions;
    std::map<unsigned, std::map<uint64_t, Address>> records;
    for (unsigned i = 0; i < sections.size(); ++i) {
        const auto& section = sections[i];
        if (section.sh_type == SHT_SYMTAB) {
            auto strings = checked(elf.getStringTableForSymtab(section));
            for (const auto& symbol : checked(elf.symbols(&section))) {
                if (symbol.getType() != STT_FUNC || symbol.st_shndx == SHN_UNDEF)
                    continue;
                unsigned index = symbol.st_shndx;
                if (index >= sections.size() || !(sections[index].sh_flags & SHF_EXECINSTR) ||
                    symbol.st_value > sections[index].sh_size ||
                    symbol.st_size > sections[index].sh_size - symbol.st_value)
                    invalid("invalid function range");
                auto [it, inserted] = functions.try_emplace(Address{index, symbol.st_value},
                                                            Function{{}, symbol.st_size});
                // Alias symbols describe the same frame if their ranges agree.
                if (!symbol.st_size || (!inserted && it->second.length != symbol.st_size))
                    it->second.unverified = true;
                it->second.names.push_back(checked(symbol.getName(strings)).str());
            }
        } else if (checked(elf.getSectionName(section)) == ".stack_sizes") {
            if (section.sh_type != SHT_PROGBITS || !(section.sh_flags & SHF_LINK_ORDER))
                invalid("unexpected .stack_sizes section type");
            records.try_emplace(i);
        }
    }

    for (const auto& section : sections) {
        if (section.sh_type != SHT_RELA)
            continue;
        unsigned target = section.sh_info, table = section.sh_link;
        if (target >= sections.size() || table >= sections.size() ||
            sections[table].sh_type != SHT_SYMTAB)
            invalid("invalid relocation target");
        const auto& relocated = sections[target];
        auto entries = records.find(target);
        if (entries == records.end() && !(relocated.sh_flags & SHF_EXECINSTR))
            continue;
        auto symbols = checked(elf.symbols(&sections[table]));
        auto strings = checked(elf.getStringTableForSymtab(sections[table]));
        for (const auto& rel : checked(elf.relas(section))) {
            auto index = rel.getSymbol(false);
            if (index >= symbols.size() || rel.r_offset >= relocated.sh_size)
                invalid("relocation outside section or symbol table");
            const auto& symbol = symbols[index];
            if (entries != records.end()) {
                unsigned text = symbol.st_shndx;
                if (rel.getType(false) != R_X86_64_64 || text != relocated.sh_link ||
                    text >= sections.size() || !(sections[text].sh_flags & SHF_EXECINSTR) ||
                    rel.r_addend < 0 || uint64_t(rel.r_addend) > UINT64_MAX - symbol.st_value ||
                    (symbol.getType() != STT_SECTION && symbol.getType() != STT_FUNC))
                    invalid("unsupported .stack_sizes relocation");
                Address pc{text, symbol.st_value + uint64_t(rel.r_addend)};
                if (pc.second > sections[text].sh_size)
                    invalid(".stack_sizes relocation points outside executable section");
                if (!entries->second.emplace(rel.r_offset, pc).second)
                    invalid("duplicate .stack_sizes relocation");
            } else if (symbol.st_shndx == SHN_UNDEF &&
                       !runtimeHelper(checked(symbol.getName(strings)))) {
                // Codegen can introduce an extra libcall such as __divti3,
                // absent from the IR call graph. Do not claim a bound for it.
                auto pos = functions.upper_bound({target, rel.r_offset});
                if (pos != functions.begin()) {
                    --pos;
                    if (pos->first.first == target &&
                        rel.r_offset - pos->first.second < pos->second.length)
                        pos->second.unverified = true;
                }
            }
        }
    }
    FrameSizes sizes;
    for (const auto& [index, relocations] : records)
        readSizes(checked(elf.getSectionContents(sections[index])), relocations, functions, sizes);
    return sizes;
}

FrameBound nativeFrameBound(const llvm::Module& module, const FrameSizes& sizes,
                            std::string_view root) {
    const auto* entry = module.getFunction(root);
    if (!entry || entry->isDeclaration())
        return {std::nullopt, "missing entry " + std::string(root)};

    // Walk the optimized graph, not the pre-inlining source graph. Siblings
    // share an upper bound because their frames cannot be live simultaneously.
    struct Visit {
        const llvm::Function* fn;
        llvm::const_inst_iterator next{llvm::inst_begin(fn)};
        uint64_t child{};
        uint64_t alignment{fn->getFnStackAlign().valueOrOne().value()};
    };
    std::vector<Visit> path{{entry}};
    std::set<const llvm::Function*> active{entry};
    std::map<const llvm::Function*, uint64_t> done;
    auto unknown = [&](std::string why) -> FrameBound {
        std::string trace;
        for (const auto& step : path)
            trace += step.fn->getName().str() + " -> ";
        return {std::nullopt, trace + why};
    };
    while (!path.empty()) {
        auto& step = path.back();
        const auto& fn = *step.fn;
        if (step.next != llvm::inst_end(fn)) {
            const auto& instruction = *step.next++;
            if (auto* allocation = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
                if (!allocation->isStaticAlloca())
                    return unknown("dynamic stack allocation");
                step.alignment = std::max(step.alignment, allocation->getAlign().value());
            }
            auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            if (!call)
                continue;
            auto* to = call->getCalledFunction();
            if (!to)
                return unknown("indirect or unverified call");
            if (inlineStackOperation(*to))
                continue;
            if (!llvm::isa<llvm::CallInst>(call) || call->getCallingConv() != to->getCallingConv())
                return unknown("unsupported call ABI");
            if (runtimeHelper(to->getName()) && helperSignature(*to)) {
                step.child = std::max<uint64_t>(step.child, 8);
                continue;
            }
            if (to->isDeclarationForLinker() || !to->isDSOLocal() || to->isInterposable())
                return unknown("unverified target " + to->getName().str());
            if (auto it = done.find(to); it != done.end())
                step.child = std::max(step.child, it->second);
            else if (active.insert(to).second)
                path.push_back({to});
            else
                return unknown("recursive call " + to->getName().str());
            continue;
        }
        auto frame = sizes.find(fn.getName().str());
        if (frame == sizes.end())
            return unknown("no fixed ELF frame or unverified machine helper");
        auto arguments = stackArguments(fn);
        if (!arguments)
            return unknown("unsupported argument ABI");

        // Include the return PC and any use of the unreported SysV red zone.
        uint64_t extra = 8 + *arguments;
        if (!fn.hasFnAttribute(llvm::Attribute::NoRedZone))
            extra += 128;
        if (step.alignment > 16 || fn.hasFnAttribute("stackrealign")) {
            // With realignment x86 may both round the subtraction up beyond
            // the recorded size and round RSP down with an AND instruction.
            auto alignment = std::max<uint64_t>(16, step.alignment);
            if (alignment > (UINT64_MAX - extra) / 2)
                return unknown("frame alignment overflow");
            extra += 2 * alignment;
        }
        if (frame->second > UINT64_MAX - extra || step.child > UINT64_MAX - extra - frame->second)
            return unknown("frame bound overflow");
        auto bound = frame->second + extra + step.child;
        done.emplace(&fn, bound);
        active.erase(&fn);
        path.pop_back();
        if (!path.empty())
            path.back().child = std::max(path.back().child, bound);
    }
    return {done.at(entry), {}};
}
} // namespace ebi::aot
