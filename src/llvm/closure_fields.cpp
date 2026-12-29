#include "ebi/callbacks.hpp"
#include "ebi/contracts.hpp"
#include "emitter.hpp"

#include <llvm/IR/Dominators.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

#include <algorithm>
#include <variant>

namespace ebi::aot {

bool Value::resourceCallback() const {
    return (closure && closure->resources) ||
           (callbackChoice() && std::ranges::any_of(fields, &Value::resourceCallback));
}

bool Value::consumingCallback() const {
    return (closure && closure->consuming) ||
           (callbackChoice() && std::ranges::any_of(fields, &Value::consumingCallback));
}

// Keep the environment in SSA. The ordinary value traversal (handoffs,
// branch cleanup and joins) sees only its owned fields. Rebuild those
// projections after a join so they refer to exactly the capture PHIs.
void Emitter::closureFields(Value& value) {
    value.fields.clear();
    auto& closure = *value.closure;
    for (auto& [binding, fields] : closure.owned) {
        auto* slot = &closure.captures.at(binding);
        for (auto i : fields)
            slot = &slot->fields.at(i);
        if (slot->kind != Value::Cell && slot->kind != Value::Buffer)
            reject(closure.source->loc, "expected an owned handle in a static environment");
        value.fields.push_back(*slot);
    }
}

void Emitter::captureFields(LocalClosure& closure) {
    const auto& node = closure.source;
    auto& loc = node->loc;
    auto* contract = closure.contract;
    if (!contract)
        reject(loc, "missing closure contract");
    std::set<V*> recorded;
    auto keep = [&](unsigned binding, std::vector<size_t> fields, const Value& slot) {
        if (slot.kind != Value::Cell && slot.kind != Value::Buffer)
            reject(loc, "a captured owner requires a checked handle");
        if (recorded.insert(slot.data).second)
            closure.owned.emplace_back(binding, std::move(fields));
    };
    auto nested = [&](this auto&& self, unsigned binding, const std::vector<size_t>& fields,
                      const Value& slot) -> void {
        for (size_t i = 0; i < slot.fields.size(); ++i) {
            auto path = fields;
            path.push_back(i);
            if (slot.callbackChoice())
                self(binding, path, slot.fields[i]);
            else
                keep(binding, std::move(path), slot.fields[i]);
        }
    };
    auto plan = contract->captures.find(node->valueId);
    if (plan != contract->captures.end()) {
        closure.resources = true;
        for (auto& entry : plan->second) {
            closure.consuming |= entry.invocation == Permission::Own;
            if (entry.storage != Permission::Own)
                continue;
            auto found = closure.captures.find(entry.binding);
            if (found == closure.captures.end())
                reject(loc, "missing checked capture");
            auto* slot = &found->second;
            std::vector<size_t> path;
            auto descend = [&](size_t index) {
                if (index >= slot->fields.size())
                    reject(loc, "invalid native capture projection");
                path.push_back(index);
                slot = &slot->fields[index];
            };
            for (const auto& part : entry.path) {
                if (slot->kind == Value::Variant) {
                    auto shape = variantShape(slot->type);
                    if (!shape || part.tags.size() != 1)
                        reject(loc, "unknown variant capture");
                    auto arm = std::ranges::find(shape->alternatives, *part.tags.begin(),
                                                 &VariantAlternative::tag);
                    if (arm == shape->alternatives.end())
                        reject(loc, "invalid captured tag");
                    descend(arm - shape->alternatives.begin());
                }
                if (slot->kind == Value::Result && part.tagged("ok") && part.field == 1)
                    descend(0);
                else if (slot->kind == Value::Aggregate && part.arity == slot->fields.size())
                    descend(part.field);
                else
                    reject(loc, "unknown captured field representation");
            }
            if (slot->kind == Value::Callback)
                nested(entry.binding, path, *slot);
            else
                keep(entry.binding, std::move(path), *slot);
        }
    }
    // A checked higher-order wrapper can capture the caller's closure
    // without mentioning its storage in the wrapper's declared types.
    for (auto& [binding, slot] : closure.captures) {
        if (!slot.resourceCallback())
            continue;
        closure.resources = true;
        if (slot.consumingCallback() ||
            (contract->callbacks && contract->callbacks->escapingLambdas.contains(node->valueId))) {
            closure.consuming |= slot.consumingCallback();
            nested(binding, {}, slot);
        }
    }
}

// Different local targets can meet without a function-pointer ABI. Keep
// one column per checked target, using inert captures on all other edges.
// In particular, either arm of a delayed fail/1 can return a different job.
Value Emitter::joinClosures(const Values& values, JoinEdges exits, const Loc& loc) {
    using Target = std::variant<const RuntimeExpr*, KeyedFunction>;
    std::map<Target, unsigned> indices;
    std::vector<Values> columns;
    std::vector<V*> tags;
    Ty type;
    for (size_t i = 0; i < values.size(); ++i) {
        auto add = [&](const Value& value) {
            Target target;
            if (value.closure)
                target = value.closure->source.get();
            else if (value.callback && !value.callback->external) {
                KeyedFunction key{value.callback->module, value.callback->key};
                if (waiters.contains(key))
                    reject(loc, "cannot preserve a selected callback across suspension");
                target = std::move(key);
            } else
                reject(loc, "requires a checked callback target");
            if (!type)
                type = value.type;
            auto [it, added] = indices.try_emplace(std::move(target), columns.size());
            if (added)
                columns.emplace_back(values.size(), Value{Value::Callback});
            columns[it->second][i] = value;
            return b.getInt32(it->second);
        };
        const auto& item = values[i];
        V* tag = b.getInt32(0);
        if (item.callbackChoice()) {
            // Flatten a prior choice while keeping the order in which
            // its alternatives were discovered on that predecessor.
            llvm::IRBuilderBase::InsertPointGuard saved(b);
            if (!exits.blocks.empty())
                b.SetInsertPoint(exits.blocks[i]->getTerminator());
            for (unsigned j = 0; j < item.fields.size(); ++j) {
                auto* to = add(item.fields[j]);
                auto* index = llvm::ConstantInt::get(item.data->getType(), j);
                tag = j ? b.CreateSelect(b.CreateICmpEQ(item.data, index), to, tag) : to;
            }
        } else if (item.callback || item.closure)
            tag = add(item);
        tags.push_back(tag);
    }
    // The common two-target choice needs only the same flag as a
    // handwritten boolean split, including when work delays the call.
    bool binary = columns.size() == 2 && std::ranges::all_of(tags, [](V* key) {
                      return llvm::isa<llvm::ConstantInt>(key);
                  });
    auto* choice = exits.merge(b, binary ? b.getInt1Ty() : b.getInt32Ty(), "closure.target",
                               [&](size_t i) -> V* {
                                   if (binary)
                                       return b.getInt1(llvm::cast<llvm::ConstantInt>(tags[i])->isOne());
                                   return tags[i];
                               });
    Value result{Value::Callback, choice, false, nullptr, type};
    for (auto& column : columns)
        result.fields.push_back(mergeValues(column, exits, type, loc));
    return result;
}

Normal Emitter::applyChoice(const Value& receiver, const RuntimeNode& node, const Values& inputs,
                            bool tail, bool terminal) {
    auto* join = block("closure.join");
    // A switch on i1 can lower to a conditional branch followed by an
    // unconditional jump at -O0. Use the same branch as a boolean case.
    std::vector<Block*> arms;
    for (size_t i = 0; i < receiver.fields.size(); ++i)
        arms.push_back(block("closure.arm"));
    llvm::Instruction* dispatch;
    if (receiver.data->getType()->isIntegerTy(1)) {
        if (arms.size() != 2)
            reject(node->loc, "inconsistent binary callback selection");
        dispatch = b.CreateCondBr(receiver.data, arms[1], arms[0]);
    } else {
        auto* select = b.CreateSwitch(receiver.data, arms.front(), arms.size() - 1);
        for (unsigned i = 1; i < arms.size(); ++i)
            select->addCase(b.getInt32(i), arms[i]);
        dispatch = select;
    }
    if (normalizeMonads && owners.empty() && afterScopes.empty() && !receiver.resourceCallback())
        localChoices.push_back(dispatch);
    std::vector<Block*> exits;
    Values results;
    auto incoming = owners;
    std::vector<std::vector<Owner>> paths;
    for (unsigned i = 0; i < receiver.fields.size(); ++i) {
        // Append each arm after the preceding arm's blocks. Inserting
        // another target between a checked call and its failure edge
        // forces an extra jump when block placement is disabled.
        if (i && arms[i] != &current->function->back())
            arms[i]->moveAfter(&current->function->back());
        b.SetInsertPoint(arms[i]);
        owners = incoming;
        auto& selected = receiver.fields[i];
        Normal value;
        if (selected.closure) {
            value = applyClosure(selected, node, inputs, tail, terminal);
        } else {
            // Reuse the checked direct call path. Its operands have
            // already run before dispatch, even on an exceptional edge.
            // A tail arm must be allowed to branch back or forward the
            // caller slot without passing through a returning adapter.
            auto call = std::make_shared<RuntimeExpr>(*node);
            Env ready;
            for (size_t j = 0; j < call->args.size(); ++j) {
                auto& operand = call->args[j];
                operand = std::make_shared<RuntimeExpr>(*operand);
                ready.evaluated.emplace(operand.get(), j ? inputs.at(j - 1) : selected);
            }
            value = emitCallback(call, ready, terminal);
        }
        if (value) {
            paths.push_back(owners);
            exits.push_back(b.GetInsertBlock());
            results.push_back(std::move(*value));
            b.CreateBr(join);
        }
    }
    if (results.empty()) {
        owners = std::move(incoming);
        join->eraseFromParent();
        return {};
    }
    b.SetInsertPoint(join);
    // An invocation can consume its environment and arguments, or
    // return owners of its own. Merge the surviving cleanup obligations
    // through the same handle PHIs as an ordinary case.
    owners = paths.front();
    auto result = mergeValues(results, exits, node->type, node->loc, true);
    joinOwners(incoming, paths, exits, result, node->loc);
    return result;
}

namespace {
// A producer may choose a callback, or a callback may produce a status.
// Wait for the complete function so we see delayed/repeated uses as well.
void routeLocalChoice(llvm::Instruction* dispatch) {
    auto* at = dispatch->getParent();
    auto* select = llvm::dyn_cast<llvm::SwitchInst>(dispatch);
    auto* condition =
        select ? select->getCondition() : llvm::cast<llvm::BranchInst>(dispatch)->getCondition();
    auto* tag = llvm::dyn_cast<llvm::PHINode>(condition);
    if (!tag || !tag->hasOneUse() || tag->getParent()->hasAddressTaken() ||
        tag->getNumIncomingValues() != dispatch->getNumSuccessors())
        return;

    auto* join = tag->getParent();
    bool immediate = at == join && join->getFirstNonPHIIt() == dispatch->getIterator();
    std::map<Block*, Block*> edges;
    for (unsigned i = 0; i < tag->getNumIncomingValues(); ++i) {
        auto* key = llvm::dyn_cast<llvm::ConstantInt>(tag->getIncomingValue(i));
        auto* from = tag->getIncomingBlock(i);
        auto* br = llvm::dyn_cast<llvm::BranchInst>(from->getTerminator());
        if (!key || !br || br->isConditional() || from == join)
            return;
        auto* to = select ? select->findCaseValue(key)->getCaseSuccessor()
                          : dispatch->getSuccessor(key->isZero() ? 1 : 0);
        if (to == join || to == from || !to->phis().empty() || to->getSinglePredecessor() != at ||
            !edges.emplace(to, from).second)
            return;
    }
    for (auto [to, from] : edges)
        if (edges.contains(from))
            return;

    // An intervening operation must run once and in place. If the
    // producer only chooses two constant tags on empty edges, we can
    // defer just its integer comparison until after that work.
    llvm::BranchInst* fork = nullptr;
    llvm::ICmpInst* test = nullptr;
    Block* targets[2]{};
    if (!immediate) {
        if (edges.size() != 2)
            return;
        auto* head = edges.begin()->second->getSinglePredecessor();
        if (!head || head == join || head == at)
            return;
        fork = llvm::dyn_cast<llvm::BranchInst>(head->getTerminator());
        if (!fork || !fork->isConditional())
            return;
        test = llvm::dyn_cast<llvm::ICmpInst>(fork->getCondition());
        if (!test || test->getParent() != head || !test->hasOneUse())
            return;
        for (auto [to, from] : edges) {
            if (from->getSinglePredecessor() != head || from->size() != 1 ||
                from->hasAddressTaken() || to == head || from == at)
                return;
            targets[fork->getSuccessor(0) == from ? 0 : 1] = to;
        }
        if (!targets[0] || !targets[1])
            return;
    }
    // A capture or success payload can be projected onto its own arm
    // only if that edge dominates every use, including later PHI inputs.
    std::optional<llvm::DominatorTree> dom;
    std::vector<std::pair<llvm::PHINode*, V*>> replacements;
    for (auto& field : join->phis()) {
        if (&field == tag || field.use_empty())
            continue;
        if (!dom)
            dom.emplace(*dispatch->getFunction());
        auto arm = std::ranges::find_if(edges, [&](auto& edge) {
            return std::ranges::all_of(field.uses(), [&](const llvm::Use& use) {
                return dom->dominates(llvm::BasicBlockEdge(at, edge.first), use);
            });
        });
        if (arm == edges.end())
            return;
        auto* incoming = field.getIncomingValueForBlock(arm->second);
        if (auto* inst = llvm::dyn_cast<llvm::Instruction>(incoming);
            inst && inst->getParent() == join)
            return;
        replacements.emplace_back(&field, incoming);
    }
    for (auto [field, incoming] : replacements)
        field->replaceAllUsesWith(incoming);
    if (!immediate) {
        test->moveBefore(dispatch->getIterator());
        llvm::BranchInst::Create(targets[0], targets[1], test, dispatch->getIterator());
        dispatch->eraseFromParent();
        llvm::BranchInst::Create(join, fork->getIterator());
        fork->eraseFromParent();
        while (!join->phis().empty())
            join->front().eraseFromParent();
        for (auto [to, from] : edges)
            from->eraseFromParent();
        // Keep a simple return next to the test so neither edge needs
        // to jump over a potentially long continuation at O0.
        for (auto* target : targets)
            if (target->size() == 1 && llvm::isa<llvm::ReturnInst>(target->front())) {
                target->moveAfter(at);
                break;
            }
        llvm::MergeBlockIntoPredecessor(join);
        return;
    }
    for (auto [to, from] : edges)
        from->getTerminator()->setSuccessor(0, to);
    join->eraseFromParent();
    for (auto [to, from] : edges) {
        if (!llvm::MergeBlockIntoPredecessor(to))
            continue;
        // Keep both edges of an immediately checked operation adjacent
        // to their producer, just as branch() emitted them. This avoids
        // an extra jump to propagate an error with optimization disabled.
        auto* br = llvm::dyn_cast<llvm::BranchInst>(from->getTerminator());
        if (!br || !br->isConditional())
            continue;
        auto* yes = br->getSuccessor(0);
        auto* no = br->getSuccessor(1);
        if (no != from && yes != from && no->getNextNode() == yes &&
            no->getSinglePredecessor() == from && yes->getSinglePredecessor() == from) {
            no->moveAfter(from);
            yes->moveAfter(no);
        }
    }
}
} // namespace

void Emitter::finishLocalChoices() {
    for (auto* dispatch : localChoices)
        routeLocalChoice(dispatch);
}

} // namespace ebi::aot
