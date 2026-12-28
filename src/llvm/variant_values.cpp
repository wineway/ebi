#include "ebi/contracts.hpp"
#include "ebi/heap.hpp"
#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {
namespace {
Ty armType(const Ty& type, unsigned index) {
    return type->kind == K::Union ? type->args.at(index) : type;
}

bool knownSuccess(const Value& value) {
    auto* status = llvm::dyn_cast_or_null<llvm::ConstantInt>(value.data);
    return status && status->isZero();
}

bool sameHead(const VariantAlternative& lhs, const VariantAlternative& rhs) {
    return lhs.tag == rhs.tag && lhs.tuple == rhs.tuple && lhs.fields.size() == rhs.fields.size();
}

Ty logicalType(const Value& value) {
    return value.logical ? value.logical : value.type;
}
} // namespace

Value Emitter::logicalTuple(const Value& value, const Loc& loc) {
    if (value.kind == Value::Aggregate)
        return value;
    if (value.kind == Value::Result) {
        if (value.fields.empty())
            return {Value::Aggregate, nullptr, false, nullptr, value.logical,
                    {atomValue("error"), {Value::Atom, value.data}}};
        if (knownSuccess(value))
            return {Value::Aggregate, nullptr, false, nullptr, value.logical,
                    {atomValue("ok"), value.fields.front()}};
    }
    if (value.kind == Value::Variant && value.fields.size() == 1 &&
        value.fields.front().kind == Value::Aggregate)
        return value.fields.front();
    reject(loc, "tuple observation needs a proven alternative");
}

// Adapt an already evaluated value to the consumer's complete shape. This
// is also used on incoming edges immediately before their terminators: no
// memory loads, checked conversions, resource operations or branches here.
Value Emitter::asVariant(const Value& value, const Ty& type, const Loc& loc) {
    auto shape = variantShape(type);
    if (!shape)
        reject(loc, "requires an unambiguous closed variant shape");
    const auto& arms = shape->alternatives;
    Value result{Value::Variant, nullptr, false, nullptr, type};
    result.logical = type;

    auto zero = [&](auto&& self, const Ty& field) -> Value {
        if (field->kind == K::Name && handle(base(field))) {
            auto raw = base(field);
            Value v{heapCell(raw) ? Value::Cell : Value::Buffer, b.getInt64(0), false, nullptr, raw};
            v.writableBytes = true;
            v.inactiveHandle = true;
            return v;
        }
        if (field->kind == K::Fun)
            return {Value::Callback, nullptr, false, nullptr, field};
        // A preceding literal pattern can split one integer domain into
        // disjoint intervals. They still share one local integer column.
        if (simpleInt(field) || (specialization.tupleScope && field->kind == K::Union &&
                                 std::ranges::all_of(field->args, simpleInt)))
            return {Value::Int, b.getInt1(false)};
        if (field->kind == K::Float)
            return {Value::Float, llvm::Constant::getNullValue(storage(field, loc))};
        if (booleanType(field))
            return {Value::Bool, b.getFalse()};
        if (specialization.tupleScope && field->kind == K::Binary) {
            Value bytes{Value::Bytes, llvm::Constant::getNullValue(b.getPtrTy()), false,
                        b.getInt64(0), field};
            bytes.literalBytes = true;
            return bytes;
        }
        if (field->kind == K::Literal || field->kind == K::Atom ||
            (field->kind == K::Union && subtype(field, ty(K::Atom))))
            return {Value::Atom, b.getInt32(0)};
        if (field->kind == K::Product && !field->layout && !record(field)) {
            Value tuple{Value::Aggregate, nullptr, false, nullptr, field};
            for (const auto& child : field->args)
                tuple.fields.push_back(self(self, child));
            return tuple;
        }
        reject(loc, "no inactive representation for " + show(field));
    };

    // Tag and arity are sufficient only when they identify one alternative.
    // With disjoint payloads, require the checked source to establish which.
    auto index = [&](const VariantAlternative& candidate, const Ty& source) -> unsigned {
        std::optional<unsigned> found;
        for (unsigned i = 0; i < arms.size(); ++i) {
            if (!sameHead(arms[i], candidate))
                continue;
            if (source && !(specialization.tupleScope && contains(source, K::Var)) &&
                !subtype(source, armType(type, i)))
                continue;
            if (found)
                reject(loc, "ambiguous variant edge for " + candidate.tag);
            found = i;
        }
        if (!found)
            reject(loc, "cannot forward " + candidate.tag + " into " + show(type));
        return *found;
    };

    std::map<unsigned, Value> present;
    if (value.kind == Value::Variant) {
        auto source = variantShape(value.type);
        if (!source || source->alternatives.size() != value.fields.size())
            reject(loc, "invalid variant alternative count");
        if (value.type == type)
            return value;
        for (unsigned i = 0; i < value.fields.size(); ++i) {
            unsigned target = index(source->alternatives[i], armType(value.type, i));
            if (!present.emplace(target, value.fields[i]).second)
                reject(loc, "non-injective variant conversion");
            result.data = !result.data ? b.getInt32(target)
                                       : b.CreateSelect(b.CreateICmpEQ(value.data, b.getInt32(i)),
                                                        b.getInt32(target), result.data);
        }
    } else if (value.kind == Value::Result && !value.fields.empty() && !knownSuccess(value)) {
        unsigned ok = index({"ok", true, {Ty{}}}, {});
        unsigned error = index({"error", true, {Ty{}}}, {});
        present.emplace(ok, Value{Value::Aggregate, nullptr, false, nullptr, armType(type, ok),
                                  {atomValue("ok"), value.fields[0]}});
        present.emplace(error, Value{Value::Aggregate, nullptr, false, nullptr, armType(type, error),
                                     {atomValue("error"), {Value::Atom, value.data}}});
        result.data = b.CreateSelect(b.CreateIsNull(value.data), b.getInt32(ok), b.getInt32(error));
    } else {
        auto item = value.kind == Value::Result ? logicalTuple(value, loc) : value;
        bool tuple = item.kind == Value::Aggregate;
        if ((tuple && (item.fields.empty() || item.data)) ||
            (!tuple && item.kind != Value::Atom && item.kind != Value::Bool))
            reject(loc, "unsupported variant representation");
        auto literal = logicalType(tuple ? item.fields.front() : item);
        auto source = logicalType(item);
        if ((!literal || literal->kind != K::Literal) && source && variantAlternative(source))
            literal = tuple ? source->args.front() : source;
        if (!literal || literal->kind != K::Literal)
            reject(loc, "variant constructor requires a literal head");
        Types fields(tuple ? item.fields.size() - 1 : 0);
        unsigned target = index({literal->name, tuple, std::move(fields)},
                                variantAlternative(source) ? source : Ty{});
        present.emplace(target, std::move(item));
        result.data = b.getInt32(target);
    }

    for (unsigned i = 0; i < arms.size(); ++i) {
        const auto& alt = arms[i];
        if (auto it = present.find(i); it != present.end()) {
            auto& item = it->second;
            if (alt.tuple) {
                if (item.kind != Value::Aggregate || item.fields.size() != alt.fields.size() + 1)
                    reject(loc, "invalid variant payload arity");
                item.type = armType(type, i);
            }
            item.logical = armType(type, i);
            result.fields.push_back(std::move(item));
        } else if (alt.tuple) {
            Value tuple{Value::Aggregate, nullptr, false, nullptr, armType(type, i),
                        {atomValue(alt.tag)}};
            for (const auto& field : alt.fields)
                tuple.fields.push_back(zero(zero, field));
            result.fields.push_back(std::move(tuple));
        } else
            result.fields.push_back(atomValue(alt.tag));
    }
    return result;
}

Value Emitter::mergeValues(const Values& values, const std::vector<Block*>& exits,
                           const Ty& expected, const Loc& loc, bool localProduct) {
    if (values.empty() || values.size() != exits.size())
        reject(loc, "incomplete selection edges");
    const auto& first = values.front();
    auto all = [&](Value::Kind kind) {
        return std::ranges::all_of(values, [&](const Value& v) { return v.kind == kind; });
    };
    // Inactive edges carry inert bits and no function target. In particular
    // they must never use a capture defined in a different predecessor.
    auto blank = [&](auto&& self, const Value& item) -> Value {
        if (item.kind == Value::Cell || item.kind == Value::Buffer) {
            auto v = item;
            v.data = b.getInt64(0);
            v.inactiveHandle = true;
            return v;
        }
        if (item.kind == Value::Callback)
            return {Value::Callback, nullptr, false, nullptr, item.type};
        if (specialization.tupleScope && item.kind == Value::Bytes && item.literalBytes) {
            Value bytes = item;
            bytes.data = llvm::Constant::getNullValue(b.getPtrTy());
            bytes.length = b.getInt64(0);
            return bytes;
        }
        if (item.kind != Value::Int && item.kind != Value::Float && item.kind != Value::Bool &&
            item.kind != Value::Atom && item.kind != Value::Result && item.kind != Value::Variant &&
            item.kind != Value::Aggregate && item.kind != Value::Command)
            reject(loc, "selection retains a branch-local resource");
        if (item.data && item.data->getType()->isPointerTy())
            reject(loc, "selection retains branch-local storage");
        Value value{item.kind, item.data ? llvm::Constant::getNullValue(item.data->getType()) : nullptr,
                    item.negative, nullptr, item.type};
        value.logical = item.logical;
        for (const auto& field : item.fields)
            value.fields.push_back(self(self, field));
        return value;
    };
    if (all(Value::Callback)) {
        if (values.size() == 1)
            return first;
        auto target = std::ranges::find_if(values, [](const Value& value) {
            return value.callback || value.closure || value.callbackChoice();
        });
        if (target == values.end())
            return first;
        if (std::ranges::any_of(values, [&](const Value& item) {
                return item.callbackChoice() ||
                       (item.closure &&
                        (!target->closure || item.closure->source != target->closure->source));
            }))
            return joinClosures(values, exits, loc);
        for (const auto& item : values) {
            if (!item.callback)
                continue;
            if (!target->callback || !item.callback ||
                target->callback->module != item.callback->module ||
                target->callback->key != item.callback->key)
                reject(loc, "requires a known, capture-free callback target");
        }
        if (!target->closure || std::ranges::all_of(values, [&](const Value& item) {
                return item.closure == target->closure;
            }))
            return *target;

        auto closure = std::make_shared<LocalClosure>(*target->closure);
        closure->captures.clear();
        for (const auto& [binding, field] : target->closure->captures) {
            // An immutable argument or constant already dominates every
            // incoming edge. An inactive target does not need to overwrite
            // it with zero (which would keep a redundant capture phi).
            auto* phi = llvm::dyn_cast_or_null<llvm::PHINode>(field.data);
            bool parameter = field.data && (llvm::isa<llvm::Argument, llvm::Constant>(field.data) ||
                                            (phi && phi->getParent() == head &&
                                             head->getParent() == b.GetInsertBlock()->getParent()));
            if (parameter &&
                (field.kind == Value::Int || field.kind == Value::Bool ||
                 field.kind == Value::Float || field.kind == Value::Atom) &&
                std::ranges::all_of(values, [&](const auto& item) {
                    if (!item.closure)
                        return true;
                    auto& arg = item.closure->captures.at(binding);
                    return arg.kind == field.kind && arg.data == field.data &&
                           arg.negative == field.negative;
                })) {
                closure->captures.emplace(binding, field);
                continue;
            }
            Values column;
            for (const auto& item : values)
                column.push_back(item.closure ? item.closure->captures.at(binding)
                                              : blank(blank, field));
            closure->captures.emplace(binding, mergeValues(column, exits, logicalType(field), loc));
        }
        auto result = *target;
        result.closure = std::move(closure);
        closureFields(result);
        return result;
    }
    if (all(Value::Cell) || all(Value::Buffer)) {
        Value joined = first;
        bool same = true;
        for (const auto& value : values) {
            if (!equal(value.type, first.type))
                reject(loc, "different resource types on selection edges");
            same &= value.data == first.data;
            joined.writableBytes &= value.writableBytes;
            joined.inactiveHandle &= value.inactiveHandle;
        }
        if (!same) {
            auto* phi = b.CreatePHI(b.getInt64Ty(), values.size(), "selection.handle");
            for (size_t i = 0; i < values.size(); ++i)
                phi->addIncoming(values[i].data, exits[i]);
            joined.data = phi;
        }
        return joined;
    }
    // A single success does not imply an atom failure convention. A
    // consumer can still match the declared error payload on another arm.
    const bool ownedSum =
        expected && expected->kind == K::Union && resourceType(expected) && !statusUnion(expected);
    if (values.size() == 1 && (variantLayouts || specialized()))
        return ownedSum ? asVariant(first, expected, loc) : first;

    if (specialization.tupleScope && all(Value::Bytes)) {
        auto* data = b.CreatePHI(b.getPtrTy(), values.size(), "tuple.bytes");
        auto* length = b.CreatePHI(b.getInt64Ty(), values.size(), "tuple.length");
        for (size_t i = 0; i < values.size(); ++i) {
            if (!values[i].literalBytes)
                reject(loc, "tuple selection retains borrowed binary storage");
            data->addIncoming(values[i].data, exits[i]);
            length->addIncoming(values[i].length, exits[i]);
        }
        auto result = first;
        result.data = data;
        result.length = length;
        return result;
    }

    // BindingMerge has no separate declared type. Recover it from the
    // narrowed bindings, independently of the branch expression's result.
    auto edgeType = [&] {
        Types alternatives;
        for (const auto& value : values) {
            if (!logicalType(value))
                reject(loc, "missing selection edge type");
            alternatives.push_back(logicalType(value));
        }
        return unionOf(std::move(alternatives));
    };

    // Local, unboxed tuples keep a separate SSA column for every field.
    // Recurse at the original boundaries, including the zero-field tuple.
    auto tuple = expected;
    if (specialization.tupleScope && !tuple && logicalType(first) &&
        std::ranges::all_of(values, [&](const Value& item) {
            return logicalType(item) && equal(logicalType(first), logicalType(item));
        }))
        tuple = logicalType(first);
    if (localProduct && !tuple && all(Value::Aggregate))
        tuple = edgeType();
    auto logical = tuple;
    bool localTuple = localProduct && all(Value::Aggregate) && tuple && !variantShape(tuple);
    // An expression can return distinct refinements of the same unboxed tuple.
    // Use a common column type for each field while keeping the checked
    // union as the logical type. Tagged alternatives keep their own layout.
    if (localTuple && tuple->kind == K::Union && !tuple->args.empty()) {
        const auto arity = first.fields.size();
        if (std::ranges::all_of(tuple->args, [&](const Ty& item) {
                return item->kind == K::Product && !item->layout && item->name.empty() &&
                       item->args.size() == arity;
            })) {
            Types fields;
            for (size_t index = 0; index < arity; ++index) {
                Types column;
                for (const auto& product : tuple->args)
                    column.push_back(product->args[index]);
                fields.push_back(unionOf(std::move(column)));
            }
            tuple = ty(K::Product, {}, std::move(fields));
        }
    }
    if ((specialization.tupleScope || localTuple) && all(Value::Aggregate) && tuple &&
        tuple->kind == K::Product && !tuple->layout && tuple->name.empty()) {
        for (const auto& item : values)
            if (item.data || item.fields.size() != tuple->args.size() ||
                (item.type && (item.type->layout || record(item.type))))
                reject(loc, "incompatible local tuple fields");
        Value joined{Value::Aggregate, nullptr, false, nullptr, tuple};
        joined.logical = logical;
        for (size_t field = 0; field < tuple->args.size(); ++field) {
            Values column;
            for (const auto& item : values)
                column.push_back(item.fields[field]);
            joined.fields.push_back(
                mergeValues(column, exits, tuple->args[field], loc, localProduct));
        }
        return joined;
    }

    auto scalar = [&](const Values& column) -> Value {
        const auto& item = column.front();
        if (item.kind != Value::Int && item.kind != Value::Float && item.kind != Value::Atom &&
            item.kind != Value::Bool && item.kind != Value::Command)
            reject(loc, "selection requires scalar values or a single native record layout");
        auto* format = item.data->getType();
        bool sign{};
        for (const auto& value : column) {
            if (value.kind != item.kind ||
                (item.kind != Value::Int && value.data->getType() != format))
                reject(loc, "incompatible scalar selection");
            sign |= value.negative;
        }
        if (std::ranges::all_of(column, [&](const Value& value) {
                return value.data == item.data && value.negative == item.negative;
            }))
            return item;

        // Keep exact integers until a checked conversion. An unsigned
        // alternative needs an extra bit in a signed join.
        if (item.kind == Value::Int) {
            unsigned width{};
            for (const auto& value : column)
                width = std::max(width, value.width() + (sign && !value.negative));
            if (width > Value::maxIntegerWidth)
                reject(loc, "selection exceeds the prototype's SSA limit");
            format = b.getIntNTy(width);
        }
        auto* phi = b.CreatePHI(format, column.size(), "selection.value");
        for (size_t i = 0; i < column.size(); ++i) {
            auto* data = column[i].data;
            if (data->getType() != format) {
                llvm::IRBuilderBase::InsertPointGuard saved(b);
                b.SetInsertPoint(exits[i]->getTerminator());
                data = extend(column[i], format->getIntegerBitWidth());
            }
            phi->addIncoming(data, exits[i]);
        }
        return {item.kind, phi, sign};
    };

    // The status and payload are separate SSA components. A failed bind
    // never brings a success payload of the old type into the new join.
    if (!ownedSum && (variantLayouts || specialized() || contextual) && all(Value::Result)) {
        Values statuses;
        const Value* exemplar{};
        for (const auto& value : values) {
            statuses.push_back({Value::Int, value.data});
            if (!value.fields.empty())
                exemplar = &value.fields.front();
        }
        Value result{Value::Result, scalar(statuses).data};
        result.logical = expected;
        if (!exemplar)
            return result;
        Values payloads;
        for (const auto& value : values)
            payloads.push_back(value.fields.empty() ? blank(blank, *exemplar) : value.fields.front());
        Ty payloadType;
        if ((specialization.tupleScope || contextual) && expected && statusUnion(expected))
            for (const auto& alt : expected->args)
                if (alt->kind == K::Product && alt->args[0]->name == "ok")
                    payloadType = alt->args[1];
        result.fields.push_back(mergeValues(payloads, exits, payloadType, loc, localProduct));
        return result;
    }

    // Declared records keep their own layout, including physical field
    // widths. Never reinterpret a record as a tuple with the same head.
    if (first.kind == Value::Aggregate && first.type && record(first.type)) {
        if (first.type->layout && first.type->layout->mode.empty() && resourceType(first.type)) {
            // A local resource record has a declaration and named fields
            // but no storage ABI. Keep its columns in SSA across the join.
            const auto& t = first.type;
            for (const auto& value : values) {
                if (value.kind != Value::Aggregate || value.data || !value.type ||
                    !value.type->layout || !value.type->layout->mode.empty() ||
                    value.type->module != t->module || value.type->name != t->name ||
                    value.fields.size() != t->args.size())
                    reject(loc, "selection has different resource record declarations");
            }
            Value result{Value::Aggregate, nullptr, false, nullptr, t};
            result.logical = expected;
            for (size_t field = 0; field < t->args.size(); ++field) {
                Values column;
                for (const auto& value : values)
                    column.push_back(value.fields[field]);
                auto type = field ? t->layout->fieldStorage.at(field - 1) : t->args[0];
                result.fields.push_back(mergeValues(column, exits, type, loc, true));
            }
            return result;
        }
        Ty common;
        for (const auto& value : values) {
            const auto& type = value.type;
            if (value.kind != Value::Aggregate || !type || !record(type) || !type->layout ||
                type->layout->mode != "native" || type->args.empty() ||
                type->args.size() != value.fields.size() ||
                type->layout->fieldStorage.size() + 1 != type->args.size())
                reject(loc, "selection requires a declared native record");
            Types physical{type->args.front()};
            const auto& fields = type->layout->fieldStorage;
            physical.insert(physical.end(), fields.begin(), fields.end());
            auto layout = withArgs(type, std::move(physical));
            if (common && !equal(common, layout))
                reject(loc, "selection has different native record layouts");
            common = layout;
        }
        storage(common, loc);
        Value result{Value::Aggregate, nullptr, false, nullptr, common};
        for (size_t field = 0; field < common->args.size(); ++field) {
            Values column;
            for (const auto& value : values)
                column.push_back(value.fields[field]);
            result.fields.push_back(scalar(column));
        }
        return result;
    }

    bool atomUnion = variantLayouts && all(Value::Atom) &&
                     std::ranges::any_of(values, [&](const auto& item) {
                         return item.data != first.data;
                     }) && (!expected || (expected->kind == K::Union && variantShape(expected)));
    if (all(Value::Int) || all(Value::Float) || all(Value::Bool) || all(Value::Command) ||
        (all(Value::Atom) && !atomUnion)) {
        auto result = scalar(values);
        result.logical = expected;
        return result;
    }
    if (!variantLayouts && !specialization.tupleScope) {
        if (first.kind == Value::Aggregate)
            reject(loc, "selection requires a declared native record");
        return scalar(values);
    }
    if (std::ranges::any_of(values, [](const Value& item) {
            return item.kind != Value::Atom && item.kind != Value::Bool &&
                   item.kind != Value::Result && item.kind != Value::Aggregate &&
                   item.kind != Value::Variant;
        })) {
        if (first.kind == Value::Command)
            reject(loc, "selection requires scalar values or a single native record layout");
        return scalar(values);
    }

    auto type = expected ? expected : edgeType();
    auto shape = variantShape(type);
    if (!shape)
        reject(loc, "selection requires a declared native record or a closed variant");
    Values variants, indices;
    for (size_t i = 0; i < values.size(); ++i) {
        llvm::IRBuilderBase::InsertPointGuard saved(b);
        b.SetInsertPoint(exits[i]->getTerminator());
        variants.push_back(asVariant(values[i], type, loc));
        indices.push_back({Value::Int, variants.back().data});
    }
    Value result{Value::Variant, scalar(indices).data, false, nullptr, type};
    if (normalizeMonads && owners.empty() && afterScopes.empty())
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(result.data);
            phi && phi->getParent() == b.GetInsertBlock())
            phi->setMetadata("ebi.variant", llvm::MDNode::get(context, {}));
    result.logical = type;
    for (unsigned i = 0; i < shape->alternatives.size(); ++i) {
        const auto& alt = shape->alternatives[i];
        if (!alt.tuple) {
            result.fields.push_back(atomValue(alt.tag));
            continue;
        }
        Value arm{Value::Aggregate, nullptr, false, nullptr, armType(type, i),
                  {atomValue(alt.tag)}};
        for (unsigned j = 0; j < alt.fields.size(); ++j) {
            Values column;
            for (const auto& value : variants)
                column.push_back(value.fields.at(i).fields.at(j + 1));
            arm.fields.push_back(mergeValues(column, exits, alt.fields[j], loc));
        }
        result.fields.push_back(std::move(arm));
    }
    if (result.fields.size() == 1)
        return result.fields.front();
    return result;
}
} // namespace ebi::aot
