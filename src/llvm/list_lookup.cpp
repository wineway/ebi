#include "ebi/contracts.hpp"
#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {
namespace {
bool cons(const RuntimeNode& x) {
    return x->op == Op::Cons && x->args.size() == 2;
}
bool var(const RuntimeNode& x, unsigned id) {
    return x->op == Op::Var && x->binding == id;
}
bool literal(const RuntimeNode& x, std::string_view number) {
    return x->op == Op::Int && x->text == number;
}
bool step(const RuntimeNode& x, unsigned index, std::string_view op, std::string_view number) {
    return x->op == Op::BinaryOp && x->text == op && x->args.size() == 2 &&
           var(x->args[0], index) && literal(x->args[1], number);
}
} // namespace

// Check the complete definition after erasure, including both clauses and
// the recursive edge. The type and function name alone specify no algorithm.
bool listLookupBody(const std::string& module, const RuntimeFunction& fn) {
    if (fn.exported || fn.checkedExport || fn.requested || fn.clauses.size() != 2 ||
        fn.inputs.size() != 2 || !fn.contract || !fn.contract->pure || !fn.contract->total ||
        !fn.contract->events.empty() ||
        std::ranges::any_of(fn.requirements, [](const auto& requirement) {
            return requirement.first != "total" && requirement.first != "pure";
        }))
        return false;
    const auto& base = fn.clauses[0];
    const auto& next = fn.clauses[1];
    if (base.patterns.size() != 2 || next.patterns.size() != 2 || !cons(base.patterns[0]) ||
        !cons(next.patterns[0]) || base.body.size() != 1 || next.body.size() != 1 ||
        !base.guards.empty() || next.guards.size() != 1 || next.guards[0].size() != 1)
        return false;
    const auto& first = base.patterns[0]->args;
    const auto& rest = next.patterns[0]->args;
    const auto& arg = next.patterns[1];
    const auto& recurse = next.body[0];
    return first[0]->op == Op::Var && first[0]->binding && var(first[1], 0) &&
           literal(base.patterns[1], "0") && var(base.body[0], first[0]->binding) &&
           var(rest[0], 0) && rest[1]->op == Op::Var && rest[1]->binding && arg->op == Op::Var &&
           arg->binding && arg->binding != rest[1]->binding &&
           step(next.guards[0][0], arg->binding, ">", "0") && recurse->op == Op::Call &&
           recurse->args.size() == 2 && recurse->target && !recurse->target->external &&
           recurse->target->module == module && recurse->target->key == fn.key &&
           var(recurse->args[0], rest[1]->binding) &&
           step(recurse->args[1], arg->binding, "-", "1");
}

Normal Emitter::listLookup(const RuntimeNode& node, Env& env) {
    const auto& loc = node->loc;
    if (node->args.size() != 2 || inGuard)
        reject(loc, "invalid list lookup operands");
    auto tail = node->args.front();
    Values elements;
    // Cons constructs the entire input before the second call argument.
    // Even an element whose value will not be returned may have effects.
    while (cons(tail)) {
        if (tail->gc || tail->stack)
            reject(tail->loc, "list lookup cannot erase a placement requirement");
        auto item = expression(tail->args[0], env);
        if (!item)
            return {};
        auto& value = *item;
        if (value.kind != Value::Int && value.kind != Value::Bool && value.kind != Value::Float &&
            value.kind != Value::Atom)
            reject(tail->loc, "list lookup requires scalar elements");
        elements.push_back(std::move(value));
        tail = tail->args[1];
    }
    if (tail->op != Op::Nil || elements.empty())
        reject(loc, "list lookup requires an explicit nonempty list");
    auto offset = expression(node->args[1], env);
    if (!offset)
        return {};
    auto& index = *offset;
    if (index.kind != Value::Int)
        reject(loc, "list lookup requires an integer index");

    const auto count = std::to_string(elements.size());
    require(compare(">=", index, constant("0", loc), loc), NoMatch);
    require(compare("<", index, constant(count, loc), loc), NoMatch);
    operations.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                            {"source", loc.str()},
                                            {"operation", "bounded list lookup"},
                                            {"value_id", node->valueId},
                                            {"index", node->args[1]->valueId},
                                            {"elements", elements.size()}});
    if (elements.size() == 1)
        return elements.front();

    // Only the checked, bounded index is narrowed to a switch operand.
    auto* key = b.CreateZExtOrTrunc(index.data, b.getInt64Ty());
    auto* join = block("lookup.join");
    auto* last = block("lookup.last");
    auto* select = b.CreateSwitch(key, last, elements.size() - 1);
    std::vector<Block*> exits;
    for (size_t i = 0; i < elements.size(); ++i) {
        auto* arm = last;
        if (i + 1 < elements.size()) {
            arm = block("lookup.item");
            select->addCase(b.getInt64(i), arm);
        }
        exits.push_back(arm);
        b.SetInsertPoint(arm);
        b.CreateBr(join);
    }
    b.SetInsertPoint(join);
    return mergeValues(elements, exits, node->type, loc);
}
} // namespace ebi::aot
