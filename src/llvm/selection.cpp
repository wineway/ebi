#include "emitter.hpp"
#include "runtime_visit.hpp"

#include <llvm/IR/CFG.h>

#include <algorithm>

namespace ebi::aot {

Value Emitter::selection(const RuntimeNode& node, Env& env) {
    if (failedGuard || node->clauses.empty())
        reject(node->loc, "invalid selection in a guard or empty selection");
    auto outer = env;
    Values inputs;
    std::optional<BindVariant> bind;
    if (node->op == Op::Case) {
        inputs.push_back(expression(node->args.at(0), outer));
        bind = recognizeBind(node, outer);
    }
    auto result = bind ? lowerBind(*bind, inputs, outer, false).value()
                       : selectClauses(node->clauses, inputs, outer, node->merges, node->type,
                                       node->loc);
    if (node->text != "maybe")
        env = std::move(outer);
    return result;
}

Value Emitter::selection(const RuntimeFunction& fn, const Values& inputs, const Ty& outputType) {
    Env fresh;
    return selectClauses(fn.clauses, inputs, fresh, {}, outputType, fn.loc);
}

// The scrutinee and all arguments have already been evaluated. Ordinary
// case, conditional match and specialized callbacks share this continuation.
Value Emitter::selectClauses(const RuntimeClauses& choices, const Values& inputs, Env& env,
                             const std::vector<BindingMerge>& merges, const Ty& type,
                             const Loc& loc) {
    if (choices.empty())
        reject(loc, "empty function selection");
    std::vector<Block*> exits;
    Values results;
    std::vector<std::pair<size_t, Env>> bindings;
    auto* join = block("selection.join");
    auto incoming = owners;
    std::vector<Owner> outgoing;
    for (size_t arm = 0; arm < choices.size(); ++arm) {
        const auto& clause = choices[arm];
        auto* failure = block("selection.next");
        auto local = enterClause(clause, inputs, env, failure);
        // A terminal exception runs the arm's preceding effects but does
        // not contribute a payload or a binding to the normal join.
        if (!clause.body.empty() && isLiteralError(clause.body.back())) {
            for (size_t i = 0; i + 1 < clause.body.size(); ++i)
                discard(clause.body[i], expression(clause.body[i], local, false));
            literalError(clause.body.back());
            owners = incoming;
            b.SetInsertPoint(failure);
            if (llvm::pred_empty(failure)) {
                b.CreateUnreachable();
                break;
            }
            continue;
        }
        auto result = blockValue(clause.body, local);

        // Owner identities and conditional acquisition flags must dominate
        // the join. All normal arms may consume the same incoming owners.
        if (results.empty()) {
            for (const auto& held : owners)
                if (std::ranges::find(incoming, held) == incoming.end())
                    reject(clause.loc, "selection retains a branch-local resource");
            outgoing = owners;
        } else if (outgoing != owners)
            reject(clause.loc, "selection has different outstanding resource cleanups");
        exits.push_back(b.GetInsertBlock());
        results.push_back(std::move(result));
        bindings.emplace_back(arm, std::move(local));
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
    b.SetInsertPoint(join);
    // A filter predicate may raise in every clause. Its continuation has
    // no predecessors, but the enclosing loop still needs a typed SSA
    // operand. No result or ownership change can leave a raising arm.
    if (results.empty() && merges.empty() && llvm::pred_empty(join) && type && booleanType(type)) {
        owners = std::move(incoming);
        return {Value::Bool, llvm::PoisonValue::get(b.getInt1Ty())};
    }
    owners = std::move(outgoing);

    if (results.size() == 1)
        env.insert(bindings.front().second.begin(), bindings.front().second.end());
    for (const auto& joined : merges) {
        Values column;
        for (const auto& [arm, local] : bindings) {
            auto input = joined.inputs.find(arm);
            auto id = input == joined.inputs.end() ? joined.binding : input->second;
            auto found = local.find(id);
            if (found == local.end())
                reject(loc, "missing binding on a selection path");
            column.push_back(found->second);
        }
        env.insert_or_assign(joined.binding, mergeValues(column, exits, {}, loc));
    }
    return mergeValues(results, exits, type, loc);
}
} // namespace ebi::aot
