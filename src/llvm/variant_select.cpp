#include "../runtime/cell_format.hpp"
#include "emitter.hpp"

#include <algorithm>
#include <llvm/IR/Constants.h>

namespace ebi::aot {
namespace {
// The ordinal already indexes the checked source columns. A permutation
// or a many-to-one mapping can be looked up without accessing any payload.
// Keep larger mappings in read-only memory. Extracting a variable lane of
// a constant LLVM vector can copy the entire vector to the native stack.
V* remapOrdinal(llvm::IRBuilder<>& b, V* index, llvm::ArrayRef<uint32_t> ordinals,
                size_t destinations, const Loc& loc) {
    if (auto* known = llvm::dyn_cast<llvm::ConstantInt>(index)) {
        if (known->getZExtValue() >= ordinals.size())
            fail(loc, "E_LLVM_UNSUPPORTED: invalid source ordinal");
        return b.getInt32(ordinals[known->getZExtValue()]);
    }
    if (std::ranges::all_of(ordinals, [&](unsigned n) { return n == ordinals.front(); }))
        return b.getInt32(ordinals.front());
    if (ordinals.size() == 2)
        return b.CreateSelect(b.CreateIsNull(index), b.getInt32(ordinals[0]),
                              b.getInt32(ordinals[1]));

    auto* slot = b.getIntNTy(8 * runtime::tagBytes(destinations));
    std::vector<llvm::Constant*> entries;
    for (auto target : ordinals)
        entries.push_back(llvm::ConstantInt::get(slot, target));
    auto* array = llvm::ArrayType::get(slot, ordinals.size());
    auto* table = new llvm::GlobalVariable(*b.GetInsertBlock()->getModule(), array, true,
                                           llvm::GlobalValue::PrivateLinkage,
                                           llvm::ConstantArray::get(array, entries), "ordinals");
    table->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    auto* offset = b.CreateZExt(index, b.getInt64Ty());
    auto* ptr = b.CreateInBoundsGEP(array, table, {b.getInt64(0), offset});
    return b.CreateZExtOrTrunc(b.CreateLoad(slot, ptr), b.getInt32Ty());
}

// A status has one payload column and one atom identity, even if several
// source clauses refine the payload or admit distinct error atoms.
Ty statusField(const Ty& type, std::string_view tag) {
    if (!type)
        return {};
    Types fields;
    auto add = [&](const Ty& t) {
        if (t->kind == K::Product && t->args.size() == 2 && t->args[0]->kind == K::Literal &&
            t->args[0]->name == tag)
            fields.push_back(t->args[1]);
    };
    if (type->kind == K::Union)
        std::ranges::for_each(type->args, add);
    else
        add(type);
    return fields.empty() ? Ty{} : unionOf(std::move(fields));
}
} // namespace

// Only needed if one source constructor straddles several disjoint arms.
// The source is already checked. Classify its initialized SSA columns
// without re-evaluating the source expression or introducing an error edge.
V* Emitter::memberOf(const Value& item, const Ty& source, const Ty& target, const Loc& loc) {
    if (subtype(source, target))
        return b.getTrue();
    if (meet(source, target)->kind == K::Bottom)
        return b.getFalse();
    if (item.kind == Value::Int && integerDomain(target))
        return fits(item, target, loc);
    if (item.kind == Value::Numeric)
        return numericMember(item, target, loc);
    if (item.kind == Value::Variant) {
        V* matched = nullptr;
        for (unsigned i = 0; i < item.fields.size(); ++i) {
            const auto& arm = variantArm(item.type, i);
            auto* field = memberOf(item.fields[i], arm, target, loc);
            if (field == b.getFalse())
                continue;
            auto* test = b.CreateICmpEQ(item.data, b.getInt32(i));
            if (field != b.getTrue())
                test = b.CreateAnd(test, field);
            matched = matched ? b.CreateOr(matched, test) : test;
        }
        return matched ? matched : b.getFalse();
    }
    if (target->kind == K::Union) {
        V* matched = nullptr;
        for (const auto& arm : target->args) {
            auto* test = memberOf(item, source, arm, loc);
            matched = matched ? b.CreateOr(matched, test) : test;
        }
        return matched;
    }
    if (target->kind == K::Literal)
        return compare("=:=", item, atomValue(target->name), loc);
    if (target->kind == K::Product) {
        if (item.kind == Value::Result && statusUnion(source))
            return memberOf(asVariant(item, source, loc), source, target, loc);
        auto tuple = logicalTuple(item, loc);
        if (tuple.fields.size() != target->args.size())
            return b.getFalse();
        V* matched = nullptr;
        for (size_t j = 0; j < tuple.fields.size(); ++j) {
            Types fields;
            auto add = [&](const Ty& t) {
                if (t->kind == K::Product && t->args.size() == tuple.fields.size())
                    fields.push_back(t->args[j]);
            };
            if (source->kind == K::Union)
                std::ranges::for_each(source->args, add);
            else
                add(source);
            if (fields.empty())
                reject(loc, "missing native field domain");
            auto* test =
                memberOf(tuple.fields[j], unionOf(std::move(fields)), target->args[j], loc);
            if (test == b.getTrue())
                continue;
            matched = matched ? b.CreateAnd(matched, test) : test;
        }
        return matched ? matched : b.getTrue();
    }
    reject(loc, "cannot distinguish " + show(target) + " in " + show(source));
}

// Expand a checked finite tag in place. Keep the product that supplied
// each field domain, including repeated heads with different payloads.
Ty Emitter::expandTupleHeads(const Ty& type) {
    auto split = [](const Ty& tuple) {
        if (tuple->kind != K::Product || !tuple->name.empty() || tuple->layout ||
            tuple->args.empty())
            return false;
        const auto& tags = tuple->args.front();
        return tags->kind == K::Union && !tags->args.empty() &&
               std::ranges::all_of(tags->args,
                                   [](const Ty& tag) { return tag->kind == K::Literal; });
    };
    const bool sum = type->kind == K::Union;
    if (type->layout || (sum ? std::ranges::none_of(type->args, split) : !split(type)))
        return type;
    Types arms;
    auto add = [&](const Ty& tuple) {
        if (!split(tuple)) {
            arms.push_back(tuple);
            return;
        }
        for (const auto& tag : tuple->args.front()->args) {
            auto fields = tuple->args;
            fields.front() = tag;
            arms.push_back(withArgs(tuple, std::move(fields)));
        }
    };
    if (sum)
        std::ranges::for_each(type->args, add);
    else
        add(type);
    return ty(K::Union, {}, std::move(arms));
}

// A computed tuple head has already been evaluated. Split only its
// checked source domain, retaining the other fields and their correlations.
// The ordinary constructor mapping below must still prove each delivery.
std::pair<V*, Values> Emitter::tupleAlternatives(const Value& value, const Ty& heads,
                                                 const Loc& loc) {
    const auto& source = value.domain();
    auto literal = [](const Ty& t) {
        return t->kind == K::Literal;
    };
    if (value.data || !source || heads->args.empty() || !std::ranges::all_of(heads->args, literal))
        reject(loc, "a tuple tag needs a finite set of atoms");
    auto expanded = expandTupleHeads(source);
    if (expanded->kind != K::Union || expanded->layout)
        reject(loc, "expected a finite set of ordinary tuple alternatives");
    std::map<std::string, Types> products;
    for (const auto& tuple : expanded->args) {
        if (tuple->kind != K::Product || !tuple->name.empty() || tuple->layout ||
            tuple->args.size() != value.fields.size() || !literal(tuple->args.front()))
            reject(loc, "expected an ordinary tuple with a checked tag");
        products[tuple->args.front()->name].push_back(tuple);
    }
    if (products.size() != heads->args.size())
        reject(loc, "inconsistent tuple tag domains");

    auto label = value.fields.front();
    label.logical = heads;
    auto labels = asVariant(label, heads, loc);
    Values arms;
    for (const auto& tag : heads->args) {
        auto found = products.find(tag->name);
        if (found == products.end())
            reject(loc, "missing tuple source for " + tag->name);
        Value arm{Value::Aggregate};
        arm.logical = unionOf(std::move(found->second));
        arm.fields = value.fields;
        arm.fields.front() = atomValue(tag->name);
        arms.push_back(std::move(arm));
    }
    return {labels.data, std::move(arms)};
}

Emitter::VariantSelection Emitter::selectVariant(const Value& value, llvm::ArrayRef<Ty> targets,
                                                 const Loc& loc) {
    // Recover every incoming constructor, including the two edges of a
    // status. A bare atom has arity zero and {tag} has arity one.
    V* sourceTag = b.getInt32(0);
    Values inputs;
    if (value.kind == Value::Variant) {
        if (!value.type || value.fields.empty() ||
            value.fields.size() != (value.type->kind == K::Union ? value.type->args.size() : 1))
            reject(loc, "invalid variant alternative count");
        sourceTag = value.data;
        inputs = value.fields;
        for (unsigned i = 0; i < inputs.size(); ++i) {
            const auto& arm = variantArm(value.type, i);
            auto& domain = inputs[i].logical;
            if (!domain || !subtype(domain, arm))
                domain = arm;
        }
    } else if (value.kind == Value::Result || value.kind == Value::Command) {
        auto* fixed = llvm::dyn_cast<llvm::ConstantInt>(value.data);
        auto add = [&](const std::string& tag, Value payload) {
            auto domain = statusField(value.domain(), tag);
            if (!domain)
                domain = payload.domain();
            Ty type;
            if (domain) {
                type = ty(K::Product, {}, {atom(tag), domain});
                payload.logical = domain;
                if (booleanType(domain))
                    refineValue(payload, domain, loc);
            }
            inputs.push_back({Value::Aggregate,
                              nullptr,
                              false,
                              nullptr,
                              type,
                              {atomValue(tag), std::move(payload)}});
        };
        if (!fixed || fixed->isZero()) {
            if (value.kind == Value::Command)
                inputs.push_back(atomValue("ok"));
            else if (!value.fields.empty())
                add("ok", value.fields.front());
        }
        if (!fixed || !fixed->isZero())
            add("error", {Value::Atom, value.data});
        if (inputs.size() == 2)
            sourceTag = b.CreateZExt(b.CreateIsNotNull(value.data), b.getInt32Ty());
    } else if (auto heads = value.tupleHeadDomain(); heads && heads->kind == K::Union) {
        std::tie(sourceTag, inputs) = tupleAlternatives(value, heads, loc);
    } else if (value.kind == Value::Bool &&
               (!value.domain() || value.domain()->kind != K::Literal)) {
        inputs = {atomValue("false"), atomValue("true")};
        sourceTag = b.CreateZExt(value.data, b.getInt32Ty());
    } else if (value.kind == Value::Atom && value.domain() && value.domain()->kind == K::Union) {
        for (const auto& member : value.domain()->args) {
            if (member->kind != K::Literal)
                reject(loc, "an open atom has no constructor ordinal");
            if (!inputs.empty())
                sourceTag =
                    b.CreateSelect(b.CreateICmpEQ(value.data, b.getInt32(atomId(member->name))),
                                   b.getInt32(inputs.size()), sourceTag);
            inputs.push_back(atomValue(member->name));
        }
    } else
        inputs.push_back(value);
    if (inputs.empty() || targets.empty())
        reject(loc, "empty native variant");

    using Head = std::pair<std::string, size_t>;
    std::map<Head, std::vector<unsigned>> groups;
    for (unsigned i = 0; i < targets.size(); ++i) {
        auto alt = taggedAlternative(targets[i]);
        if (!alt)
            reject(loc, "missing native constructor");
        groups[{alt->tag, targets[i]->args.size()}].push_back(i);
    }
    std::map<unsigned, std::vector<unsigned>> incoming;
    std::vector<uint32_t> ordinals;
    std::map<unsigned, V*> splits;
    bool unchanged = true;
    for (unsigned i = 0; i < inputs.size(); ++i) {
        const auto& item = inputs[i];
        auto source = item.domain();
        const bool tuple = item.kind == Value::Aggregate;
        if ((tuple && (item.fields.empty() || (item.data && (!item.type || !record(item.type))))) ||
            (!tuple && item.kind != Value::Atom && item.kind != Value::Bool))
            reject(loc, "unsupported variant representation");
        auto literal = (tuple ? item.fields.front() : item).domain();
        if ((!literal || literal->kind != K::Literal) && source && taggedAlternative(source))
            literal = tuple ? source->args.front() : source;
        if (!literal || literal->kind != K::Literal)
            reject(loc, "variant constructor requires a literal head");
        auto found = groups.find({literal->name, item.fields.size()});
        if (found == groups.end())
            reject(loc, "unknown native constructor " + literal->name);

        // A head with multiple alternatives needs the checked product
        // domain. The target shape has already proved pairwise disjointness.
        const auto& group = found->second;
        if (source && source->kind == K::Union) {
            // An instantiated constructor can carry its enclosing sum as
            // its logical type. Its literal head refines that sum.
            Types live;
            for (const auto& arm : source->args) {
                auto alt = taggedAlternative(arm);
                if (alt && alt->tag == literal->name && arm->args.size() == item.fields.size())
                    live.push_back(arm);
            }
            if (live.empty())
                reject(loc, "missing " + literal->name + " alternative in " + show(source));
            source = unionOf(std::move(live));
        }
        bool known = source && (taggedAlternative(source) || source->kind == K::Union) &&
                     !(specialization.tupleScope && contains(source, K::Var));
        if (!known && group.size() != 1)
            reject(loc, "ambiguous variant edge for " + literal->name);
        std::vector<unsigned> choices;
        Types admitted;
        for (auto target : group) {
            if (known && group.size() > 1 && meet(source, targets[target])->kind == K::Bottom)
                continue;
            choices.push_back(target);
            admitted.push_back(targets[target]);
        }
        if (choices.empty())
            reject(loc, "no " + literal->name + " alternative admits " + show(source));
        if (known) {
            auto destination =
                admitted.size() == 1 ? admitted.front() : unionOf(std::move(admitted));
            if (!subtype(source, destination) || !preservesRecords(source, destination))
                reject(loc, "cannot forward " + show(source) + " into " + show(destination));
        }
        for (auto target : choices)
            incoming[target].push_back(i);
        ordinals.push_back(choices.back());
        unchanged &= i == choices.back();
        if (choices.size() > 1) {
            V* selected = b.getInt32(choices.back());
            for (auto target : llvm::drop_end(choices))
                selected = b.CreateSelect(memberOf(item, source, targets[target], loc),
                                          b.getInt32(target), selected);
            splits.emplace(i, selected);
        }
    }

    VariantSelection result;
    result.ordinal =
        unchanged ? sourceTag : remapOrdinal(b, sourceTag, ordinals, targets.size(), loc);
    for (const auto& [i, selected] : splits)
        result.ordinal = inputs.size() == 1
                             ? selected
                             : b.CreateSelect(b.CreateICmpEQ(sourceTag, b.getInt32(i)), selected,
                                              result.ordinal);

    // Distinct refinements may coalesce into a single destination. Select
    // using the original ordinal while the choice is still observable.
    for (const auto& [target, indices] : incoming) {
        Values items;
        std::vector<V*> predicates;
        for (auto i : indices) {
            const bool shared = splits.contains(i);
            auto item = shared ? inputs[i] : std::move(inputs[i]);
            if (item.kind == Value::Aggregate) {
                if (item.fields.size() != targets[target]->args.size())
                    reject(loc, "invalid variant payload arity");
                if (record(targets[target]) &&
                    (!item.type || !preservesRecords(item.type, targets[target])))
                    reject(loc, "variant requires the declared native record");
                if (shared)
                    refineValue(item, targets[target], loc);
                item.type = targets[target];
            }
            item.logical = targets[target];
            items.push_back(std::move(item));
            if (indices.size() > 1)
                predicates.push_back(b.CreateICmpEQ(sourceTag, b.getInt32(i)));
        }
        result.arms.emplace(target, items.size() == 1 ? std::move(items.front())
                                                      : mergeValues(items, JoinEdges(predicates),
                                                                    targets[target], loc));
    }
    return result;
}
} // namespace ebi::aot
