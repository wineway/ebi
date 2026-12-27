#include "../runtime/ebi_runtime.h"
#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {
Value Emitter::constant(const std::string& text, const Loc& loc) {
    mpz_class number(text, 10);
    auto magnitude = mpz_sizeinbase(number.get_mpz_t(), 2);
    if (magnitude > 1024)
        reject(loc, "integer literal exceeds the prototype's SSA limit");
    auto width = static_cast<unsigned>(magnitude) + (number < 0);
    return {Value::Int, b.getInt(llvm::APInt(width, text, 10)), number < 0};
}

V* Emitter::extend(const Value& value, unsigned width) {
    return b.CreateIntCast(value.data, b.getIntNTy(width), value.negative);
}

Value Emitter::arithmetic(const std::string& op, const Value& lhs, const Value& rhs,
                          const Loc& loc) {
    if (lhs.kind == Value::Float && rhs.kind == Value::Float) {
        if (lhs.data->getType() != rhs.data->getType())
            reject(loc, "requires explicit conversions between floating formats");
        V* result{};
        if (op == "+")
            result = b.CreateFAdd(lhs.data, rhs.data);
        else if (op == "-")
            result = b.CreateFSub(lhs.data, rhs.data);
        else if (op == "*")
            result = b.CreateFMul(lhs.data, rhs.data);
        else
            reject(loc, "unsupported floating operation " + op);
        // No contract/reassoc flags. Check every rounding point independently.
        require(finite(result), BadArithmetic);
        return {Value::Float, result};
    }
    if (lhs.kind != Value::Int || rhs.kind != Value::Int)
        reject(loc, "requires integer operands for " + op);
    bool sign = lhs.negative || rhs.negative || op == "-";
    auto common =
        std::max(lhs.width() + (sign && !lhs.negative), rhs.width() + (sign && !rhs.negative));
    // Exact SSA widths include the carry, sign and full product. Truncation
    // occurs only after a checked conversion or a proven-safe storage check.
    unsigned width = op == "*" ? lhs.width() + rhs.width() : common + 1;
    if (width > 2048)
        reject(loc, "arithmetic expression exceeds the prototype's SSA limit");
    auto* left = extend(lhs, width);
    auto* right = extend(rhs, width);
    V* result{};
    if (op == "+")
        result = b.CreateAdd(left, right);
    else if (op == "-")
        result = b.CreateSub(left, right);
    else if (op == "*")
        result = b.CreateMul(left, right);
    else if (op == "band")
        result = b.CreateAnd(left, right);
    else if (op == "bor")
        result = b.CreateOr(left, right);
    else if (op == "bxor")
        result = b.CreateXor(left, right);
    else if (op == "div" || op == "rem") {
        if (width > 128)
            reject(loc, "division needs wider than 128 bits");
        require(b.CreateIsNotNull(right), BadArithmetic);
        if (op == "div")
            result = sign ? b.CreateSDiv(left, right) : b.CreateUDiv(left, right);
        else
            result = sign ? b.CreateSRem(left, right) : b.CreateURem(left, right);
    } else
        reject(loc, "unsupported integer operation " + op);
    return {Value::Int, result, sign};
}

V* Emitter::compare(const std::string& op, const Value& lhs, const Value& rhs, const Loc& loc) {
    bool eq = op == "=:=" || op == "==";
    bool ne = op == "=/=" || op == "/=";
    if (lhs.kind != rhs.kind) {
        auto numeric = [](const Value& x) {
            return x.kind == Value::Int || x.kind == Value::Float;
        };
        if (op == "=:=" || op == "=/=" || ((eq || ne) && !(numeric(lhs) && numeric(rhs))))
            return b.getInt1(ne);
        reject(loc, "unsupported mixed comparison");
    }
    if (lhs.kind == Value::Bool || lhs.kind == Value::Atom) {
        if (eq)
            return b.CreateICmpEQ(lhs.data, rhs.data);
        if (ne)
            return b.CreateICmpNE(lhs.data, rhs.data);
    } else if (lhs.kind == Value::Int) {
        bool sign = lhs.negative || rhs.negative;
        auto width =
            std::max(lhs.width() + (sign && !lhs.negative), rhs.width() + (sign && !rhs.negative));
        auto* x = extend(lhs, width);
        auto* y = extend(rhs, width);
        if (eq)
            return b.CreateICmpEQ(x, y);
        if (ne)
            return b.CreateICmpNE(x, y);
        if (op == "<")
            return sign ? b.CreateICmpSLT(x, y) : b.CreateICmpULT(x, y);
        if (op == "=<")
            return sign ? b.CreateICmpSLE(x, y) : b.CreateICmpULE(x, y);
        if (op == ">")
            return sign ? b.CreateICmpSGT(x, y) : b.CreateICmpUGT(x, y);
        if (op == ">=")
            return sign ? b.CreateICmpSGE(x, y) : b.CreateICmpUGE(x, y);
    } else if (lhs.kind == Value::Float && lhs.data->getType() == rhs.data->getType()) {
        // Strict term equality distinguishes signed zeros. All inputs and
        // arithmetic results are finite, so bit equality is exact here.
        if (op == "=:=" || op == "=/=") {
            auto* bits = lhs.data->getType()->isFloatTy() ? b.getInt32Ty() : b.getInt64Ty();
            auto* x = b.CreateBitCast(lhs.data, bits);
            auto* y = b.CreateBitCast(rhs.data, bits);
            return eq ? b.CreateICmpEQ(x, y) : b.CreateICmpNE(x, y);
        }
        if (eq)
            return b.CreateFCmpOEQ(lhs.data, rhs.data);
        if (ne)
            return b.CreateFCmpONE(lhs.data, rhs.data);
        if (op == "<")
            return b.CreateFCmpOLT(lhs.data, rhs.data);
        if (op == "=<")
            return b.CreateFCmpOLE(lhs.data, rhs.data);
        if (op == ">")
            return b.CreateFCmpOGT(lhs.data, rhs.data);
        if (op == ">=")
            return b.CreateFCmpOGE(lhs.data, rhs.data);
    }
    reject(loc, "unsupported comparison " + op);
}

Value Emitter::operation(const RuntimeNode& node, Env& env) {
    auto& op = node->text;
    auto& loc = node->loc;
    auto lhs = expression(node->args[0], env);
    if (node->op == Op::Unary) {
        if (op == "+")
            return lhs;
        if (op == "not" && lhs.kind == Value::Bool)
            return {Value::Bool, b.CreateNot(lhs.data)};
        if (op == "-" && lhs.kind == Value::Int)
            return arithmetic("-", constant("0", loc), lhs, loc);
        if (op == "-" && lhs.kind == Value::Float)
            return {Value::Float, b.CreateFNeg(lhs.data)};
        reject(loc, "unsupported unary operator " + op);
    }
    if (op == "andalso" || op == "orelse") {
        if (lhs.kind != Value::Bool)
            reject(loc, "expected a boolean condition");
        auto* left = b.GetInsertBlock();
        auto* right = block("rhs");
        auto* join = block("join");
        bool conjunction = op == "andalso";
        b.CreateCondBr(lhs.data, conjunction ? right : join, conjunction ? join : right);
        b.SetInsertPoint(right);
        auto branchEnv = env;
        auto rhs = expression(node->args[1], branchEnv);
        if (rhs.kind != Value::Bool)
            reject(loc, "expected a boolean result");
        auto* end = b.GetInsertBlock();
        b.CreateBr(join);
        b.SetInsertPoint(join);
        auto* phi = b.CreatePHI(b.getInt1Ty(), 2);
        phi->addIncoming(b.getInt1(!conjunction), left);
        phi->addIncoming(rhs.data, end);
        return {Value::Bool, phi};
    }
    auto rhs = expression(node->args[1], env);
    if (op == "=:=" || op == "==" || op == "=/=" || op == "/=" || op == "<" || op == ">" ||
        op == "=<" || op == ">=")
        return {Value::Bool, compare(op, lhs, rhs, loc)};
    if (lhs.kind == Value::Bool && rhs.kind == Value::Bool) {
        if (op == "and")
            return {Value::Bool, b.CreateAnd(lhs.data, rhs.data)};
        if (op == "or")
            return {Value::Bool, b.CreateOr(lhs.data, rhs.data)};
        if (op == "xor")
            return {Value::Bool, b.CreateXor(lhs.data, rhs.data)};
    }
    return arithmetic(op, lhs, rhs, loc);
}

Value Emitter::cast(const RuntimeNode& node, const Value& value) {
    bool tagged{};
    auto type = resultType(node->type, tagged, node->loc);
    auto* dest = storage(type, node->loc);
    auto status = [&](V* ok) {
        return b.CreateSelect(ok, b.getInt32(Success), b.getInt32(atomId("overflow")));
    };
    if (simpleInt(type) && value.kind == Value::Int) {
        // This exact conversion is dominated by a verified length bound.
        auto* valid =
            active && node.get() == active->conversion ? b.getTrue() : fits(value, type, node->loc);
        auto* data = b.CreateIntCast(value.data, dest, value.negative);
        return Value::ok(status(valid), {Value::Int, data, signedInt(type)});
    }
    if (type->kind == K::Float) {
        V* rounded{};
        if (value.kind == Value::Float)
            rounded = b.CreateFPCast(value.data, dest);
        else if (value.kind == Value::Int && value.width() <= 128)
            rounded = value.negative ? b.CreateSIToFP(value.data, dest)
                                     : b.CreateUIToFP(value.data, dest);
        else
            reject(node->loc, "cannot convert the source format to " + show(type));
        return Value::ok(status(finite(rounded)), {Value::Float, rounded});
    }
    reject(node->loc, "unsupported checked conversion");
}

Value Emitter::bufferSlice(const RuntimeNode& node, const Value& data, V* valid, V* index,
                           V* size) {
    // The runtime checks the allocation (including its generation and the
    // initialization of every byte). A subview must also fit its parent,
    // even where the backing buffer has more initialized data available.
    auto* absolute = data.offset ? b.CreateAdd(data.offset, index) : index;
    auto* byte = size ? nullptr : temporary(b.getInt8Ty());
    if (byte)
        b.CreateStore(b.getInt8(0), byte);
    auto* before = b.GetInsertBlock();
    auto* invoke = block("slice.call");
    auto* done = block("slice.result");
    b.CreateCondBr(valid, invoke, done);
    b.SetInsertPoint(invoke);
    auto* raw = size ? runtimeCall("check_range", {runtimeContext, data.data, absolute, size})
                     : runtimeCall("load_u8", {byte, runtimeContext, data.data, absolute});
    b.CreateBr(done);
    b.SetInsertPoint(done);
    auto* code = b.CreatePHI(b.getInt32Ty(), 2);
    code->addIncoming(b.getInt32(EBI_RT_BOUNDS), before);
    code->addIncoming(raw, invoke);
    const bool checked = node->text == "checked_sub" || node->text == "at";
    auto* status = resourceStatus(code, false, checked);
    auto result = size ? Value::bufferView(data.data, absolute, size)
                       : Value{Value::Int, b.CreateLoad(b.getInt8Ty(), byte)};
    return checked ? Value::ok(status, result) : result;
}

Value Emitter::collection(const RuntimeNode& node, const Values& args) {
    const auto& data = args.at(0);
    const auto& name = node->text;
    const bool root = data.kind == Value::Buffer && name == "checked_sub";
    if (!root && data.kind != Value::BufferView && data.kind != Value::View)
        reject(node->loc, "requires a live input view for " + node->module + ":" + name);
    if (name == "length")
        return {Value::Int, data.length};
    if (name != "at" && name != "get" && name != "checked_sub" && name != "sub")
        reject(node->loc, "unsupported view operation " + name);
    auto& offset = args.at(1);
    auto inRange = [&](const Value& n, V* length, bool allowEnd) {
        if (n.kind != Value::Int)
            reject(node->loc, "requires an integer subscript");
        auto* nonnegative = compare(">=", n, constant("0", node->loc), node->loc);
        auto* valid = compare(allowEnd ? "=<" : "<", n, {Value::Int, length}, node->loc);
        return b.CreateAnd(nonnegative, valid);
    };
    bool sub = args.size() == 3;
    // A buffer's actual extent is private to the runtime. Check that the
    // interval is representable first, before narrowing either operand.
    auto* extent = root ? b.getInt64(UINT64_MAX) : data.length;
    V* valid = inRange(offset, extent, sub);
    auto* index = extend(offset, 64);
    V* size{};
    if (sub) {
        auto& count = args.at(2);
        // Do not subtract an invalid offset or form an out-of-bounds pointer.
        auto* safe = b.CreateSelect(valid, index, b.getInt64(0));
        valid = b.CreateAnd(valid, inRange(count, b.CreateSub(extent, safe), true));
        index = b.CreateSelect(valid, index, b.getInt64(0));
        size = b.CreateSelect(valid, extend(count, 64), b.getInt64(0));
    }
    if (root || data.kind == Value::BufferView)
        return bufferSlice(node, data, valid, index, size);
    auto& element = data.type->args.back();
    auto* cell = storage(element, node->loc);
    if (sub) {
        auto* ptr = b.CreateGEP(cell, data.data, index);
        auto slice = Value{Value::View, ptr, false, size, ty(K::Name, "slice", {element}, "ebi")};
        if (name == "sub") {
            require(valid, BadArgument);
            return slice;
        }
        auto* status = b.CreateSelect(valid, b.getInt32(Success), b.getInt32(atomId("bounds")));
        return Value::ok(status, slice);
    }
    if (name == "get") {
        require(valid, BadArgument);
        auto* pointer = b.CreateGEP(cell, data.data, index);
        auto* loaded = b.CreateAlignedLoad(cell, pointer, llvm::Align(1));
        return unpack(element, loaded, nullptr, node->loc);
    }
    auto* before = b.GetInsertBlock();
    auto* read = block("load");
    auto* done = block("at");
    b.CreateCondBr(valid, read, done);
    b.SetInsertPoint(read);
    auto* pointer = b.CreateGEP(cell, data.data, index);
    auto* loaded = b.CreateAlignedLoad(cell, pointer, llvm::Align(1));
    b.CreateBr(done);
    b.SetInsertPoint(done);
    auto* phi = b.CreatePHI(cell, 2);
    phi->addIncoming(loaded, read);
    phi->addIncoming(llvm::Constant::getNullValue(cell), before);
    auto* status = b.CreateSelect(valid, b.getInt32(Success), b.getInt32(atomId("bounds")));
    return Value::ok(status, unpack(element, phi, nullptr, node->loc));
}
} // namespace ebi::aot
