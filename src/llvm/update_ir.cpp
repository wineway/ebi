#include "ebi/heap.hpp"
#include "ebi/layout.hpp"
#include "update_model.hpp"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>

namespace ebi::aot {
namespace update {
std::vector<Claim> claims(const RuntimeProgram& program) {
    std::vector<Claim> result;
    for (auto& module : program.modules)
        for (auto& fn : module.functions) {
            if (!fn.contract || !fn.contract->update)
                continue;
            auto& relation = *fn.contract->update;
            if (!relation.checkedWrite)
                continue;
            auto& claim = result.emplace_back(module.name, fn, relation, *relation.checkedWrite);
            if (claim.write.offsetInput) {
                const auto u64 =
                    ty(K::Range, "u64", {integer(0), integer((mpz_class(1) << 64) - 1)}, "ebi");
                claim.require(!relation.cell && fn.inputs.size() == 3 && relation.input == 0 &&
                                  *claim.write.offsetInput == 1 && claim.write.offset == 0 &&
                                  claim.write.data == 2 && equal(fn.inputs[1], u64) &&
                                  fn.inputs[2]->kind == K::Binary,
                              "inconsistent dynamic write operands");
            } else {
                claim.require(fn.inputs.size() == 2 && relation.input < 2 &&
                                  claim.write.data == 1 - relation.input,
                              "inconsistent update inputs");
            }
            claim.require(relation.result == UpdateSource::Input && relation.writesOnReturn &&
                              !relation.unknownCalls && relation.steps.size() == 1 &&
                              relation.steps.front().source == UpdateSource::Input &&
                              relation.steps.front().valueId == claim.write.write &&
                              relation.steps.front().operation ==
                                  (relation.cell ? "ebi_heap:store" : "ebi_mem:write") &&
                              relation.cell == !claim.write.identity.empty() &&
                              (relation.cell || claim.write.widths.empty()) &&
                              relation.oldPayload == OldPayload::None &&
                              !fn.contract->directForward,
                          "inconsistent checked source contract");
            if (relation.cell) {
                auto owner = base(fn.inputs[relation.input]);
                auto data = base(fn.inputs[claim.write.data]);
                claim.require(claim.write.offset == 0 && heapCell(owner) &&
                                  equal(owner->args.front(), data),
                              "inconsistent cell input");
                for (auto& t : {owner->args.front(), data}) {
                    checkHeapStorage(t, claim.location());
                    claim.require(heapProofFormat(t) && heapIdentity(t) == claim.write.identity &&
                                      heapProofWidths(t) == claim.write.widths,
                                  "inconsistent cell declaration");
                }
                auto layout = solveLayout(data, layoutAbi(program.wordBits), claim.location());
                claim.shape = heapShape(data);
                claim.bytes = layout.size.get_ui();
                claim.alignment = layout.alignment;
                if (claim.write.record()) {
                    for (const auto& field : layout.offsets)
                        claim.offsets.push_back(field.second.get_ui());
                } else
                    claim.offsets.push_back(0);
                claim.require(claim.offsets.size() == claim.write.widths.size(),
                              "inconsistent cell field count");
            }
        }
    return result;
}
namespace {
bool signature(const llvm::Function& fn, std::string_view shape) {
    if (fn.getCallingConv() != llvm::CallingConv::C || fn.isVarArg() ||
        !fn.getReturnType()->isIntegerTy(32) || shape.size() != fn.arg_size())
        return false;
    for (const auto& arg : fn.args()) {
        const auto kind = shape[arg.getArgNo()];
        if (kind == 'p'
                ? !arg.getType()->isPointerTy() || arg.getType()->getPointerAddressSpace() != 0
                : !arg.getType()->isIntegerTy(kind == 'b'   ? 8
                                              : kind == 'w' ? 32
                                                            : 64))
            return false;
        if (arg.hasByValAttr() || arg.hasInRegAttr() || arg.hasStructRetAttr() ||
            arg.hasNestAttr() || arg.hasReturnedAttr() || arg.hasNoAliasAttr())
            return false;
    }
    return true;
}

class Path {
    Trace trace;
    const llvm::Function& fn;
    std::set<const llvm::BasicBlock*>& reached;
    std::map<const llvm::Value*, Word> values;
    bool allocated{};
    std::vector<Word> fields;
    std::vector<bool> initialized;

    Word value(const llvm::Value* v) const {
        if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(v)) {
            trace.require(constant->getBitWidth() <= 64, "oversize constant");
            return number(constant->getZExtValue());
        }
        if (llvm::isa<llvm::ConstantPointerNull>(v))
            return number(0);
        auto it = values.find(v);
        trace.require(it != values.end(), "unknown operand");
        return it->second;
    }
    bool condition(const llvm::Value* v) const {
        trace.require(v->getType()->isIntegerTy(1), "invalid branch predicate");
        return trace.integer(value(v)) != 0;
    }
    Word compare(const llvm::ICmpInst& cmp) const {
        auto a = value(cmp.getOperand(0)), b = value(cmp.getOperand(1));
        auto predicate = cmp.getPredicate();
        if (a.kind == Word::Data && b == number(0) && cmp.isEquality())
            return number(trace.boundary().null == (predicate == llvm::ICmpInst::ICMP_EQ));
        if (a.kind == Word::Length) {
            const auto& range = trace.boundary();
            if (b == number(0) && cmp.isEquality())
                return number(range.empty == (predicate == llvm::ICmpInst::ICMP_EQ));
            if ((predicate == llvm::ICmpInst::ICMP_ULE && b == number(INT64_MAX)) ||
                (predicate == llvm::ICmpInst::ICMP_SGT && b == number(UINT64_MAX)))
                return number(!range.oversized);
            if (predicate == llvm::ICmpInst::ICMP_ULE && b.kind == Word::Remaining)
                return number(!range.wraps);
        }
        if ((a.nonnull() && b == number(0)) || (b.nonnull() && a == number(0))) {
            trace.require(cmp.isEquality(), "ordered pointer comparison");
            return number(predicate == llvm::ICmpInst::ICMP_NE);
        }
        auto x = trace.integer(a), y = trace.integer(b);
        switch (predicate) {
        case llvm::ICmpInst::ICMP_EQ:
            return number(x == y);
        case llvm::ICmpInst::ICMP_NE:
            return number(x != y);
        case llvm::ICmpInst::ICMP_ULT:
            return number(x < y);
        case llvm::ICmpInst::ICMP_UGE:
            return number(x >= y);
        default:
            trace.require(false, "unsupported comparison");
            return {};
        }
    }
    Word operation(const llvm::BinaryOperator& op) const {
        const auto lhs = value(op.getOperand(0)), rhs = value(op.getOperand(1));
        if (op.getType()->isIntegerTy(64) && op.getOpcode() == llvm::Instruction::Mul &&
            lhs.kind == Word::Length && rhs == number(1))
            return lhs;
        if (op.getType()->isIntegerTy(64) && op.getOpcode() == llvm::Instruction::Xor &&
            lhs.kind == Word::Address && rhs == number(UINT64_MAX))
            return {Word::Remaining};
        auto a = trace.integer(lhs), b = trace.integer(rhs);
        if (op.getOpcode() == llvm::Instruction::Or && op.getType()->isIntegerTy(1))
            return number(a | b);
        if (op.getOpcode() == llvm::Instruction::And && op.getType()->isIntegerTy(1))
            return number(a & b);
        trace.require(op.getOpcode() == llvm::Instruction::Add && op.getType()->isIntegerTy(32),
                      "unsupported status arithmetic");
        auto sum = int64_t(int32_t(a)) + int32_t(b);
        trace.require((!op.hasNoSignedWrap() || (sum >= INT32_MIN && sum <= INT32_MAX)) &&
                          (!op.hasNoUnsignedWrap() || a + b <= UINT32_MAX),
                      "poisoned status arithmetic");
        return number(uint32_t(sum));
    }
    Word call(const llvm::CallInst& inst) {
        auto* target = inst.getCalledFunction();
        trace.require(target && target->isDeclaration() && !inst.hasOperandBundles() &&
                          inst.getCallingConv() == llvm::CallingConv::C && !inst.isMustTailCall(),
                      "unknown call or calling convention");
        auto name = target->getName();
        if (name == "ebi_rt_v1_cell_store") {
            auto& claim = trace.claim;
            trace.require(claim.relation.cell && signature(*target, "pipp") && claim.matches(inst),
                          "changed cell descriptor or operation identity");
            auto slot = value(inst.getArgOperand(3));
            trace.require(allocated && slot == Word{Word::Field} &&
                              std::ranges::find(initialized, false) == initialized.end(),
                          "uninitialized or substituted cell image");
            std::array args{value(inst.getArgOperand(0)), value(inst.getArgOperand(1)),
                            Word{Word::Descriptor}, slot};
            return trace.call(name, args, fields);
        }
        trace.require((name == "ebi_rt_v1_drop" && signature(*target, "pi")) ||
                          (name == "ebi_rt_v1_write" && signature(*target, "piipi")),
                      "unverified helper " + name.str());
        std::vector<Word> args;
        for (auto& arg : inst.args())
            args.push_back(value(arg.get()));
        return trace.call(name, args);
    }

    void slot(const llvm::AllocaInst& alloc) {
        auto* array = llvm::dyn_cast<llvm::ArrayType>(alloc.getAllocatedType());
        const auto count = trace.claim.offsets.size();
        trace.require(trace.claim.relation.cell && !allocated && alloc.isStaticAlloca() &&
                          !alloc.isArrayAllocation() && alloc.getAddressSpace() == 0 &&
                          alloc.getAlign() == llvm::Align(trace.claim.alignment) && array &&
                          array->getNumElements() == std::max<uint64_t>(trace.claim.bytes, 1) &&
                          array->getElementType()->isIntegerTy(8),
                      "unverified cell image");
        allocated = true;
        fields.resize(count);
        initialized.resize(count);
        values[&alloc] = {Word::Field};
    }

    Word address(const llvm::GetElementPtrInst& inst) const {
        auto ptr = value(inst.getPointerOperand());
        trace.require((ptr.kind == Word::Field || ptr.kind == Word::Record) &&
                          inst.getPointerAddressSpace() == 0 && inst.isInBounds(),
                      "unverified address");
        auto& layout = fn.getDataLayout();
        llvm::APInt delta(64, 0);
        // Both pointers use the declared native offsets. Recover the byte
        // displacement for typed or byte GEPs, rejecting wrapped indices.
        const uint64_t extent = trace.claim.bytes;
        for (auto& operand : inst.indices()) {
            auto* index = llvm::dyn_cast<llvm::ConstantInt>(operand.get());
            trace.require(index && index->getBitWidth() <= 64 && !index->isNegative() &&
                              index->getZExtValue() <= extent,
                          "unverified field index");
        }
        trace.require(layout.getIndexSizeInBits(0) == 64 &&
                          inst.accumulateConstantOffset(layout, delta) && ptr.value <= extent &&
                          delta.getZExtValue() <= extent - ptr.value,
                      "invalid field address");
        ptr.value += delta.getZExtValue();
        return ptr;
    }

    Word load(const llvm::LoadInst& inst) const {
        auto* type = inst.getType();
        trace.require(inst.isSimple() && inst.getAlign() == llvm::Align(1) &&
                          (type->isIntegerTy(8) || type->isIntegerTy(16) || type->isIntegerTy(32) ||
                           type->isIntegerTy(64)),
                      "unverified record load");
        return trace.load(value(inst.getPointerOperand()), 0, type->getIntegerBitWidth());
    }

    void store(const llvm::StoreInst& inst) {
        auto address = value(inst.getPointerOperand()), data = value(inst.getValueOperand());
        if (address.kind == Word::Field) {
            const auto& offsets = trace.claim.offsets;
            auto pos = std::ranges::lower_bound(offsets, address.value);
            auto* type = inst.getValueOperand()->getType();
            trace.require(allocated && pos != offsets.end() && *pos == address.value &&
                              !trace.wrote && inst.isSimple() && type->isIntegerTy() &&
                              inst.getAlign().value() <= trace.claim.alignment &&
                              address.value % inst.getAlign().value() == 0,
                          "changed field initialization");
            const auto bits = type->getIntegerBitWidth();
            auto index = size_t(pos - offsets.begin());
            if (data.kind == Word::Packed) {
                trace.require(data.index == index && data.value == bits, "changed merged fields");
            } else {
                trace.require(bits == trace.claim.write.bits(index), "changed field width");
            }
            for (unsigned written = 0; written < bits; ++index) {
                trace.require(index < fields.size() && !initialized[index] &&
                                  offsets[index] == address.value + written / 8 &&
                                  trace.claim.write.bits(index) <= bits - written,
                              "overlapping field or padding in store");
                fields[index] = data.kind == Word::Packed ? trace.scalar(index) : data;
                initialized[index] = true;
                written += trace.claim.write.bits(index);
            }
            return;
        }
        trace.require(inst.isSimple() && inst.getAlign() == llvm::Align(1) &&
                          inst.getValueOperand()->getType()->isIntegerTy(64),
                      "invalid store");
        trace.store(address, data);
    }

public:
    Path(Trace state, const llvm::Function& function,
         std::set<const llvm::BasicBlock*>& reachedBlocks)
        : trace(std::move(state)), fn(function), reached(reachedBlocks) {}

    void run() {
        auto args = trace.arguments();
        for (auto& arg : fn.args())
            values[&arg] = args[arg.getArgNo()];
        const llvm::BasicBlock* previous{};
        auto* block = &fn.getEntryBlock();
        std::set<const llvm::BasicBlock*> seen;
        for (;;) {
            trace.where = "IR block " + block->getName().str();
            trace.require(seen.insert(block).second, "loop on update path");
            reached.insert(block);
            const llvm::BasicBlock* next{};
            for (auto& inst : *block) {
                if (auto* alloc = llvm::dyn_cast<llvm::AllocaInst>(&inst))
                    slot(*alloc);
                else if (auto* index = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst))
                    values[index] = address(*index);
                else if (auto* read = llvm::dyn_cast<llvm::LoadInst>(&inst))
                    values[read] = load(*read);
                else if (auto* ptr = llvm::dyn_cast<llvm::PtrToIntInst>(&inst)) {
                    trace.require(trace.range && ptr->getType()->isIntegerTy(64) &&
                                      value(ptr->getOperand(0)).kind == Word::Data,
                                  "invalid binary address");
                    values[ptr] = {Word::Address};
                } else if (auto* ext = llvm::dyn_cast<llvm::ZExtInst>(&inst)) {
                    auto input = value(ext->getOperand(0));
                    trace.require(input.kind == Word::Scalar && input.value == 8 && !ext->hasNonNeg() &&
                                      ext->getSrcTy()->isIntegerTy(8) &&
                                      ext->getDestTy()->isIntegerTy(32),
                                  "changed scalar extension");
                    values[ext] = input;
                } else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
                    trace.require(previous && phi->getBasicBlockIndex(previous) >= 0,
                                  "missing incoming value");
                    values[phi] = value(phi->getIncomingValueForBlock(previous));
                } else if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(&inst))
                    values[cmp] = compare(*cmp);
                else if (auto* op = llvm::dyn_cast<llvm::BinaryOperator>(&inst))
                    values[op] = operation(*op);
                else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(&inst))
                    values[select] =
                        value(condition(select->getCondition()) ? select->getTrueValue()
                                                                : select->getFalseValue());
                else if (auto* br = llvm::dyn_cast<llvm::BranchInst>(&inst))
                    next = br->getSuccessor(br->isConditional() && !condition(br->getCondition()));
                else if (auto* invoke = llvm::dyn_cast<llvm::CallInst>(&inst))
                    values[invoke] = call(*invoke);
                else if (auto* write = llvm::dyn_cast<llvm::StoreInst>(&inst))
                    store(*write);
                else if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
                    trace.finish(value(ret->getReturnValue()));
                    return;
                } else
                    trace.require(false,
                                  "unsupported operation " + std::string(inst.getOpcodeName()));
            }
            trace.require(next, "missing branch");
            previous = block;
            block = next;
        }
    }
};
} // namespace
} // namespace update

void auditUpdates(const RuntimeProgram& program, const llvm::Module& ir) {
    for (auto& claim : update::claims(program)) {
        auto* fn = ir.getFunction(claim.name());
        std::string shape = claim.relation.input ? "pppii" : "ppipi";
        if (claim.write.offsetInput)
            shape = "ppiipi";
        if (claim.relation.cell) {
            shape = "ppii";
            shape[2 + claim.write.data] = claim.write.record() ? 'p' :
                                                    claim.write.bits(0) == 8 ? 'b' : 'w';
        }
        claim.require(fn && !fn->isDeclaration() && update::signature(*fn, shape),
                      "missing IR or invalid parameter ABI");
        std::set<const llvm::BasicBlock*> reached;
        update::eachExit(claim, fn->hasExternalLinkage(), [&](update::Trace trace) {
            update::Path(std::move(trace), *fn, reached).run();
        });
        for (auto& block : *fn)
            claim.require(
                reached.contains(&block) ||
                    (block.size() == 1 && llvm::isa<llvm::UnreachableInst>(block.front())),
                "unaccounted IR path " + block.getName().str());
    }
}
} // namespace ebi::aot
