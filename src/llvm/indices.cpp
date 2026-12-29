#include "ebi/contracts.hpp"
#include "ebi/entry_indices.hpp"
#include "emitter.hpp"

#include <functional>

namespace ebi::aot {
// A finite union is represented by one natural number. Keep the original
// alternatives until the ordinary entry has validated their disjunction.
Ty scalarDomain(const Ty& source) {
    // Preserve the extent of a native integer vector. Ordinary erasure
    // would turn it into a list and lose its boundary length check.
    if (indexedVector(source))
        return source;
    auto domain = base(source);
    return finUnion(domain) ? natural() : domain;
}

void Emitter::validateIndices(const Values& inputs) {
    const auto& fn = current->source;
    std::map<std::string, Value> indices;
    auto unsupported = [&](const Ty& type) {
        fail(type->loc.file.empty() ? fn.loc : type->loc,
             "E_EXPORT: LLVM cannot recover " + show(type) + " at " + label(fn.sourceKey));
    };
    auto bind = [&](const Ty& term, const Value& value) {
        if (term->kind != K::Value)
            return;
        if (value.kind != Value::Int)
            unsupported(term);
        indices.try_emplace(term->name, value);
    };

    // Establish the complete substitution first. A bound may refer to a
    // parameter appearing later. Never infer a bound from the member itself.
    for (size_t i = 0; i < inputs.size(); ++i) {
        const auto& value = inputs[i];
        auto type = fn.inputs[i];
        while (modeType(type))
            type = type->args[0];
        if (value.kind == Value::View && value.type->args.size() == 2)
            bind(value.type->args[0], {Value::Int, value.length});
        while (type->kind == K::Val) {
            bind(type->args[0], value);
            type = type->args[1];
        }
        if (type->kind == K::Nat)
            bind(type->args[0], value);
    }

    std::function<Value(const Ty&)> index = [&](const Ty& term) -> Value {
        if (term->kind == K::Integer)
            return constant(term->name, fn.loc);
        if (term->kind == K::Value) {
            if (auto it = indices.find(term->name); it != indices.end())
                return it->second;
        }
        if (term->kind == K::Calc && term->name == "succ")
            return arithmetic("+", index(term->args[0]), constant("1", fn.loc), fn.loc);
        if (term->kind == K::Calc && term->args.size() == 2) {
            auto left = index(term->args[0]);
            auto right = index(term->args[1]);
            if (term->name == "add")
                return arithmetic("+", left, right, fn.loc);
            if (term->name == "mul")
                return arithmetic("*", left, right, fn.loc);
            if (term->name == "sub") {
                require(compare(">=", left, right, fn.loc), BadArgument);
                return arithmetic("-", left, right, fn.loc);
            }
        }
        unsupported(term);
        llvm_unreachable("invalid dependent index");
    };

    // Recover names before checking membership, including a bound that
    // appears only in a later erased argument.
    EntryIndices erased;
    if (fn.contract) {
        for (const auto& parameter : fn.contract->inputs) {
            auto type = parameter.type;
            while (type->kind == K::Val)
                type = type->args[1];
            if (type->kind == K::Prop)
                unsupported(type);
        }
        std::set<std::string> known;
        for (const auto& [name, _] : indices)
            known.insert(name);
        erased = entryIndices(*fn.contract, std::move(known));
        for (const auto& [name, term] : erased.bindings)
            indices.emplace(name, index(term));
    }

    for (size_t i = 0; i < inputs.size(); ++i) {
        const auto& value = inputs[i];
        auto type = fn.inputs[i];
        while (modeType(type))
            type = type->args[0];
        while (type->kind == K::Val) {
            require(compare("=:=", value, index(type->args[0]), fn.loc), BadArgument);
            type = type->args[1];
        }
        if (type->kind == K::Nat) {
            require(compare("=:=", value, index(type->args[0]), fn.loc), BadArgument);
        } else if (type->kind == K::Fin) {
            require(compare("<", value, index(type->args[0]), fn.loc), BadArgument);
        } else if (finUnion(type)) {
            V* member = b.getFalse();
            for (const auto& alternative : type->args)
                member =
                    b.CreateOr(member, compare("<", value, index(alternative->args[0]), fn.loc));
            require(member, BadArgument);
        } else if (value.kind == Value::View && type->args.size() == 2) {
            auto expected = index(type->args[0]);
            require(compare("=:=", {Value::Int, value.length}, expected, fn.loc), Length);
        } else if (requiresIndexEvidence(type, fn.loc))
            unsupported(type);
    }

    // Even a nullary runtime entry may have logical parameters. Ordinary
    // callers supply no evidence, so reconstruct each premise at the boundary.
    for (const auto& term : erased.naturals)
        require(compare(">=", index(term), constant("0", fn.loc), fn.loc), BadArgument);
    for (const auto& type : erased.premises) {
        if (type->args.size() != 2)
            unsupported(type);
        auto lhs = index(type->args[0]);
        auto rhs = index(type->args[1]);
        auto op = type->name == "eq"   ? "=:="
                  : type->name == "ne" ? "=/="
                  : type->name == "lt" ? "<"
                  : type->name == "le" ? "=<"
                                       : nullptr;
        if (!op)
            unsupported(type);
        require(compare(op, lhs, rhs, fn.loc), BadArgument);
    }
}
} // namespace ebi::aot
