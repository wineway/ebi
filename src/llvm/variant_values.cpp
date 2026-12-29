#include "ebi/contracts.hpp"
#include "ebi/heap.hpp"
#include "emitter.hpp"

#include <algorithm>
#include <llvm/IR/Constants.h>

namespace ebi::aot {
namespace {
bool knownSuccess(const Value& value) {
    auto* status = llvm::dyn_cast_or_null<llvm::ConstantInt>(value.data);
    return status && status->isZero();
}

bool sameHead(const VariantAlternative& lhs, const VariantAlternative& rhs) {
    return lhs.tag == rhs.tag && lhs.tuple == rhs.tuple && lhs.fields.size() == rhs.fields.size();
}

} // namespace

// Inferred joins can contain overlapping refinements of a constructor.
// Share its local SSA columns, preserving the checked (correlated) union
// separately. A declared ABI still needs disjoint alternatives.
Ty Emitter::localShape(const Ty& domain, const Loc& loc) {
    auto type = expandTupleHeads(domain);
    if (type->kind == K::Adt)
        return ty(K::Union, {}, layoutAlternatives(type, loc, LayoutView::Runtime));
    if (type->kind != K::Union || type->layout || variantShape(type))
        return type;
    Types arms;
    for (const auto& arm : type->args) {
        auto shape = variantShape(arm);
        if (!shape || shape->alternatives.size() != 1)
            return type;
        const auto& alt = shape->alternatives.front();
        auto at = std::ranges::find_if(
            arms, [&](const Ty& other) { return sameHead(alt, *variantAlternative(other)); });
        if (at == arms.end())
            arms.push_back(arm);
        else if (alt.tuple) {
            auto fields = (*at)->args;
            for (size_t i = 1; i < fields.size(); ++i)
                fields[i] = unionOf({fields[i], arm->args[i]});
            *at = withArgs(*at, std::move(fields));
        }
    }
    return arms.size() == 1 ? arms.front() : ty(K::Union, {}, std::move(arms));
}

// Narrow a copy at each use. The ordinal still indexes the physical
// columns. Each live column retains its own intersection with the checked
// path, even when no constructor has been eliminated entirely.
void Emitter::refineValue(Value& item, const Ty& domain, const Loc& loc) {
    if (item.kind == Value::Numeric &&
        (integerDomain(domain) || numericUnion(domain) || domain->kind == K::Float)) {
        item = numericColumn(std::move(item), domain, loc);
        return;
    }
    // The status convention uses atom identifiers. An enum uses its
    // declared order. Only a checked Boolean use can observe either as i1.
    if (item.kind == Value::Variant && item.type && booleanType(domain)) {
        V* bit = nullptr;
        for (unsigned i = 0; i < item.fields.size(); ++i) {
            const auto& arm = variantArm(item.type, i);
            if (!booleanType(arm) || arm->kind != K::Literal || !subtype(arm, domain))
                continue;
            if (arm->name == "true")
                bit = b.CreateICmpEQ(item.data, b.getInt32(i));
            else if (!bit)
                bit = b.getFalse();
        }
        if (!bit)
            reject(loc, "no live Boolean constructor in " + show(item.type));
        item = {Value::Bool, bit};
    }
    if ((item.kind == Value::Atom || item.kind == Value::Bool) && subtype(domain, ty(K::Atom))) {
        if (item.kind == Value::Atom && booleanType(domain))
            item = {Value::Bool, b.CreateICmpEQ(item.data, b.getInt32(atomId("true")))};
        item.logical = domain;
        return;
    }
    if (item.kind == Value::Int && item.integerFacts && integerDomain(domain)) {
        item.integerFacts = meet(item.integerFacts, domain);
        item.logical = domain;
        return;
    }
    if (item.kind == Value::Aggregate && domain->kind == K::Product &&
        domain->args.size() == item.fields.size()) {
        for (size_t i = 0; i < item.fields.size(); ++i)
            refineValue(item.fields[i], domain->args[i], loc);
        item.logical = domain;
        return;
    }
    if (item.kind != Value::Variant || !item.type || equal(item.type, domain) ||
        domain->kind == K::Adt || domain->kind == K::Bottom || contains(domain, K::Var))
        return;
    Types arms;
    std::vector<unsigned> selected;
    for (unsigned i = 0; i < item.fields.size(); ++i) {
        const auto& arm = variantArm(item.type, i);
        auto intersection = meet(arm, domain);
        if (intersection->kind == K::Bottom)
            continue;
        refineValue(item.fields[i], intersection, loc);
        item.fields[i].logical = std::move(intersection);
        selected.push_back(i);
        arms.push_back(arm);
    }
    if (selected.empty())
        reject(loc, "no live constructor for " + show(domain));
    if (selected.size() == 1) {
        auto chosen = std::move(item.fields[selected.front()]);
        item = std::move(chosen);
    } else if (selected.size() < item.fields.size()) {
        Value narrowed{Value::Variant, b.getInt32(0), false, nullptr,
                       ty(K::Union, {}, std::move(arms))};
        for (unsigned i = 0; i < selected.size(); ++i) {
            unsigned source = selected[i];
            if (i)
                narrowed.data = b.CreateSelect(b.CreateICmpEQ(item.data, b.getInt32(source)),
                                               b.getInt32(i), narrowed.data);
            narrowed.fields.push_back(std::move(item.fields[source]));
        }
        item = std::move(narrowed);
    }
    item.logical = domain;
}

// The Result status convention uses the same module-local identifier for
// every atom, including the two atoms held in Boolean SSA columns.
V* Emitter::atomCode(const Value& value, const Loc& loc) {
    if (value.kind == Value::Atom)
        return value.data;
    if (value.kind == Value::Bool) {
        auto* yes = b.getInt32(atomId("true"));
        auto* no = b.getInt32(atomId("false"));
        return b.CreateSelect(value.data, yes, no);
    }
    if (value.kind == Value::Variant && !value.fields.empty()) {
        V* id = atomCode(value.fields.front(), loc);
        for (unsigned i = 1; i < value.fields.size(); ++i) {
            auto* next = atomCode(value.fields[i], loc);
            id = b.CreateSelect(b.CreateICmpEQ(value.data, b.getInt32(i)), next, id);
        }
        return id;
    }
    reject(loc, "expected an atom for the native status");
}

// Restore the status convention when an ordinary tagged value flows to a
// Result return. Only the success edge can subsequently publish the payload.
Value Emitter::asResult(const Value& value, const Loc& loc) {
    // Check the literal alternatives before translating the selected
    // ordinal into a status. A computed tag is never itself a status.
    if (auto heads = value.tupleHeadDomain(); heads && heads->kind == K::Union)
        return asResult(asVariant(value, current->source.output, loc), loc);
    Value result{Value::Result};
    Values payloads;
    std::vector<V*> selected;
    auto status = [&](const Value& item, V* chosen) -> V* {
        if (item.kind == Value::Atom && current->command && item.logical &&
            item.logical->kind == K::Literal && item.logical->name == "ok") {
            payloads.push_back(item);
            selected.push_back(chosen);
            return b.getInt32(Success);
        }
        if (item.kind != Value::Aggregate || item.fields.size() != 2)
            reject(loc, "invalid native Result shape");
        const auto& name = item.fields.front().logical;
        if (!name || name->kind != K::Literal)
            reject(loc, "a Result needs a known constructor");
        if (name->name == "error")
            return atomCode(item.fields[1], loc);
        if (name->name != "ok" || current->command)
            reject(loc, "invalid native Result success");
        payloads.push_back(item.fields[1]);
        selected.push_back(chosen);
        return b.getInt32(Success);
    };
    if (value.kind == Value::Variant) {
        for (unsigned i = 0; i < value.fields.size(); ++i) {
            auto* chosen = b.CreateICmpEQ(value.data, b.getInt32(i));
            auto* code = status(value.fields[i], chosen);
            result.data = i ? b.CreateSelect(chosen, code, result.data) : code;
        }
    } else
        result.data = status(value, b.getTrue());
    if (!result.data)
        reject(loc, "empty native Result");
    if (payloads.size() > 1)
        result.fields.push_back(mergeValues(payloads, JoinEdges(selected), current->payload, loc));
    else
        result.fields = std::move(payloads);
    result.logical = value.logical;
    return result;
}

// Pattern matching and element/2 can observe a column shared by several
// constructors. Do not force unrelated columns to have a common format.
Value Emitter::tupleField(const Value& value, size_t field, llvm::ArrayRef<unsigned> choices,
                          const Loc& loc) {
    if (value.kind == Value::Result && !value.fields.empty() && !knownSuccess(value)) {
        auto type = value.domain();
        if (!type || !statusUnion(type))
            reject(loc, "missing Result shape in tuple projection");
        return tupleField(asVariant(value, type, loc), field, choices, loc);
    }
    if (value.kind != Value::Variant) {
        const auto& tuple = logicalTuple(value, loc);
        if (field >= tuple.fields.size())
            reject(loc, "invalid projection");
        return tuple.fields[field];
    }

    Values column;
    Types domains;
    std::vector<V*> predicates;
    auto add = [&](unsigned i) {
        auto type = variantArm(value.type, i);
        const auto& tuple = value.fields.at(i);
        if (type->kind != K::Product || tuple.kind != Value::Aggregate ||
            tuple.fields.size() != type->args.size() || field >= tuple.fields.size())
            reject(loc, "tuple observation needs a proven alternative");
        column.push_back(tuple.fields[field]);
        domains.push_back(type->args[field]);
        predicates.push_back(b.CreateICmpEQ(value.data, b.getInt32(i)));
    };
    if (choices.empty()) {
        for (unsigned i = 0; i < value.fields.size(); ++i)
            add(i);
    } else
        std::ranges::for_each(choices, add);
    return mergeValues(column, JoinEdges(predicates), unionOf(std::move(domains)), loc);
}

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
    if (value.kind == Value::Variant && value.fields.size() > 1) {
        const auto arity = value.fields.front().fields.size();
        if (std::ranges::all_of(value.fields, [&](const Value& item) {
                return item.kind == Value::Aggregate && item.fields.size() == arity;
            })) {
            Value tuple{Value::Aggregate};
            for (size_t i = 0; i < arity; ++i)
                tuple.fields.push_back(tupleField(value, i, {}, loc));
            return tuple;
        }
    }
    reject(loc, "tuple observation needs a proven alternative");
}

// A declared aggregate can also occupy local SSA columns. Its native
// image verifies every explicit layout and constructor, independently of
// eligibility for scalar-slot calls.
std::optional<VariantShape> Emitter::columnShape(const Ty& type, const Loc& loc) {
    if (auto shape = variantShape(type))
        return shape;
    if (!type || type->kind != K::Union || type->args.empty())
        return {};
    auto declared = [](this auto&& self, const Ty& t) -> bool {
        return t->layout || std::ranges::any_of(t->args, self);
    };
    if (!declared(type))
        return {};
    VariantShape shape{{}, type->origins};
    for (const auto& arm : type->args) {
        auto alt = taggedAlternative(arm);
        if (!alt)
            return {};
        shape.alternatives.push_back(std::move(*alt));
    }
    imageLayout(type, loc);
    return shape;
}

// Adapt an already evaluated value to the consumer's complete shape. This
// is also used on incoming edges immediately before their terminators: no
// payload loads, checked conversions, resource operations or branches here.
Value Emitter::asVariant(const Value& value, const Ty& type, const Loc& loc) {
    auto shape = columnShape(type, loc);
    if (!shape)
        reject(loc, "requires an unambiguous closed variant shape");
    const auto& arms = shape->alternatives;
    Value result{Value::Variant, nullptr, false, nullptr, type};
    result.logical = type;

    auto zero = [&](auto&& self, const Ty& field) -> Value {
        if (field->kind == K::Name && resourceHandle(base(field))) {
            auto raw = base(field);
            Value v{heapCell(raw) ? Value::Cell : Value::Buffer, b.getInt64(0), false, nullptr,
                    raw};
            v.writableBytes = true;
            v.inactiveHandle = true;
            return v;
        }
        if (field->kind == K::Fun)
            return {Value::Callback, nullptr, false, nullptr, field};
        // A preceding literal pattern can split one integer domain into
        // disjoint intervals. They still share one local integer column.
        if (integerDomain(field)) {
            Value absent{Value::Int, b.getInt1(false)};
            absent.integerFacts = ty(K::Bottom);
            return absent;
        }
        if (field->kind == K::Float)
            return {Value::Float, llvm::Constant::getNullValue(storage(field, loc))};
        // Only the outer tag is observable here. The join supplies zeros
        // for the other numeric formats without imposing an ABI width.
        if (numericUnion(field))
            return self(self, field->args.front());
        if (booleanType(field))
            return {Value::Bool, b.getFalse()};
        if (specialization.tupleScope && field->kind == K::Binary) {
            Value bytes{Value::Bytes, llvm::Constant::getNullValue(b.getPtrTy()), false,
                        b.getInt64(0), field};
            bytes.literalBytes = true;
            return bytes;
        }
        if (field->kind == K::Literal)
            return atomValue(field->name);
        if (field->kind == K::Atom)
            return {Value::Atom, b.getInt32(0)};
        if (field->kind == K::Adt)
            return self(self, localShape(field, loc));
        if (field->kind == K::Union && columnShape(field, loc)) {
            Value sum{Value::Variant, b.getInt32(0), false, nullptr, field};
            for (const auto& arm : field->args)
                sum.fields.push_back(self(self, arm));
            return sum;
        }
        if (field->kind == K::Product) {
            Value tuple{Value::Aggregate, nullptr, false, nullptr, field};
            for (const auto& child : field->args)
                tuple.fields.push_back(self(self, child));
            return tuple;
        }
        reject(loc, "no inactive representation for " + show(field));
    };

    if (value.kind == Value::Variant && sameNativeType(value.type, type) &&
        value.fields.size() == arms.size())
        return value;
    auto targets =
        type->kind == K::Union ? llvm::ArrayRef<Ty>(type->args) : llvm::ArrayRef<Ty>(type);
    auto [ordinal, present] = selectVariant(value, targets, loc);
    result.data = ordinal;
    for (unsigned i = 0; i < arms.size(); ++i) {
        const auto& alt = arms[i];
        if (auto it = present.find(i); it != present.end())
            result.fields.push_back(std::move(it->second));
        else if (alt.tuple) {
            Value tuple{Value::Aggregate,    nullptr, false, nullptr, variantArm(type, i),
                        {atomValue(alt.tag)}};
            for (const auto& field : alt.fields)
                tuple.fields.push_back(zero(zero, field));
            result.fields.push_back(std::move(tuple));
        } else
            result.fields.push_back(atomValue(alt.tag));
    }
    return result;
}
} // namespace ebi::aot
