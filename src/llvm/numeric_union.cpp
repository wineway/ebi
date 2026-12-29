#include "emitter.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace ebi::aot {
namespace {
// These indices are part of the native ABI. A subset keeps its original tags.
enum Format : unsigned { Integer, Binary64, Binary32 };
constexpr std::array formats{Integer, Binary64, Binary32};

unsigned mask(Format format) {
    return 1u << format;
}

unsigned numericFormats(const Ty& type) {
    if (!type || type->layout)
        return 0;
    if (simpleInt(type))
        return mask(Integer);
    if (type->kind == K::Float)
        return mask(type->name == "f32" ? Binary32 : Binary64);
    if (type->kind != K::Union)
        return 0;
    unsigned result{};
    for (const auto& arm : type->args) {
        auto bits = numericFormats(arm);
        if (!bits)
            return 0;
        result |= bits;
    }
    return result;
}

Format formatOf(const Value& scalar) {
    if (scalar.kind == Value::Int)
        return Integer;
    return scalar.data->getType()->isFloatTy() ? Binary32 : Binary64;
}

const Value* fieldOf(const Value& value, Format format) {
    if (value.kind != Value::Numeric)
        return formatOf(value) == format ? &value : nullptr;
    for (const auto& field : value.fields)
        if (formatOf(field) == format)
            return &field;
    return nullptr;
}
} // namespace

bool Emitter::numericUnion(const Ty& type) {
    return type && type->kind == K::Union && std::popcount(numericFormats(type)) > 1;
}

Emitter::NumericLayout Emitter::numericLayout(const Ty& type, const Loc& loc) {
    unsigned admitted = numericFormats(type);
    unsigned width = admitted & mask(Binary64) ? 64 : 32;
    T* integerType{};
    std::optional<IntegerStorage> integers;
    if (admitted & mask(Integer)) {
        Types arms;
        for (const auto& arm : type->args)
            if (integerDomain(arm))
                arms.push_back(arm);
        integers = integerStorage(ty(K::Union, {}, std::move(arms)), loc);
        integerType = b.getIntNTy(integers->width);
        width = std::max(width, integers->width);
    }
    auto* padding = llvm::ArrayType::get(b.getInt8Ty(), width / 8 - 1);
    auto* slot = llvm::StructType::get(context, {b.getIntNTy(width), b.getInt8Ty(), padding});
    return {slot, integerType, admitted, std::move(integers)};
}

void Emitter::describeNumeric(llvm::json::Object& info, const Ty& type, const Loc& loc) {
    auto layout = numericLayout(type, loc);
    auto width = layout.slot->getElementType(0)->getIntegerBitWidth();
    info["encoding"] = "numeric-union";
    info["passing"] = "tag and payload";
    info["payload_bits"] = width;
    info["payload_offset"] = 0;
    info["tag_bits"] = 8;
    info["tag_offset"] = width / 8;
    llvm::json::Array alternatives;
    for (auto format : formats) {
        if (!(layout.formats & mask(format)))
            continue;
        llvm::json::Array domains;
        for (const auto& arm : type->args)
            if (numericFormats(arm) == mask(format))
                domains.push_back(show(arm));
        llvm::json::Object entry{{"tag", unsigned(format)}, {"domains", std::move(domains)}};
        if (format == Integer) {
            entry["kind"] = "integer";
            entry["bits"] = layout.integer->getIntegerBitWidth();
            entry["signed"] = layout.integers->isSigned;
        } else {
            entry["kind"] = format == Binary32 ? "binary32" : "binary64";
            entry["bits"] = format == Binary32 ? 32 : 64;
        }
        alternatives.push_back(std::move(entry));
    }
    info["alternatives"] = std::move(alternatives);
}

Emitter::EncodedNumeric Emitter::encodeNumeric(const Value& value, const Ty& type, const Loc& loc) {
    if (value.kind != Value::Numeric && value.kind != Value::Int && value.kind != Value::Float)
        reject(loc, "expected a numeric alternative for " + show(type));
    auto layout = numericLayout(type, loc);
    auto* word = layout.slot->getElementType(0);
    auto* tag = value.kind == Value::Numeric ? value.data : b.getInt8(formatOf(value));
    V* bits = llvm::Constant::getNullValue(word);
    for (auto format : formats) {
        auto* field = fieldOf(value, format);
        if (!field)
            continue;
        if (!(layout.formats & mask(format)))
            reject(loc, "cannot preserve the numeric format in " + show(type));
        auto* selected = b.CreateICmpEQ(tag, b.getInt8(format));
        V* raw;
        if (format == Integer) {
            auto* valid = fitsStorage(*field, *layout.integers, field->integerFacts);
            if (valid != b.getTrue())
                require(b.CreateSelect(selected, valid, b.getTrue()), IntegerLimit);
            raw = b.CreateIntCast(field->data, layout.integer, field->negative);
        } else {
            raw =
                b.CreateBitCast(field->data, format == Binary32 ? b.getInt32Ty() : b.getInt64Ty());
        }
        // Sign extension stops at the integer carrier. A wider payload
        // word has zero high bits, even for a negative integer.
        bits = b.CreateSelect(selected, b.CreateZExtOrTrunc(raw, word), bits);
    }
    return {tag, bits, layout.slot};
}

Value Emitter::unpackNumeric(const Ty& type, V* tag, V* bits, const Loc& loc, bool validate) {
    auto layout = numericLayout(type, loc);
    Value result{Value::Numeric, tag, false, nullptr, type};
    result.logical = type;
    V* admitted = b.getFalse();
    V* finiteValue = b.getTrue();
    for (auto format : formats) {
        if (!(layout.formats & mask(format)))
            continue;
        auto* selected = b.CreateICmpEQ(tag, b.getInt8(format));
        auto* carrier = format == Integer    ? layout.integer
                        : format == Binary32 ? b.getInt32Ty()
                                             : b.getInt64Ty();
        // Even a signaling NaN bit pattern can be a valid integer.
        auto* activeBits =
            b.CreateSelect(selected, bits, llvm::Constant::getNullValue(bits->getType()));
        auto* raw = b.CreateZExtOrTrunc(activeBits, carrier);
        V* valid = selected;
        if (validate && carrier != bits->getType()) {
            auto* canonical = b.CreateZExt(raw, bits->getType());
            valid = b.CreateAnd(valid, b.CreateICmpEQ(bits, canonical));
        }
        if (format == Integer) {
            Value field{Value::Int, raw, layout.integers->isSigned};
            if (validate)
                valid = b.CreateAnd(valid, fitsStorage(field, *layout.integers, {}));
            field.integerFacts = layout.integers->members;
            result.fields.push_back(field);
        } else {
            T* fp = format == Binary32 ? b.getFloatTy() : b.getDoubleTy();
            auto* value = b.CreateBitCast(raw, fp);
            if (validate)
                finiteValue = b.CreateAnd(finiteValue, finite(value));
            result.fields.push_back({Value::Float, value});
        }
        if (validate)
            admitted = b.CreateOr(admitted, valid);
    }
    if (validate) {
        require(admitted, BadArgument);
        require(finiteValue, Nonfinite);
    }
    return result;
}

// At a join, retain each scalar's precision and use only PHIs. Encoding a
// predecessor here would truncate wide expressions or add a failing edge
// in the middle of merging the other bindings from that predecessor.
Normal Emitter::mergeNumeric(const Values& values, JoinEdges exits, const Ty& expected,
                             const Loc& loc) {
    std::array<const Value*, formats.size()> examples{};
    for (const auto& value : values) {
        if (value.kind == Value::Numeric) {
            for (const auto& field : value.fields)
                examples[formatOf(field)] = &field;
        } else if (value.kind == Value::Int || value.kind == Value::Float)
            examples[formatOf(value)] = &value;
        else
            return {};
    }
    if (std::ranges::count_if(examples, [](auto* field) { return field != nullptr; }) < 2)
        return {};
    Values tags;
    for (const auto& value : values) {
        V* tag = value.kind == Value::Numeric ? value.data : b.getInt8(formatOf(value));
        tags.push_back({Value::Int, tag});
    }
    Value result{Value::Numeric, mergeValues(tags, exits, {}, loc).data, false, nullptr, expected};
    result.logical = expected;
    for (auto format : formats) {
        auto* exemplar = examples[format];
        if (!exemplar)
            continue;
        Value zero{exemplar->kind, llvm::Constant::getNullValue(exemplar->data->getType()),
                   exemplar->negative};
        if (zero.kind == Value::Int)
            zero.integerFacts = ty(K::Bottom);
        Values column;
        for (const auto& value : values) {
            auto* field = fieldOf(value, format);
            column.push_back(field ? *field : zero);
        }
        result.fields.push_back(mergeValues(column, exits, {}, loc));
    }
    return result;
}

// Classifying a disjoint constructor is a pure observation. The active
// format and the integer domain jointly determine its membership.
V* Emitter::numericMember(const Value& value, const Ty& type, const Loc& loc) {
    const auto admitted = numericFormats(type);
    V* test = nullptr;
    for (const auto& field : value.fields) {
        auto format = formatOf(field);
        if (!(admitted & mask(format)))
            continue;
        auto* selected = b.CreateICmpEQ(value.data, b.getInt8(format));
        if (format == Integer) {
            auto domain = integerDomain(type) ? integerStorage(type, loc)
                                              : *numericLayout(type, loc).integers;
            auto* valid = fitsStorage(field, domain, field.integerFacts);
            if (valid != b.getTrue())
                selected = b.CreateAnd(selected, valid);
        }
        test = test ? b.CreateOr(test, selected) : selected;
    }
    return test ? test : b.getFalse();
}

// Restrict an initialized column on a path where the selected constructor
// establishes its format. Preserve each surviving format exactly.
Value Emitter::numericColumn(Value value, const Ty& type, const Loc& loc) {
    const auto admitted = numericFormats(type);
    std::erase_if(value.fields,
                  [&](const Value& field) { return !(admitted & mask(formatOf(field))); });
    if (value.fields.empty())
        reject(loc, "no matching numeric representation for " + show(type));
    for (auto& field : value.fields) {
        if (field.kind == Value::Int && field.integerFacts)
            field.integerFacts = meet(field.integerFacts, type);
    }
    if (value.fields.size() == 1) {
        auto scalar = std::move(value.fields.front());
        scalar.logical = type;
        return scalar;
    }
    value.logical = type;
    return value;
}

Value Emitter::narrowNumeric(Value value, const Ty& type, const Loc& loc) {
    auto admitted = numericFormats(type);
    if (!admitted)
        return value;
    // A guard can discard a kind. Only a checked conversion can change
    // the precision of a surviving alternative.
    if (std::ranges::any_of(value.fields, [&](const Value& field) {
            return !(admitted & mask(formatOf(field)));
        })) {
        V* activeTag = nullptr;
        for (const auto& field : value.fields) {
            auto format = formatOf(field);
            if (!(admitted & mask(format)))
                continue;
            auto* test = b.CreateICmpEQ(value.data, b.getInt8(format));
            activeTag = activeTag ? b.CreateOr(activeTag, test) : test;
        }
        if (!activeTag)
            reject(loc, "no matching numeric representation for " + show(type));
        require(activeTag, BadArgument);
        return numericColumn(std::move(value), type, loc);
    }
    value.logical = type;
    return value;
}

V* Emitter::compareNumeric(const std::string& op, const Value& lhs, const Value& rhs,
                           const Loc& loc) {
    if (op != "=:=" && op != "=/=")
        reject(loc, "numeric comparison requires a single proven format");
    const auto& value = lhs.kind == Value::Numeric ? lhs : rhs;
    const auto& other = lhs.kind == Value::Numeric ? rhs : lhs;
    V* equalValue = b.getFalse();
    for (const auto& field : value.fields) {
        auto* selected = b.CreateICmpEQ(value.data, b.getInt8(formatOf(field)));
        auto* same = compare("=:=", field, other, loc);
        equalValue = b.CreateSelect(selected, same, equalValue);
    }
    return op == "=:=" ? equalValue : b.CreateNot(equalValue);
}

Value Emitter::castNumeric(const RuntimeNode& node, const Value& value) {
    // Inactive fields are zero. Reuse the scalar checked operation for
    // each format and carry the selected status together with its value.
    auto result = cast(node, value.fields.front());
    for (size_t i = 1; i < value.fields.size(); ++i) {
        const auto& field = value.fields[i];
        auto next = cast(node, field);
        auto* selected = b.CreateICmpEQ(value.data, b.getInt8(formatOf(field)));
        result.data = b.CreateSelect(selected, next.data, result.data);
        auto& payload = result.fields.front().data;
        payload = b.CreateSelect(selected, next.fields.front().data, payload);
    }
    return result;
}
} // namespace ebi::aot
