#include "emitter.hpp"

#include <llvm/IR/CFG.h>

#include <algorithm>

namespace ebi::aot {
// A value selection has one continuation. Only scalar SSA values cross
// the join, including the individual fields of a declared native record.
Value Emitter::selection(const RuntimeNode& node, Env& env) {
    const auto& loc = node->loc;
    if (failedGuard || node->clauses.empty())
        reject(loc, "invalid selection in a guard or empty selection");

    const bool scoped = node->text == "maybe";
    auto outer = env;
    Values inputs;
    if (node->op == Op::Case)
        inputs.push_back(expression(node->args.at(0), outer));

    struct Arm {
        Block* exit;
        Value result;
        Env bindings;
    };
    std::vector<Arm> arms;
    auto* join = block("selection.join");
    auto incoming = owners;
    std::vector<Owner> outgoing;
    for (const auto& clause : node->clauses) {
        auto* failure = block("selection.next");
        auto local = enterClause(clause, inputs, outer, failure);
        auto result = blockValue(clause.body, local);

        // Owner identities and conditional acquisition flags must dominate
        // the join. All normal arms may consume the same incoming owners.
        if (arms.empty()) {
            for (const auto& held : owners)
                if (std::ranges::find(incoming, held) == incoming.end())
                    reject(clause.loc, "selection retains a branch-local resource");
            outgoing = owners;
        } else if (outgoing != owners)
            reject(clause.loc, "selection has different outstanding resource cleanups");
        arms.push_back({b.GetInsertBlock(), std::move(result), std::move(local)});
        b.CreateBr(join);

        owners = incoming;
        b.SetInsertPoint(failure);
        if (llvm::pred_empty(failure)) {
            b.CreateUnreachable();
            break;
        }
    }
    if (!b.GetInsertBlock()->getTerminator())
        stop(b.getInt32(NoMatch));
    owners = std::move(outgoing);
    b.SetInsertPoint(join);

    using Alternatives = std::vector<const Value*>;
    auto scalar = [&](const Alternatives& values) -> Value {
        const auto& first = *values.front();
        // A command carries just its status. Preserve that kind through the
        // PHI so a later match tests the selected operation's actual result.
        if (first.kind != Value::Int && first.kind != Value::Float && first.kind != Value::Atom &&
            first.kind != Value::Bool && !std::ranges::all_of(values, [](const Value* value) {
                return value->kind == Value::Command;
            }))
            reject(loc, "selection requires scalar values or a single native record layout");
        auto* format = first.data->getType();
        bool sign{};
        for (auto* value : values) {
            if (value->kind != first.kind ||
                (first.kind != Value::Int && value->data->getType() != format))
                reject(loc, "incompatible scalar selection");
            sign |= value->negative;
        }
        if (std::ranges::all_of(values, [&](auto* value) {
                return value->data == first.data && value->negative == first.negative;
            }))
            return first;

        // Preserve each exact integer until its checked conversion at a use.
        // An unsigned alternative needs an extra bit in a signed join.
        if (first.kind == Value::Int) {
            unsigned width{};
            for (auto* value : values)
                width = std::max(width, value->width() + (sign && !value->negative));
            if (width > 2048)
                reject(loc, "selection exceeds the prototype's SSA limit");
            format = b.getIntNTy(width);
        }
        auto* phi = b.CreatePHI(format, values.size(), "selection.value");
        for (size_t i = 0; i < values.size(); ++i) {
            auto* exit = arms[i].exit;
            auto* data = values[i]->data;
            if (data->getType() != format) {
                llvm::IRBuilderBase::InsertPointGuard saved(b);
                b.SetInsertPoint(exit->getTerminator());
                data = extend(*values[i], format->getIntegerBitWidth());
            }
            phi->addIncoming(data, exit);
        }
        return {first.kind, phi, sign};
    };
    auto merge = [&](const Alternatives& values) -> Value {
        if (values.front()->kind != Value::Aggregate)
            return scalar(values);
        Ty common;
        for (auto* value : values) {
            const auto& type = value->type;
            if (value->kind != Value::Aggregate || !type || !record(type) || !type->layout ||
                type->layout->mode != "native" || type->args.empty() ||
                type->args.size() != value->fields.size() ||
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
            Alternatives column;
            for (auto* value : values)
                column.push_back(&value->fields[field]);
            result.fields.push_back(scalar(column));
        }
        return result;
    };

    // Only the bindings exported by the checked selection are visible
    // afterwards. A conditional match has a private lexical scope.
    if (!scoped) {
        env = std::move(outer);
        if (arms.size() == 1)
            env.insert(arms.front().bindings.begin(), arms.front().bindings.end());
        for (const auto& joined : node->merges) {
            Alternatives inputsForBinding;
            for (size_t i = 0; i < arms.size(); ++i) {
                auto input = joined.inputs.find(i);
                auto id = input == joined.inputs.end() ? joined.binding : input->second;
                auto found = arms[i].bindings.find(id);
                if (found == arms[i].bindings.end())
                    reject(loc, "missing binding on a selection path");
                inputsForBinding.push_back(&found->second);
            }
            env.insert_or_assign(joined.binding, merge(inputsForBinding));
        }
    }
    Alternatives results;
    for (const auto& arm : arms)
        results.push_back(&arm.result);
    return merge(results);
}
} // namespace ebi::aot
