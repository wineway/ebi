#include "integer_division.hpp"

#include "emitter.hpp"

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/InstIterator.h>

#include <algorithm>

namespace ebi::aot {
namespace {
// x86-64 can divide 64 bits directly. The ordinary object profile also
// accepts compiler-rt helpers up to 128 bits. Use a loop beyond that limit.
V* unsignedDivision(llvm::IRBuilder<>& b, V* x, V* y, bool quotient, unsigned directBits) {
    auto* type = x->getType();
    unsigned width = type->getIntegerBitWidth();
    auto* divisor = llvm::dyn_cast<llvm::ConstantInt>(y);
    if (width <= directBits || (divisor && llvm::isa<llvm::ConstantInt>(x)))
        return quotient ? b.CreateUDiv(x, y) : b.CreateURem(x, y);
    if (divisor && divisor->getValue().isPowerOf2()) {
        if (quotient)
            return b.CreateLShr(x, divisor->getValue().logBase2());
        return b.CreateAnd(x, divisor->getValue() - 1);
    }

    auto* entry = b.GetInsertBlock();
    auto* loop = Block::Create(b.getContext(), "div.loop", entry->getParent());
    auto* done = Block::Create(b.getContext(), "div.done", entry->getParent());
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    auto* bits = b.CreatePHI(type, 2);
    auto* partial = b.CreatePHI(type, 2);
    auto* count = b.CreatePHI(b.getInt32Ty(), 2);
    auto* zero = llvm::ConstantInt::get(type, 0);
    bits->addIncoming(x, entry);
    partial->addIncoming(zero, entry);
    count->addIncoming(b.getInt32(width), entry);

    // The prefix already read has at most width - 1 bits. Its remainder
    // fits after shifting in the next bit, and needs at most one subtraction.
    auto* bit = b.CreateLShr(bits, width - 1);
    auto* candidate = b.CreateOr(b.CreateShl(partial, 1), bit);
    auto* take = b.CreateICmpUGE(candidate, y);
    auto* remainder = b.CreateSub(candidate, b.CreateSelect(take, y, zero));
    // Store the quotient bits in the space vacated by the dividend.
    auto* next = b.CreateShl(bits, 1);
    if (quotient)
        next = b.CreateOr(next, b.CreateZExt(take, type));
    auto* remaining = b.CreateSub(count, b.getInt32(1));
    bits->addIncoming(next, loop);
    partial->addIncoming(remainder, loop);
    count->addIncoming(remaining, loop);
    b.CreateCondBr(b.CreateIsNull(remaining), done, loop);
    b.SetInsertPoint(done);
    return quotient ? next : remainder;
}
} // namespace

V* wideDivision(llvm::IRBuilder<>& b, const Value& lhs, const Value& rhs, bool quotient,
                unsigned resultWidth, unsigned directBits) {
    auto* type = b.getIntNTy(std::max(lhs.width(), rhs.width()));
    auto magnitude = [&](const Value& value, V* negative) {
        // Two's complement negation without nsw gives the exact unsigned
        // magnitude even for the most negative input.
        auto* bits = value.data;
        if (value.negative)
            bits = b.CreateSelect(negative, b.CreateNeg(bits), bits);
        return b.CreateZExt(bits, type);
    };
    auto* xNeg = lhs.negative ? b.CreateIsNeg(lhs.data) : b.getFalse();
    auto* yNeg = rhs.negative ? b.CreateIsNeg(rhs.data) : b.getFalse();
    auto* x = magnitude(lhs, xNeg);
    auto* y = magnitude(rhs, yNeg);
    auto* result = unsignedDivision(b, x, y, quotient, directBits);

    result = b.CreateZExtOrTrunc(result, b.getIntNTy(resultWidth));
    auto* negative = quotient ? b.CreateXor(xNeg, yNeg) : xNeg;
    if (auto* known = llvm::dyn_cast<llvm::ConstantInt>(negative); known && known->isZero())
        return result;
    return b.CreateSelect(negative, b.CreateNeg(result), result);
}

// Expand only the cloned LTO inputs. The ordinary objects retain their fast
// compiler-rt calls, and the linker's symbol checks need no extra imports.
void expandLtoDivisions(llvm::Module& module) {
    llvm::SmallVector<llvm::Instruction*> work;
    for (auto& function : module)
        for (auto& op : llvm::instructions(function))
            if (op.isIntDivRem() && op.getType()->isIntegerTy() &&
                op.getType()->getIntegerBitWidth() > 64)
                work.push_back(&op);

    for (auto* op : work) {
        auto code = op->getOpcode();
        bool sign = code == llvm::Instruction::SDiv || code == llvm::Instruction::SRem;
        bool quotient = code == llvm::Instruction::SDiv || code == llvm::Instruction::UDiv;
        // Recover input widths when the emitter widened a machine operation.
        auto input = [sign](V* v) -> Value {
            if (auto* cast = llvm::dyn_cast<llvm::ZExtInst>(v))
                return {Value::Int, cast->getOperand(0), false};
            if (auto* cast = llvm::dyn_cast<llvm::SExtInst>(v); sign && cast)
                return {Value::Int, cast->getOperand(0), true};
            if (auto* k = llvm::dyn_cast<llvm::ConstantInt>(v)) {
                const auto& n = k->getValue();
                if (n.isIntN(64) || (sign && n.isSignedIntN(64)))
                    return {Value::Int, llvm::ConstantInt::get(v->getContext(), n.trunc(64)),
                            sign && n.isNegative()};
            }
            return {Value::Int, v, sign};
        };
        auto* entry = op->getParent();
        auto* done = entry->splitBasicBlock(op->getIterator(), "div.continue");
        entry->getTerminator()->eraseFromParent();
        llvm::IRBuilder<> b(entry);
        auto* result = wideDivision(b, input(op->getOperand(0)), input(op->getOperand(1)), quotient,
                                    op->getType()->getIntegerBitWidth(), 64);
        b.CreateBr(done);
        op->replaceAllUsesWith(result);
        op->eraseFromParent();
    }
}
} // namespace ebi::aot
