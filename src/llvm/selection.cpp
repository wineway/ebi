#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {

Normal Emitter::selection(const RuntimeNode& node, Env& env) {
    if (inGuard || node->clauses.empty())
        reject(node->loc, "invalid selection in a guard or empty selection");
    auto outer = env;
    Values inputs;
    std::optional<BindVariant> bind;
    if (node->op == Op::Case) {
        auto subject = expression(node->args.at(0), outer);
        if (!subject)
            return {};
        inputs.push_back(std::move(*subject));
        bind = recognizeBind(node, outer);
    }
    auto result = bind ? lowerBind(*bind, inputs, outer, false)
                       : selectClauses(node->clauses, inputs, outer, node->merges, node->type,
                                       node->loc, node->op == Op::If ? IfClause : CaseClause);
    if (node->text != "maybe")
        env = std::move(outer);
    return result;
}

Normal Emitter::selection(const RuntimeFunction& fn, const Values& inputs, const Ty& outputType) {
    Env fresh;
    return selectClauses(fn.clauses, inputs, fresh, {}, outputType, fn.loc);
}

// The scrutinee and all arguments have already been evaluated. Ordinary
// case, conditional match and specialized callbacks share this continuation.
Normal Emitter::selectClauses(const RuntimeClauses& choices, const Values& inputs, Env& env,
                              const std::vector<BindingMerge>& merges, const Ty& type,
                              const Loc& loc, Status miss) {
    if (choices.empty())
        reject(loc, "empty function selection");
    std::vector<Block*> exits;
    Values results;
    std::vector<std::pair<size_t, Env>> bindings;
    auto* join = block("selection.join");
    auto incoming = owners;
    std::vector<Owner> outgoing;
    dispatchClauses(choices, inputs, env, miss, [&](size_t arm, Env& local) {
        const auto& clause = choices[arm];
        auto result = blockValue(clause.body, local);
        if (!result)
            return;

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
        results.push_back(std::move(*result));
        bindings.emplace_back(arm, std::move(local));
        b.CreateBr(join);
    });
    if (results.empty()) {
        join->eraseFromParent();
        owners = std::move(incoming);
        return {};
    }
    b.SetInsertPoint(join);
    owners = std::move(outgoing);

    if (results.size() == 1)
        env.names.insert(bindings.front().second.names.begin(),
                         bindings.front().second.names.end());
    for (const auto& joined : merges) {
        Values column;
        for (const auto& [arm, local] : bindings) {
            auto input = joined.inputs.find(arm);
            auto id = input == joined.inputs.end() ? joined.binding : input->second;
            auto found = local.names.find(id);
            if (found == local.names.end())
                reject(loc, "missing binding on a selection path");
            column.push_back(found->second);
        }
        env.names.insert_or_assign(joined.binding, mergeValues(column, exits, {}, loc, true));
    }
    return mergeValues(results, exits, type, loc, true);
}
} // namespace ebi::aot
