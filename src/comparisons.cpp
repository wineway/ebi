#include "ebi/checker.hpp"
#include "ebi/numbers.hpp"
#include "map_types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace ebi {
namespace {
// A constructor with a throwing field has no normal value. The comparison
// still has to check the other operands, including nested numeric literals.
Ty comparisonShape(const Ty& type, const Node& source) {
    if (!source || type->kind != K::Bottom)
        return type;
    if (source->op == Op::Map)
        return ty(K::Map);
    if (source->op != Op::Tuple && source->op != Op::Cons)
        return type;
    Types fields;
    for (auto& field : source->args)
        fields.push_back(comparisonShape(field->type, field));
    return ty(source->op == Op::Tuple ? K::Product : K::Cons, {}, std::move(fields));
}

struct Operand {
    Ty type;
    // Only a literal at this syntactic position gets a contextual type.
    // Do not look through bindings, calls, projections or computed values.
    Node source;
    bool direct{true};
    const Env* scope{};

    Operand alternative(const Ty& arm) const { return {base(arm), source, direct, scope}; }

    Operand field(size_t index) const {
        Node child;
        if (source && !source->sourceConstraint &&
            (source->op == Op::Tuple || source->op == Op::Cons))
            child = source->args.at(index);
        return {base(type->args.at(index)), child, direct, scope};
    }

    bool literal() const {
        return direct && source && source->numericLiteral && !source->sourceConstraint;
    }

    bool numeric() const { return simpleInt(type) || type->kind == K::Float; }
    bool open() const {
        return type->kind == K::Any || type->kind == K::Var || type->kind == K::Meta ||
               type->kind == K::Hkt;
    }

    bool mayContainNumbers() const {
        if (numeric() || open() || type->kind == K::Tuple)
            return true;
        if (type->kind == K::Map) {
            if (type->args.empty())
                return !source || source->op != Op::Map || !source->args.empty();
            return std::ranges::any_of(type->args, [](const Ty& entry) {
                return Operand{base(entry->args[1])}.mayContainNumbers();
            });
        }
        if (type->kind == K::Difference)
            return alternative(type->args.front()).mayContainNumbers();
        if (type->kind != K::Product && type->kind != K::Cons && type->kind != K::List &&
            type->kind != K::Union)
            return false;
        return std::ranges::any_of(
            type->args, [](const Ty& part) { return Operand{base(part)}.mayContainNumbers(); });
    }

    bool hidesNumbers(const Operand& other) const {
        if (open())
            return other.mayContainNumbers();
        return type->kind == K::Tuple &&
               (other.type->kind == K::Product || other.type->kind == K::Tuple) &&
               other.mayContainNumbers();
    }

    Ty format() const { return numericFormat(type); }

    std::string describe() const {
        auto t = format();
        return show(t ? t : type);
    }
};

template <class Sources>
struct Comparison {
    const Node& op;
    Sources sources;
    // Select a single format across all alternatives before rounding any
    // literal. Visiting another union arm must not change its spelling.
    std::map<Node, Ty> literals;

    [[noreturn]] void mismatch(const Operand& left, const Operand& right) const {
        fail(op->loc, "E_NUMERIC_COMPARISON: " + op->text +
                          " requires the same numeric type, got " + left.describe() + " and " +
                          right.describe() +
                          ". Narrow the operands or convert explicitly with "
                          "ebi_num:checked/2 before comparing");
    }

    void select(const Operand& literal, const Operand& other) {
        auto target = other.format();
        auto [it, inserted] = literals.emplace(literal.source, target);
        if (!inserted && !equal(it->second, target))
            fail(op->loc, "E_NUMERIC_COMPARISON: ambiguous numeric type for literal in " +
                              op->text + ". Narrow the other operand before comparing");
    }

    struct Entry {
        Operand key, value;
    };

    enum class Keys { Same, Distinct, Unknown };
    static Keys compareKeys(const Operand& left, const Operand& right) {
        auto& x = left.source;
        auto& y = right.source;
        if (x && y && x->op == Op::Var && y->op == Op::Var && x->binding &&
            x->binding == y->binding)
            return Keys::Same;
        if ((left.type->kind == K::Literal || left.type->kind == K::Integer) &&
            equal(left.type, right.type))
            return Keys::Same;
        if (left.type->kind == K::Float && right.type->kind == K::Float) {
            if (!x || !y || x->op != Op::Float || y->op != Op::Float)
                return Keys::Unknown;
            auto a = std::strtod(x->text.c_str(), nullptr);
            auto b = std::strtod(y->text.c_str(), nullptr);
            return a == b && std::signbit(a) == std::signbit(b) ? Keys::Same : Keys::Distinct;
        }
        return mapKeysOverlap(left.type, right.type) ? Keys::Unknown : Keys::Distinct;
    }

    using Fields = std::vector<Entry>;

    // The base of an update can itself be a union. Fields in different
    // branches are alternatives, never successive writes to the same map.
    static void declaredMaps(const Ty& type, std::vector<Fields>& maps) {
        if (type->kind == K::Union) {
            for (auto& arm : type->args)
                declaredMaps(base(arm), maps);
            return;
        }
        if (type->kind == K::Difference)
            return declaredMaps(base(type->args[0]), maps);
        if (type->kind != K::Map && !Operand{type}.open())
            return;
        auto& fields = maps.emplace_back();
        if (type->kind == K::Map)
            for (auto& entry : type->args)
                fields.push_back({{entry->args[0]}, {base(entry->args[1])}});
        if (fields.empty())
            fields.push_back({{ty(K::Any)}, {ty(K::Any)}});
    }

    std::vector<Fields> entries(const Operand& operand) const {
        std::vector<Fields> maps;
        auto map = operand.source;
        if (!map || map->op != Op::Map) {
            for (auto& arm : sources(operand))
                for (auto& fields : entries(arm))
                    maps.push_back(std::move(fields));
            if (maps.empty())
                declaredMaps(operand.type, maps);
            return maps;
        }

        // Inspect possible values without asserting key presence. Only an
        // exact key match discards an older field. Values read through a
        // binding or inherited from the base of an update are already typed.
        bool direct = operand.direct && !map->sourceConstraint;
        maps.emplace_back();
        for (auto& part : map->args) {
            if (part->op != Op::Field) {
                maps = entries({base(part->type), part, false, operand.scope});
                continue;
            }
            Operand key{base(part->args[0]->type), part->args[0]};
            auto& value = part->args[1];
            for (auto& fields : maps) {
                std::erase_if(fields, [&](const Entry& field) {
                    return compareKeys(field.key, key) == Keys::Same;
                });
                fields.push_back(
                    {key, {comparisonShape(base(value->type), value), value, direct, operand.scope}});
            }
        }
        return maps;
    }

    void visitFields(const Fields& xs, const Fields& ys) {
        // A definite write to the other side's key shadows every earlier
        // possible write to that key, including those from an open base.
        std::vector<size_t> firstLeft(ys.size()), firstRight(xs.size());
        for (size_t i = 0; i < xs.size(); ++i)
            for (size_t j = 0; j < ys.size(); ++j)
                if (compareKeys(xs[i].key, ys[j].key) == Keys::Same) {
                    firstLeft[j] = i;
                    firstRight[i] = j;
                }
        for (size_t i = 0; i < xs.size(); ++i)
            for (size_t j = firstRight[i]; j < ys.size(); ++j)
                if (i >= firstLeft[j] && compareKeys(xs[i].key, ys[j].key) != Keys::Distinct)
                    visit(xs[i].value, ys[j].value);
    }

    void visit(const Operand& left, const Operand& right) {
        auto& a = left.type;
        auto& b = right.type;
        if (auto arms = sources(left); !arms.empty()) {
            for (auto& arm : arms)
                visit(arm, right);
        } else if (auto alternatives = sources(right); !alternatives.empty()) {
            for (auto& arm : alternatives)
                visit(left, arm);
        } else if (a->kind == K::Union) {
            for (auto& arm : a->args)
                visit(left.alternative(arm), right);
        } else if (b->kind == K::Union) {
            for (auto& arm : b->args)
                visit(left, right.alternative(arm));
        } else if (a->kind == K::Difference) {
            visit(left.alternative(a->args[0]), right);
        } else if (b->kind == K::Difference) {
            visit(left, right.alternative(b->args[0]));
        } else if (left.hidesNumbers(right) || right.hidesNumbers(left)) {
            mismatch(left, right);
        } else if (left.numeric() && right.numeric()) {
            if (simpleInt(a) != simpleInt(b))
                mismatch(left, right);
            if (left.literal())
                select(left, right);
            else if (right.literal())
                select(right, left);
            else if (!equal(left.format(), right.format()))
                mismatch(left, right);
        } else if (a->kind == K::Product && b->kind == K::Product &&
                   a->args.size() == b->args.size()) {
            for (size_t i = 0; i < a->args.size(); ++i)
                visit(left.field(i), right.field(i));
        } else if ((a->kind == K::Cons || a->kind == K::List) &&
                   (b->kind == K::Cons || b->kind == K::List)) {
            visit(left.field(0), right.field(0));
            if (a->kind == K::Cons || b->kind == K::Cons)
                visit(a->kind == K::Cons ? left.field(1) : left,
                      b->kind == K::Cons ? right.field(1) : right);
        } else if (a->kind == K::Map && b->kind == K::Map) {
            auto xs = entries(left), ys = entries(right);
            for (auto& x : xs)
                for (auto& y : ys)
                    visitFields(x, y);
        }
    }

    // Visit source order, without rechecking or evaluating either operand.
    // Rebuild a literal's enclosing shape too, so typed Core and the LLVM
    // field both use the selected precision.
    void apply(const Node& expression, const auto& mapResult) const {
        if (auto it = literals.find(expression); it != literals.end()) {
            auto& target = it->second;
            if (!target)
                return;
            if (simpleInt(target)) {
                if (!subtype(expression->type, target))
                    fail(expression->loc, "E_NUMERIC_RANGE: integer literal " +
                                              show(expression->type) + " does not fit " +
                                              show(target));
                expression->type = preserveNumericFormat(target, expression->type);
            } else {
                expression->type = floatLiteral(expression->text, expression->loc, target);
            }
            return;
        }
        if (expression->sourceConstraint ||
            (expression->op != Op::Tuple && expression->op != Op::Cons &&
             expression->op != Op::Map))
            return;
        auto outer = expression->type;
        auto shape = expression->stack ? outer->args.front() : outer;
        Types fields;
        for (auto& part : expression->args) {
            if (expression->op == Op::Map) {
                if (part->op != Op::Field)
                    continue;
                apply(part->args[1], mapResult);
                part->type = withArgs(part->type, {part->type->args[0], part->args[1]->type});
            } else {
                apply(part, mapResult);
                fields.push_back(part->type);
            }
        }
        if (shape->kind == K::Bottom)
            return;
        auto result = expression->op == Op::Map ? mapResult(expression)
                                                : withArgs(shape, std::move(fields));
        expression->type = expression->stack ? withArgs(outer, {result}) : result;
    }
};
} // namespace

void Checker::checkComparison(const Node& e, const Ty& lhs, const Ty& rhs, const Env& env) {
    Operand left{adtSpace(base(lhs)), e->args[0]}, right{adtSpace(base(rhs)), e->args[1]};
    left.type = comparisonShape(left.type, left.source);
    right.type = comparisonShape(right.type, right.source);
    if (left.open() && left.source->origin && right.numeric())
        missingEvidence(left.source, right.type);
    if (right.open() && right.source->origin && left.numeric())
        missingEvidence(right.source, left.type);
    // A structural map type lists required fields. A computed key or a
    // field present on just one branch can still take part in comparisons.
    // Reuse the checked sources in their original scopes, without giving
    // their literals the context of a later use.
    auto sources = [&](const Operand& value) {
        std::vector<Operand> result;
        if (!value.source || value.source->op == Op::Tuple || value.source->op == Op::Cons ||
            value.source->op == Op::Map || !contains(value.type, K::Map))
            return result;
        auto& scope = value.scope ? *value.scope : env;
        auto source = aggregateSource(value.source, scope);
        if (source && (source->op == Op::Map ||
                       (source->op == Op::Tuple && value.type->kind == K::Product &&
                        source->args.size() == value.type->args.size()) ||
                       (source->op == Op::Cons && value.type->kind == K::Cons)))
            result.push_back({value.type, source, false, &scope});
        else if (source &&
                 (source->op == Op::Var || source->op == Op::Case || source->op == Op::If)) {
            auto& arms = source->op == Op::Var ? aggregateJoins.at(source->binding)
                                               : aggregateArms.at(source);
            for (auto& arm : arms)
                result.push_back({base(arm.source->type), arm.source, false, arm.scope.get()});
        }
        return result;
    };
    Comparison comparison{e, sources};
    comparison.visit(left, right);
    if (!comparison.literals.empty())
        for (auto& operand : e->args)
            comparison.apply(operand, [&](const Node& map) { return mapResult(map, env); });
}
} // namespace ebi
