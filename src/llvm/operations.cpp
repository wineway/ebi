#include "../runtime/ebi_runtime.h"
#include "ebi/numbers.hpp"
#include "emitter.hpp"
#include "integer_division.hpp"
#include "runtime_visit.hpp"

#include <algorithm>

namespace ebi::aot {
Value Emitter::constant(const std::string& text, const Loc& loc) {
    mpz_class number(text, 10);
    auto magnitude = mpz_sizeinbase(number.get_mpz_t(), 2);
    if (magnitude > 1024)
        reject(loc, "integer literal exceeds the prototype's SSA limit");
    auto width = static_cast<unsigned>(magnitude) + (number < 0);
    Value result{Value::Int, b.getInt(llvm::APInt(width, text, 10)), number < 0};
    result.integerFacts = integer(number);
    return result;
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
        else if (op == "/") {
            // Ordered comparison rejects either sign of zero. Keep the
            // declared precision throughout, including for subnormal results.
            auto* zero = llvm::ConstantFP::get(rhs.data->getType(), 0.0);
            require(b.CreateFCmpONE(rhs.data, zero), BadArithmetic);
            result = b.CreateFDiv(lhs.data, rhs.data);
        } else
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
    // Widen before signed division so that signed minimum / -1 is defined.
    unsigned width = op == "*" ? lhs.width() + rhs.width() : common + 1;
    bool division = op == "div" || op == "rem";
    bool wide = division && width > 128;
    if (wide) {
        // Both magnitudes are bounded by |lhs|. Only a negative divisor can
        // make the quotient need an extra bit. A remainder always fits lhs.
        bool extra = op == "div" && rhs.negative;
        width = lhs.width() + extra;
        sign = lhs.negative || extra;
    }
    if (width > Value::maxIntegerWidth)
        reject(loc, "arithmetic expression exceeds the prototype's SSA limit");
    // The direct path uses a common widened type. Wide division instead
    // computes magnitudes from the original operands, at their own widths.
    auto* left = wide ? lhs.data : extend(lhs, width);
    auto* right = wide ? rhs.data : extend(rhs, width);
    // The operation computes its exact result at the widened SSA width.
    // Reuse the checker's interval arithmetic on this pair of operands.
    // A possibly failing operation still checks its own preconditions.
    auto computed = [&](V* data) {
        Value value{Value::Int, data, sign};
        if (lhs.integerFacts && rhs.integerFacts)
            value.integerFacts = integerResult(op, lhs.integerFacts, rhs.integerFacts);
        return value;
    };
    if (division) {
        require(b.CreateIsNotNull(right), BadArithmetic);
        // Keep the unreachable continuation of a literal zero free of poison.
        if (auto* d = llvm::dyn_cast<llvm::ConstantInt>(right); d && d->isZero())
            return {Value::Int, b.getIntN(width, 0), sign};
        if (wide)
            return computed(wideDivision(b, lhs, rhs, op == "div", width, 128));
    }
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
    else if (op == "div")
        result = sign ? b.CreateSDiv(left, right) : b.CreateUDiv(left, right);
    else if (op == "rem")
        result = sign ? b.CreateSRem(left, right) : b.CreateURem(left, right);
    else
        reject(loc, "unsupported integer operation " + op);
    return computed(result);
}

namespace {
V* doubleValue(llvm::IRBuilder<>& b, V* x) {
    return x->getType()->isFloatTy() ? b.CreateFPExt(x, b.getDoubleTy()) : x;
}
} // namespace

V* Emitter::compare(const std::string& op, const Value& lhs, const Value& rhs, const Loc& loc) {
    bool eq = op == "=:=" || op == "==";
    bool ne = op == "=/=" || op == "/=";
    if (variantLayouts && (eq || ne)) {
        auto logical = [](const Value& x) {
            return x.kind == Value::Variant || x.kind == Value::Result;
        };
        if (logical(lhs) || logical(rhs)) {
            const auto& item = logical(lhs) ? lhs : rhs;
            const auto& other = logical(lhs) ? rhs : lhs;
            if (item.kind == Value::Result &&
                (item.fields.empty() || llvm::isa<llvm::ConstantInt>(item.data)))
                return compare(op, logicalTuple(item, loc), other, loc);
            // Compare only the active alternative. In particular, a failed
            // Result does not compare a synthetic or stale success payload.
            auto* done = block("compare.join");
            auto* before = b.GetInsertBlock();
            b.SetInsertPoint(done);
            auto* value = b.CreatePHI(b.getInt1Ty(), 2, "compare.equal");
            auto arm = [&](Block* entry, const Value& option) {
                b.SetInsertPoint(entry);
                auto* result = compare(op, option, other, loc);
                value->addIncoming(result, b.GetInsertBlock());
                b.CreateBr(done);
            };
            b.SetInsertPoint(before);
            if (item.kind == Value::Result) {
                auto* success = block("compare.ok");
                auto* failure = block("compare.error");
                b.CreateCondBr(b.CreateIsNull(item.data), success, failure);
                arm(success, {Value::Aggregate, nullptr, false, nullptr, {},
                              {atomValue("ok"), item.fields.front()}});
                arm(failure, {Value::Aggregate, nullptr, false, nullptr, {},
                              {atomValue("error"), {Value::Atom, item.data}}});
            } else {
                auto* invalid = block("compare.invalid");
                auto* dispatch = b.CreateSwitch(item.data, invalid, item.fields.size());
                failBlock(invalid, b.getInt32(NoMatch));
                for (size_t i = 0; i < item.fields.size(); ++i) {
                    auto* entry = block("compare.arm");
                    dispatch->addCase(b.getInt32(i), entry);
                    arm(entry, item.fields[i]);
                }
            }
            b.SetInsertPoint(done);
            return value;
        }
        if (lhs.kind == Value::Aggregate && rhs.kind == Value::Aggregate) {
            if (lhs.fields.size() != rhs.fields.size())
                return b.getInt1(ne);
            V* same = b.getTrue();
            for (size_t i = 0; i < lhs.fields.size(); ++i) {
                auto* field = compare(op == "=:=" || op == "=/=" ? "=:=" : "==",
                                      lhs.fields[i], rhs.fields[i], loc);
                same = b.CreateAnd(same, field);
            }
            return eq ? same : b.CreateNot(same);
        }
    }
    // Only two numeric operands need the active numeric format. A number
    // and an atom, for example, use the ordinary distinct-kind rule below.
    if (lhs.kind == Value::Numeric || rhs.kind == Value::Numeric) {
        auto other = lhs.kind == Value::Numeric ? rhs.kind : lhs.kind;
        if (other == Value::Int || other == Value::Float || other == Value::Numeric)
            return compareNumeric(op, lhs, rhs, loc);
    }
    if (lhs.kind != rhs.kind) {
        if ((eq || ne) && (lhs.kind == Value::Atom || lhs.kind == Value::Bool) &&
            (rhs.kind == Value::Atom || rhs.kind == Value::Bool)) {
            auto* left = atomCode(lhs, loc);
            auto* right = atomCode(rhs, loc);
            return eq ? b.CreateICmpEQ(left, right) : b.CreateICmpNE(left, right);
        }
        if (op == "=:=" || op == "=/=")
            return b.getInt1(ne);
        if ((lhs.kind == Value::Int && rhs.kind == Value::Float) ||
            (lhs.kind == Value::Float && rhs.kind == Value::Int))
            reject(loc, "implicit integer/float comparison reached LLVM");
        if (eq || ne)
            return b.getInt1(ne);
        reject(loc, "unsupported mixed comparison");
    }
    if (lhs.kind == Value::Bool || lhs.kind == Value::Atom || lhs.kind == Value::Process) {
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
    } else if (lhs.kind == Value::Float) {
        if (lhs.data->getType() != rhs.data->getType()) {
            if (op != "=:=" && op != "=/=")
                reject(loc, "implicit float widening reached LLVM");
            return compare(op, {Value::Float, doubleValue(b, lhs.data)},
                           {Value::Float, doubleValue(b, rhs.data)}, loc);
        }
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

Normal Emitter::operation(const RuntimeNode& node, Env& env) {
    auto& op = node->text;
    auto& loc = node->loc;
    if (node->op == Op::BinaryOp && op == "!") {
        const auto& destination = node->args.at(0);
        const auto& message = node->args.at(1);
        // Only the unshadowed primitive denotes this process. A function
        // named self can have its own effects and return a different pid.
        const bool self = selfPrimitive(*destination);
        if (!runtimeContext || inGuard || (!self && !processes))
            reject(destination->loc, "native send requires self() as the destination");
        if (message->op != Op::Atom || message->text.find('\0') != std::string::npos)
            reject(message->loc, "native send requires a literal atom without NUL");
        auto* spelling = b.CreateGlobalString(message->text, "mail.atom");
        V* status{};
        if (self) {
            status = runtimeCall("send_atom", {runtimeContext, spelling});
        } else {
            auto pid = expression(destination, env);
            if (!pid)
                return {};
            if (pid->kind != Value::Process)
                reject(destination->loc, "native process send requires a PID");
            status = runtimeCall("send_pid", {runtimeContext, pid->data, spelling});
            processCalls.push_back(llvm::json::Object{{"operation", "send"},
                                                       {"source", loc.str()},
                                                       {"value_id", node->valueId},
                                                       {"atom", message->text}});
        }
        propagate(processStatus(status), false);
        return atomValue(message->text);
    }
    const bool shortCircuit = op == "andalso" || op == "orelse";
    auto leftValue = expression(node->args[0], env);
    if (!leftValue)
        return {};
    auto& lhs = *leftValue;
    if (node->op == Op::Unary) {
        if (op == "+")
            return lhs;
        if (op == "not" && lhs.kind == Value::Bool)
            return Value{Value::Bool, b.CreateNot(lhs.data)};
        if (op == "-" && lhs.kind == Value::Int)
            return arithmetic("-", constant("0", loc), lhs, loc);
        if (op == "-" && lhs.kind == Value::Float)
            return Value{Value::Float, b.CreateFNeg(lhs.data)};
        reject(loc, "unsupported unary operator " + op);
    }
    if (shortCircuit) {
        if (lhs.kind != Value::Bool)
            reject(loc, "expected a boolean condition");
        auto* left = b.GetInsertBlock();
        auto* right = block("rhs");
        auto* join = block("join");
        bool conjunction = op == "andalso";
        b.CreateCondBr(lhs.data, conjunction ? right : join, conjunction ? join : right);
        b.SetInsertPoint(right);
        auto branchEnv = env;
        auto incoming = owners;
        auto rhs = expression(node->args[1], branchEnv);
        if (!rhs) {
            owners = std::move(incoming);
            b.SetInsertPoint(join);
            return Value{Value::Bool, b.getInt1(!conjunction)};
        }
        if (owners != incoming)
            reject(loc, "short-circuit paths have different outstanding resource cleanups");
        if (rhs->kind != Value::Bool)
            reject(loc, "expected a boolean result");
        auto* end = b.GetInsertBlock();
        b.CreateBr(join);
        b.SetInsertPoint(join);
        auto* phi = b.CreatePHI(b.getInt1Ty(), 2);
        phi->addIncoming(b.getInt1(!conjunction), left);
        phi->addIncoming(rhs->data, end);
        return Value{Value::Bool, phi};
    }
    auto rightValue = expression(node->args[1], env);
    if (!rightValue)
        return {};
    auto& rhs = *rightValue;
    // Both operands completed. A divisor narrowed to zero has no normal
    // edge in the checked flow graph, so a continuation may have no
    // bindings for this arm. Raise before constructing a fictitious join.
    if ((op == "div" || op == "rem") && rhs.kind == Value::Int) {
        auto* known = llvm::dyn_cast<llvm::ConstantInt>(rhs.data);
        if ((known && known->isZero()) || (node->type && node->type->kind == K::Bottom)) {
            stop(b.getInt32(BadArithmetic));
            return {};
        }
    }
    if (op == "=:=" || op == "==" || op == "=/=" || op == "/=" || op == "<" || op == ">" ||
        op == "=<" || op == ">=")
        return Value{Value::Bool, compare(op, lhs, rhs, loc)};
    if (lhs.kind == Value::Bool && rhs.kind == Value::Bool) {
        if (op == "and")
            return Value{Value::Bool, b.CreateAnd(lhs.data, rhs.data)};
        if (op == "or")
            return Value{Value::Bool, b.CreateOr(lhs.data, rhs.data)};
        if (op == "xor")
            return Value{Value::Bool, b.CreateXor(lhs.data, rhs.data)};
    }
    return arithmetic(op, lhs, rhs, loc);
}

Value Emitter::cast(const RuntimeNode& node, const Value& value) {
    if (value.kind == Value::Numeric)
        return castNumeric(node, value);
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
        return Value::ok(status(valid), unpack(type, data, nullptr, node->loc));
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

Value Emitter::bufferSlice(const RuntimeNode& node, const Value& data, V* valid, V* index, V* size,
                           V* storedByte) {
    // The runtime checks the allocation (including its generation and the
    // initialization of every byte). A subview must also fit its parent,
    // even where the backing buffer has more initialized data available.
    // Only a subview needs its absolute offset after the call. Its index
    // was already guarded against overflow by the parent bounds check.
    auto* start = size && data.offset ? b.CreateAdd(data.offset, index) : index;
    auto* byte = size ? nullptr : temporary(b.getInt8Ty());
    if (byte && !storedByte)
        b.CreateStore(b.getInt8(0), byte);
    auto* before = b.GetInsertBlock();
    auto* invoke = block("slice.call");
    auto* done = block("slice.result");
    b.CreateCondBr(valid, invoke, done);
    b.SetInsertPoint(invoke);
    V* raw;
    if (size) {
        raw = runtimeCall("check_range", {runtimeContext, data.data, start, size});
    } else {
        // Never form a backing position from an invalid relative index.
        auto* absolute = b.CreateAdd(data.offset, index);
        if (storedByte) {
            b.CreateStore(storedByte, byte);
            raw = runtimeCall("write", {runtimeContext, data.data, absolute, byte, b.getInt64(1)});
        } else
            raw = runtimeCall("load_u8", {byte, runtimeContext, data.data, absolute});
    }
    b.CreateBr(done);
    b.SetInsertPoint(done);
    auto* code = b.CreatePHI(b.getInt32Ty(), 2);
    code->addIncoming(b.getInt32(EBI_RT_BOUNDS), before);
    code->addIncoming(raw, invoke);
    if (storedByte)
        return {Value::Command, resourceStatus(code, false, true)};
    const bool writable = node->text == "checked_sub_mut";
    const bool checked = writable || node->text == "checked_sub" || node->text == "at";
    auto* status = resourceStatus(code, false, checked);
    auto result = size ? Value::bufferView(data.data, start, size, writable)
                       : Value{Value::Int, b.CreateLoad(b.getInt8Ty(), byte)};
    return checked ? Value::ok(status, result) : result;
}

Value Emitter::collection(const RuntimeNode& node, const Values& args) {
    const auto& data = args.at(0);
    const auto& name = node->text;
    const bool writable = name == "checked_sub_mut";
    const bool store = name == "put";
    const bool sub = writable || name == "checked_sub" || name == "sub";
    const bool root = data.kind == Value::Buffer && (name == "checked_sub" || writable);
    if (!root && data.kind != Value::BufferView && data.kind != Value::View)
        reject(node->loc, "requires a live input view for " + node->module + ":" + name);
    if ((store || writable) &&
        (node->module != "ebi_slice" || (!root && data.kind != Value::BufferView) ||
         !data.writableBytes || args.size() != 3 || inGuard))
        reject(node->loc, "requires an exclusive checked byte view for " + name);
    if (name == "length")
        return {Value::Int, data.length};
    if (name != "at" && name != "get" && !sub && !store)
        reject(node->loc, "unsupported view operation " + name);
    auto& offset = args.at(1);
    auto inRange = [&](const Value& n, V* length, bool allowEnd) {
        if (n.kind != Value::Int)
            reject(node->loc, "requires an integer subscript");
        auto* nonnegative = compare(">=", n, constant("0", node->loc), node->loc);
        auto* valid = compare(allowEnd ? "=<" : "<", n, {Value::Int, length}, node->loc);
        return b.CreateAnd(nonnegative, valid);
    };
    // A buffer's actual extent is private to the runtime. Check that the
    // interval is representable first, before narrowing either operand.
    auto* extent = root ? b.getInt64(UINT64_MAX) : data.length;
    V* valid = inRange(offset, extent, sub);
    auto* index = extend(offset, 64);
    V* size{};
    V* storedByte{};
    if (sub) {
        auto& count = args.at(2);
        // Do not subtract an invalid offset or form an out-of-bounds pointer.
        auto* safe = b.CreateSelect(valid, index, b.getInt64(0));
        valid = b.CreateAnd(valid, inRange(count, b.CreateSub(extent, safe), true));
        index = b.CreateSelect(valid, index, b.getInt64(0));
        size = b.CreateSelect(valid, extend(count, 64), b.getInt64(0));
    } else if (store) {
        const auto& byte = args.at(2);
        require(fits(byte, range(0, 255), node->loc), BadArgument);
        storedByte = extend(byte, 8);
    }
    if (root || data.kind == Value::BufferView)
        return bufferSlice(node, data, valid, index, size, storedByte);
    auto& element = data.type->args.back();
    auto* cell = storage(element, node->loc);
    if (sub) {
        auto* ptr = b.CreateGEP(cell, data.data, index);
        auto slice = Value{Value::View, ptr, false, size, ty(K::Name, "slice", {element}, "ebi")};
        slice.localSequence = data.localSequence;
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
