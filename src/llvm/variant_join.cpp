#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {
Value Emitter::mergeValues(const Values& values, JoinEdges exits, const Ty& expected,
                           const Loc& loc, bool localProduct) {
    if (values.empty() || values.size() != exits.size())
        reject(loc, "incomplete selection edges");
    const auto& first = values.front();
    auto all = [&](Value::Kind kind) {
        return std::ranges::all_of(values, [&](const Value& v) { return v.kind == kind; });
    };
    // Inactive edges carry inert bits and no function target. In particular
    // they must never use a capture defined in a different predecessor.
    auto blank = [&](auto&& self, const Value& item) -> Value {
        if (item.kind == Value::Callback)
            return {Value::Callback, nullptr, false, nullptr, item.type};
        if (tupleScope && item.kind == Value::Bytes && item.literalBytes) {
            Value bytes = item;
            bytes.data = llvm::Constant::getNullValue(b.getPtrTy());
            bytes.length = b.getInt64(0);
            return bytes;
        }
        if (item.kind != Value::Int && item.kind != Value::Float && item.kind != Value::Bool &&
            item.kind != Value::Atom && item.kind != Value::Result && item.kind != Value::Variant &&
            item.kind != Value::Aggregate && item.kind != Value::Command &&
            item.kind != Value::Numeric)
            reject(loc, "selection retains a branch-local resource");
        if (item.data && item.data->getType()->isPointerTy())
            reject(loc, "selection retains branch-local storage");
        Value value{item.kind,
                    item.data ? llvm::Constant::getNullValue(item.data->getType()) : nullptr,
                    item.negative, nullptr, item.type};
        value.logical = item.logical;
        if (value.kind == Value::Int)
            value.integerFacts = ty(K::Bottom);
        for (const auto& field : item.fields)
            value.fields.push_back(self(self, field));
        return value;
    };
    if (all(Value::Callback)) {
        auto target = std::ranges::find_if(
            values, [](const Value& value) { return value.callback || value.closure; });
        if (target == values.end())
            return first;
        for (const auto& item : values) {
            if (!item.callback && !item.closure)
                continue;
            if (target->closure && item.closure && target->closure->source == item.closure->source)
                continue;
            if (target->closure || item.closure)
                reject(loc, "cannot merge different local callback targets");
            if (!target->callback || !item.callback ||
                target->callback->module != item.callback->module ||
                target->callback->key != item.callback->key)
                reject(loc, "requires a known, capture-free callback target");
        }
        if (!target->closure || std::ranges::all_of(values, [&](const Value& item) {
                return item.closure == target->closure;
            }))
            return *target;

        auto closure = std::make_shared<LocalClosure>();
        closure->source = target->closure->source;
        for (const auto& [binding, field] : target->closure->captures) {
            Values column;
            for (const auto& item : values)
                column.push_back(item.closure ? item.closure->captures.at(binding)
                                              : blank(blank, field));
            closure->captures.emplace(binding, mergeValues(column, exits, field.domain(), loc));
        }
        auto result = *target;
        result.closure = std::move(closure);
        return result;
    }
    if (values.size() == 1 && (variantLayouts || specialized()))
        return first;

    auto join = [&](T* format, const char* name, auto incoming) -> V* {
        if (exits.blocks.empty()) {
            V* data = incoming(0);
            for (size_t i = 1; i < values.size(); ++i)
                data = b.CreateSelect(exits.predicates[i], incoming(i), data, name);
            return data;
        }
        auto* phi = b.CreatePHI(format, values.size(), name);
        for (size_t i = 0; i < values.size(); ++i) {
            llvm::IRBuilderBase::InsertPointGuard saved(b);
            b.SetInsertPoint(exits.blocks[i]->getTerminator());
            phi->addIncoming(incoming(i), exits.blocks[i]);
        }
        return phi;
    };

    if (tupleScope && all(Value::Bytes)) {
        for (const auto& value : values)
            if (!value.literalBytes)
                reject(loc, "tuple selection retains borrowed binary storage");
        auto result = first;
        result.data = join(b.getPtrTy(), "tuple.bytes", [&](size_t i) { return values[i].data; });
        result.length =
            join(b.getInt64Ty(), "tuple.length", [&](size_t i) { return values[i].length; });
        return result;
    }

    // BindingMerge has no separate declared type. Recover it from the
    // narrowed bindings, independently of the branch expression's result.
    auto edgeType = [&] {
        Types alternatives;
        for (const auto& value : values) {
            if (!value.domain())
                reject(loc, "missing selection edge type");
            alternatives.push_back(value.domain());
        }
        return unionOf(std::move(alternatives));
    };

    // Local, unboxed tuples keep a separate SSA column for every field.
    // Recurse at the original boundaries, including the zero-field tuple.
    auto tuple = expected;
    if (tupleScope && !tuple && first.domain() &&
        std::ranges::all_of(values, [&](const Value& item) {
            return item.domain() && equal(first.domain(), item.domain());
        }))
        tuple = first.domain();
    const bool products = localProduct || tupleScope || variantLayouts;
    if (products && !tuple && all(Value::Aggregate))
        tuple = edgeType();
    auto logical = tuple;
    // Identify finite constructor sets before considering a positional
    // merge. The same position can have unrelated types on different tags.
    Ty variant;
    if (products && all(Value::Aggregate) && tuple && tuple->kind == K::Union) {
        variant = localShape(tuple, loc);
        tuple = variant;
    }
    bool localTuple = products && all(Value::Aggregate) && tuple && !variantShape(tuple);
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
    if ((localTuple || tupleScope || variantLayouts) && all(Value::Aggregate) && tuple &&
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
        // A PHI can only promise the union of its incoming facts, even
        // when two paths refine the very same LLVM value differently.
        Value result{item.kind, item.data, sign};
        if (item.kind == Value::Int &&
            std::ranges::all_of(column, [](const Value& v) { return v.integerFacts != nullptr; })) {
            Types facts;
            for (const auto& value : column)
                facts.push_back(value.integerFacts);
            result.integerFacts = unionOf(std::move(facts));
        }
        if (std::ranges::all_of(column, [&](const Value& value) {
                return value.data == item.data && value.negative == item.negative;
            }))
            return result;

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
        result.data = join(format, "selection.value", [&](size_t i) {
            auto* data = column[i].data;
            return data->getType() == format ? data
                                             : extend(column[i], format->getIntegerBitWidth());
        });
        return result;
    };

    // The status and payload are separate SSA components. A failed bind
    // never brings a success payload of the old type into the new join.
    // A single success status cannot encode which of several disjoint
    // success constructors was chosen. Keep those ordinals through the
    // join, until a consumer actually requests a shared success payload.
    auto separateSuccesses = [&] {
        if (!expected || expected->kind != K::Union)
            return false;
        unsigned successes{};
        for (const auto& arm : expected->args)
            if (arm->kind == K::Product && !record(arm) && arm->args.size() == 2 &&
                arm->args[0]->kind == K::Literal && arm->args[0]->name == "ok")
                ++successes;
        return successes > 1 && columnShape(expected, loc).has_value();
    };
    if ((variantLayouts || specialized()) && all(Value::Result) && !separateSuccesses()) {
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
            payloads.push_back(value.fields.empty() ? blank(blank, *exemplar)
                                                    : value.fields.front());
        Ty payloadType;
        if (expected) {
            Types payloadTypes;
            auto add = [&](const Ty& alt) {
                if (alt->kind == K::Product && !record(alt) && alt->args.size() == 2 &&
                    alt->args[0]->kind == K::Literal && alt->args[0]->name == "ok")
                    payloadTypes.push_back(alt->args[1]);
            };
            if (expected->kind == K::Union)
                std::ranges::for_each(expected->args, add);
            else
                add(expected);
            if (!payloadTypes.empty())
                payloadType = unionOf(std::move(payloadTypes));
        }
        result.fields.push_back(mergeValues(payloads, exits, payloadType, loc));
        return result;
    }

    // Merge the physical columns only for the same record. Distinct tags
    // keep separate declarations and enter the ordinary variant join below.
    if (first.type && record(first.type) && std::ranges::all_of(values, [&](const Value& v) {
            return v.kind == Value::Aggregate && v.type && record(v.type) &&
                   v.type->name == first.type->name;
        })) {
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
        if (needsImage(common))
            imageLayout(common, loc);
        else
            storage(common, loc);
        Value result{Value::Aggregate, nullptr, false, nullptr, common};
        result.logical = expected ? expected : common;
        for (size_t field = 0; field < common->args.size(); ++field) {
            Values column;
            for (const auto& value : values)
                column.push_back(value.fields[field]);
            result.fields.push_back(mergeValues(column, exits, common->args[field], loc));
        }
        return result;
    }

    if (auto numeric = mergeNumeric(values, exits, expected, loc))
        return std::move(*numeric);
    bool atomUnion =
        variantLayouts && all(Value::Atom) &&
        std::ranges::any_of(values, [&](const auto& item) { return item.data != first.data; }) &&
        (!expected || (expected->kind == K::Union && variantShape(expected)));
    if (all(Value::Int) || all(Value::Float) || all(Value::Bool) || all(Value::Command) ||
        (all(Value::Atom) && !atomUnion)) {
        auto result = scalar(values);
        result.logical = expected;
        return result;
    }
    if (!variantLayouts && !tupleScope) {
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

    auto domain = expected ? expected : edgeType();
    auto type = variant ? variant : localShape(domain, loc);
    auto shape = columnShape(type, loc);
    if (!shape)
        reject(loc, "selection requires a declared native record or a closed variant");
    Values variants, indices;
    for (size_t i = 0; i < values.size(); ++i) {
        llvm::IRBuilderBase::InsertPointGuard saved(b);
        if (!exits.blocks.empty())
            b.SetInsertPoint(exits.blocks[i]->getTerminator());
        variants.push_back(asVariant(values[i], type, loc));
        indices.push_back({Value::Int, variants.back().data});
    }
    Value result{Value::Variant, scalar(indices).data, false, nullptr, type};
    if (normalizeMonads && owners.empty() && afterScopes.empty())
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(result.data);
            phi && phi->getParent() == b.GetInsertBlock())
            phi->setMetadata("ebi.variant", llvm::MDNode::get(context, {}));
    result.logical = domain;
    for (unsigned i = 0; i < shape->alternatives.size(); ++i) {
        const auto& alt = shape->alternatives[i];
        if (!alt.tuple) {
            result.fields.push_back(atomValue(alt.tag));
            continue;
        }
        Value arm{Value::Aggregate,    nullptr, false, nullptr, variantArm(type, i),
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
