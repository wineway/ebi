#include "ebi/contracts.hpp"
#include "emitter.hpp"
#include "record_reuse_ir.hpp"
#include "resource_specialization.hpp"
#include "runtime_visit.hpp"

#include <algorithm>

namespace ebi::aot {

bool supportsPublishedOwners(const RuntimeFunction& fn) {
    const auto& plans = fn.contract->boundCleanups;
    if (plans.empty())
        return true;
    std::set<unsigned> supported;
    visitTerms(fn.clauses, [&](const RuntimeNode& node) {
        auto found = plans.find(node->valueId);
        if (found == plans.end() || (node->op != Op::Case && node->op != Op::If))
            return;
        for (auto& plan : found->second)
            if (plan.binding.empty() || plan.immediate ||
                !std::ranges::contains(node->merges, plan.binding, &BindingMerge::name))
                return;
        supported.insert(found->first);
    });
    return supported.size() == plans.size();
}

Normal Emitter::selection(const RuntimeNode& node, Env& env) {
    if (inGuard || node->clauses.empty())
        reject(node->loc, "invalid selection in a guard or empty selection");
    auto outer = env;
    auto before = acquisitions.size();
    Values inputs;
    std::optional<BindVariant> bind;
    if (node->op == Op::Case) {
        auto subject = expression(node->args.at(0), outer);
        if (!subject)
            return {};
        if (subject->kind == Value::Bool) {
            if (recordTrace)
                recordTrace->noteChoice(current->source, *node, *current->function, *subject->data);
            // Carry the actual discriminator through the join. Recovering it
            // later by evaluating the source condition could repeat effects.
            if (current->update && current->update->chain &&
                current->update->chain->choice == node.get())
                recordChoice = subject->data;
        }
        inputs.push_back(std::move(*subject));
        bind = recognizeBind(node, outer);
    }
    auto result =
        bind ? lowerBind(*bind, inputs, outer, false)
             : selectClauses(node->clauses, inputs, outer, node->merges, node->type, node->loc,
                             node->op == Op::If ? IfClause : CaseClause, before, node->valueId);
    if (node->text != "maybe")
        env = std::move(outer);
    return result;
}

Normal Emitter::selection(const RuntimeFunction& fn, const Values& inputs, const Ty& outputType) {
    Env fresh;
    return selectClauses(fn.clauses, inputs, fresh, {}, outputType, fn.loc);
}

// Project the merged handle back through each incoming edge. A holder can
// be consumed on one edge, retained on another, and be known by an extra
// name (the result phi) on a third. Keep these disjoint until the next use.
// This emits no comparisons of runtime handles or resource-table traffic.
void Emitter::joinOwners(const std::vector<Owner>& incoming,
                         const std::vector<std::vector<Owner>>& paths,
                         const std::vector<Block*>& exits, const Value& result, const Loc& loc) {
    if (paths.size() == 1)
        return;
    struct Group {
        size_t order;
        Owner owner;
        std::vector<V*> active;
    };
    std::vector<Group> groups;
    auto* join = b.GetInsertBlock();
    for (size_t i = 0; i < paths.size(); ++i) {
        for (const auto& held : paths[i]) {
            Owner out = held;
            out.acquired = nullptr;
            size_t order = incoming.size() + held.origin;
            if (!held.origin) {
                auto it = std::ranges::find(incoming, held);
                if (it == incoming.end() || std::ranges::any_of(paths, [&](const auto& path) {
                        return !std::ranges::contains(path, held);
                    }))
                    reject(loc, "selection has different non-handle resource cleanups");
                order = it - incoming.begin();
            } else {
                out.identity = nullptr;
                out.slot = nullptr;
                out.aliases.clear();
                auto add = [&](V* v) {
                    if (!out.identity)
                        out.identity = v;
                    else if (!out.names(v))
                        out.aliases.push_back(v);
                };
                // Retain only names that dominate this join. A PHI made
                // inside a nested branch must never leak into another arm.
                for (size_t j = 0; j < incoming.size(); ++j) {
                    const auto& earlier = incoming[j];
                    if (held.origin != earlier.origin || !held.names(earlier.identity))
                        continue;
                    order = std::min(order, j);
                    add(earlier.identity);
                    for (auto* alias : earlier.aliases)
                        if (held.names(alias))
                            add(alias);
                }
                auto collect = [&](this auto&& self, const Value& field) -> void {
                    if (field.kind == held.kind) {
                        auto* phi = llvm::dyn_cast<llvm::PHINode>(field.data);
                        auto* operand = phi && phi->getParent() == join
                                            ? phi->getIncomingValueForBlock(exits[i])
                                            : field.data;
                        if (held.names(operand))
                            add(field.data);
                    }
                    for (const auto& child : field.fields)
                        self(child);
                };
                collect(result);
                if (!out.identity)
                    reject(loc, "selection lost the originating handle");
            }
            auto group = std::ranges::find(groups, out, &Group::owner);
            if (group == groups.end()) {
                groups.push_back({order, std::move(out), std::vector<V*>(paths.size())});
                group = std::prev(groups.end());
            }
            auto& flag = group->active[i];
            if (!flag) {
                flag = held.acquired;
            } else {
                llvm::IRBuilderBase::InsertPointGuard saved(b);
                b.SetInsertPoint(exits[i]->getTerminator());
                flag = b.CreateOr(flag, held.acquired);
            }
        }
    }
    std::ranges::stable_sort(groups, {}, &Group::order);
    owners.clear();
    for (auto& [_, held, flags] : groups) {
        auto* first = flags.front();
        if (std::ranges::all_of(flags, [&](V* value) { return value == first; }))
            held.acquired = first;
        else {
            auto* phi = b.CreatePHI(b.getInt1Ty(), flags.size(), "selection.owned");
            for (size_t i = 0; i < flags.size(); ++i)
                phi->addIncoming(flags[i] ? flags[i] : b.getFalse(), exits[i]);
            held.acquired = phi;
        }
        owners.push_back(std::move(held));
    }
}

// The scrutinee and all arguments have already been evaluated. Ordinary
// case, conditional match and specialized callbacks share this continuation.
Normal Emitter::selectClauses(const RuntimeClauses& choices, const Values& inputs, Env& env,
                              const std::vector<BindingMerge>& merges, const Ty& type,
                              const Loc& loc, Status miss, std::optional<size_t> before,
                              unsigned control) {
    if (choices.empty())
        reject(loc, "empty function selection");
    std::vector<Block*> exits;
    Values results;
    std::vector<std::pair<size_t, Env>> bindings;
    auto* join = block("selection.join");
    auto incoming = owners;
    std::vector<std::vector<Owner>> paths;
    auto firstLocal = before.value_or(acquisitions.size());
    auto binding = [&](const BindingMerge& joined, size_t arm, const Env& local) -> const Value& {
        auto input = joined.inputs.find(arm);
        auto id = input == joined.inputs.end() ? joined.binding : input->second;
        auto found = local.names.find(id);
        if (found == local.names.end())
            reject(loc, "missing binding on a selection path");
        return found->second;
    };
    std::vector<const BindingMerge*> published;
    if (control && activeContract()) {
        const auto& plans = activeContract()->boundCleanups;
        if (auto it = plans.find(control); it != plans.end())
            for (const auto& joined : merges)
                if (std::ranges::contains(it->second, joined.name, &Cleanup::binding))
                    published.push_back(&joined);
    }
    dispatchClauses(choices, inputs, env, miss, [&](size_t arm, Env& local) {
        const auto& clause = choices[arm];
        auto result = blockValue(clause.body, local);
        if (!result)
            return;

        // New owners belong to this arm until it hands them to its result.
        // The checked matcher has already excluded owners of other tags.
        // A producer's success flag still guards its destructor on failure.
        if (published.empty())
            releaseLocals(firstLocal, *result);
        else {
            // A binding can leave the arm independently of its final
            // expression. Preserve only the names with scope obligations.
            Value outgoing{Value::Aggregate};
            outgoing.fields.push_back(*result);
            for (auto* joined : published)
                outgoing.fields.push_back(binding(*joined, arm, local));
            releaseLocals(firstLocal, outgoing);
        }
        paths.push_back(owners);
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
    if (join->getNextNode())
        join->moveAfter(&join->getParent()->back());
    b.SetInsertPoint(join);
    owners = paths.front();

    if (results.size() == 1)
        env.names.insert(bindings.front().second.names.begin(),
                         bindings.front().second.names.end());
    for (const auto& joined : merges) {
        Values column;
        for (const auto& [arm, local] : bindings)
            column.push_back(binding(joined, arm, local));
        env.names.insert_or_assign(joined.binding, mergeValues(column, exits, {}, loc, true));
    }
    auto result = mergeValues(results, exits, type, loc, true);
    if (merges.empty())
        joinOwners(incoming, paths, exits, result, loc);
    else {
        // Even an old holder can acquire a new name via a merged binding.
        Value outgoing{Value::Aggregate};
        outgoing.fields.push_back(result);
        for (const auto& joined : merges)
            outgoing.fields.push_back(env.names.at(joined.binding));
        joinOwners(incoming, paths, exits, outgoing, loc);
    }
    // A specialized operation with a single normal exit needs no result
    // block. Run conversion and cleanup checks first, while every edge
    // still has a terminator for inserting any required conversions.
    if (specialized() && exits.size() == 1 && join->empty()) {
        exits.front()->getTerminator()->eraseFromParent();
        b.SetInsertPoint(exits.front());
        join->eraseFromParent();
    }
    return result;
}
} // namespace ebi::aot
