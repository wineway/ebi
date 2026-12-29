#include "variant_abi.hpp"
#include "../runtime/cell_format.hpp"
#include "emitter.hpp"

#include <algorithm>
#include <numeric>

namespace ebi::aot {
namespace {
T* slotType(const VariantLayout& layout, unsigned slot) {
    auto* type = layout.storage;
    return type->isStructTy() ? type->getStructElementType(slot) : type;
}

// Fields in the same slot may have different types on different paths.
// Preserve the low bits of each scalar exactly, including floating-point bits.
V* slotCast(llvm::IRBuilder<>& b, V* value, T* destination) {
    auto* source = value->getType();
    if (source == destination)
        return value;
    auto* bits = b.CreateBitCast(value, b.getIntNTy(source->getScalarSizeInBits()));
    bits = b.CreateZExtOrTrunc(bits, b.getIntNTy(destination->getScalarSizeInBits()));
    return b.CreateBitCast(bits, destination);
}

// A bare atom has no fields to preserve. Reserve zero only if the other
// alternative has one byte whose checked domain excludes zero.
std::optional<unsigned> zeroAlternative(const VariantShape& shape, const Loc& loc) {
    if (shape.alternatives.size() != 2)
        return {};
    for (unsigned i : {0u, 1u}) {
        const auto& other = shape.alternatives[1 - i];
        if (shape.alternatives[i].tuple || !other.tuple || other.fields.size() != 1)
            continue;
        const auto& field = other.fields.front();
        if (!integerDomain(field))
            continue;
        auto domain = integerStorage(field, loc);
        if (domain.width == 8 && !subtype(integer(0), domain.members))
            return i;
    }
    return {};
}
} // namespace

std::optional<VariantLayout> Emitter::variantLayout(const Ty& type, const Loc& loc) {
    if ((type->kind != K::Product && type->kind != K::Union) || type->layout || record(type) ||
        booleanType(type) || contains(type, K::Fun))
        return {};
    auto shape = variantShape(type);
    if (!shape || shape->alternatives.empty())
        return {};
    VariantLayout layout{type, std::move(*shape)};
    const auto& data = output.getDataLayout();
    auto rank = [&](T* field) {
        return std::pair{data.getABITypeAlign(field).value(),
                         data.getTypeAllocSize(field).getFixedValue()};
    };

    // Overlay alternatives in decreasing alignment order. In particular,
    // {left,u8,u64} and {right,u64,u8} occupy the same two scalar slots.
    std::vector<T*> slots;
    for (const auto& alternative : layout.shape.alternatives) {
        std::vector<T*> fields;
        for (const auto& field : alternative.fields) {
            if (!integerDomain(field) && field->kind != K::Float && !booleanType(field) &&
                field->kind != K::Literal)
                return {};
            fields.push_back(storage(field, loc));
        }
        std::vector<unsigned> order(fields.size());
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](unsigned left, unsigned right) {
            return rank(fields[left]) > rank(fields[right]);
        });
        auto& mapping = layout.slots.emplace_back(fields.size());
        for (unsigned i = 0; i < order.size(); ++i) {
            mapping[order[i]] = i;
            auto* field = fields[order[i]];
            if (i == slots.size())
                slots.push_back(field);
            else if (slots[i] != field)
                slots[i] = b.getIntNTy(
                    std::max(slots[i]->getScalarSizeInBits(), field->getScalarSizeInBits()));
        }
    }
    layout.zeroArm = zeroAlternative(layout.shape, loc);
    auto n = layout.shape.alternatives.size();
    if (n > 1 && !layout.zeroArm) {
        layout.discriminant = slots.size();
        slots.push_back(b.getIntNTy(8 * runtime::tagBytes(n)));
    }
    layout.storage = slots.size() == 1 ? slots.front() : llvm::StructType::get(context, slots);
    return layout;
}

V* Emitter::packVariant(const Value& value, const VariantLayout& layout, const Loc& loc) {
    // A direct relay already holds checked, initialized storage. equal()
    // compares every union arm and field in order. A subtype check here
    // could silently swap discriminants or change the zero encoding.
    if (value.kind == Value::Variant && value.physical &&
        value.physical->getType() == layout.storage && sameNativeType(value.type, layout.type))
        return value.physical;
    ++variantPacks;
    auto logical = asVariant(value, layout.type, loc);
    const auto& alternatives = layout.shape.alternatives;
    if (layout.discriminant && layout.storage->isIntegerTy()) {
        // No physical payload slots. Only the checked ordinal crosses.
        require(b.CreateICmpULT(logical.data, b.getInt32(alternatives.size())), NoMatch);
        return b.CreateZExtOrTrunc(logical.data, layout.storage);
    }
    auto encode = [&](unsigned index) -> V* {
        // Every physical slot has a defined value, even on a no-payload
        // path. Only the active path may check and convert logical fields.
        V* result = llvm::Constant::getNullValue(layout.storage);
        auto put = [&](unsigned slot, V* scalar) {
            auto* bits = slotCast(b, scalar, slotType(layout, slot));
            result = layout.storage->isStructTy() ? b.CreateInsertValue(result, bits, slot) : bits;
        };
        if (layout.discriminant)
            put(*layout.discriminant, b.getInt32(index));
        const auto& fields = alternatives[index].fields;
        const auto& arm = logical.fields.at(index);
        for (unsigned j = 0; j < fields.size(); ++j)
            put(layout.slots[index][j], pack(arm.fields.at(j + 1), fields[j], loc));
        return result;
    };
    if (auto* known = llvm::dyn_cast<llvm::ConstantInt>(logical.data)) {
        if (known->getZExtValue() >= alternatives.size())
            reject(loc, "invalid private variant index");
        return encode(known->getZExtValue());
    }
    if (alternatives.size() == 1)
        return encode(0);

    auto* done = block("variant.packed");
    auto* invalid = block("variant.invalid");
    auto* dispatch = b.CreateSwitch(logical.data, invalid, alternatives.size());
    failBlock(invalid, b.getInt32(NoMatch));
    b.SetInsertPoint(done);
    auto* merged = b.CreatePHI(layout.storage, alternatives.size());
    for (unsigned i = 0; i < alternatives.size(); ++i) {
        auto* arm = block("variant.pack");
        dispatch->addCase(b.getInt32(i), arm);
        b.SetInsertPoint(arm);
        auto* encoded = encode(i);
        merged->addIncoming(encoded, b.GetInsertBlock());
        b.CreateBr(done);
    }
    b.SetInsertPoint(done);
    return merged;
}

Value Emitter::unpackVariant(V* physical, const VariantLayout& layout, const Loc& loc) {
    ++variantUnpacks;
    auto get = [&](unsigned slot) {
        return layout.storage->isStructTy() ? b.CreateExtractValue(physical, slot) : physical;
    };
    V* index = b.getInt32(0);
    if (layout.discriminant) {
        auto* tag = get(*layout.discriminant);
        // Private two-arm calls write a byte flag. Recover its Boolean
        // domain before matching so the consumer needs only one decision.
        if (layout.shape.alternatives.size() == 2)
            tag = b.CreateIsNotNull(tag);
        index = b.CreateZExtOrTrunc(tag, b.getInt32Ty());
    } else if (layout.zeroArm)
        index = b.CreateSelect(b.CreateIsNull(physical), b.getInt32(*layout.zeroArm),
                               b.getInt32(1 - *layout.zeroArm));

    Value logical{Value::Variant, index, false, nullptr, layout.type};
    logical.physical = physical;
    const auto& alternatives = layout.shape.alternatives;
    for (unsigned i = 0; i < alternatives.size(); ++i) {
        const auto& arm = alternatives[i];
        auto tag = atomValue(arm.tag);
        if (!arm.tuple) {
            logical.fields.push_back(tag);
            continue;
        }
        auto type = variantArm(layout.type, i);
        Value tuple{Value::Aggregate, nullptr, false, nullptr, type, {tag}};
        auto* activeArm = b.CreateICmpEQ(index, b.getInt32(i));
        for (unsigned j = 0; j < arm.fields.size(); ++j) {
            // Select on initialized physical slots before interpreting their
            // bits. Inactive arms receive zero, never another arm's payload.
            auto* bits = get(layout.slots[i][j]);
            auto* safe =
                b.CreateSelect(activeArm, bits, llvm::Constant::getNullValue(bits->getType()));
            auto* scalar = slotCast(b, safe, storage(arm.fields[j], loc));
            tuple.fields.push_back(unpack(arm.fields[j], scalar, nullptr, loc));
        }
        logical.fields.push_back(std::move(tuple));
    }
    return logical;
}

llvm::json::Object Emitter::describeVariant(const VariantLayout& layout) {
    const auto& data = output.getDataLayout();
    auto offset = [&](unsigned slot) -> uint64_t {
        auto* aggregate = llvm::dyn_cast<llvm::StructType>(layout.storage);
        return aggregate ? data.getStructLayout(aggregate)->getElementOffset(slot).getFixedValue()
                         : 0;
    };
    llvm::json::Object info{{"type", show(layout.type)},
                            {"passing", "private value"},
                            {"bytes", data.getTypeAllocSize(layout.storage).getFixedValue()},
                            {"alignment", data.getABITypeAlign(layout.storage).value()},
                            {"encoding", layout.discriminant ? "tagged"
                                         : layout.zeroArm    ? "zero-reserved"
                                                             : "direct"},
                            {"tag_bits", 0}};
    if (layout.discriminant) {
        info["tag_bits"] = slotType(layout, *layout.discriminant)->getIntegerBitWidth();
        info["tag_offset"] = offset(*layout.discriminant);
    }
    if (layout.zeroArm)
        info["zero_alternative"] = *layout.zeroArm;
    llvm::json::Array alternatives;
    for (unsigned i = 0; i < layout.shape.alternatives.size(); ++i) {
        const auto& arm = layout.shape.alternatives[i];
        llvm::json::Array fields, offsets;
        for (unsigned j = 0; j < arm.fields.size(); ++j) {
            fields.push_back(show(arm.fields[j]));
            offsets.push_back(offset(layout.slots[i][j]));
        }
        alternatives.push_back(llvm::json::Object{{"tag", arm.tag},
                                                  {"tuple", arm.tuple},
                                                  {"fields", std::move(fields)},
                                                  {"offsets", std::move(offsets)}});
    }
    info["alternatives"] = std::move(alternatives);
    return info;
}
} // namespace ebi::aot
