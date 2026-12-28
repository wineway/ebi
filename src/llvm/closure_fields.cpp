#include "ebi/callbacks.hpp"
#include "ebi/contracts.hpp"
#include "emitter.hpp"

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
                    if (!shape || !part.tag)
                        reject(loc, "unknown variant capture");
                    auto arm =
                        std::ranges::find(shape->alternatives, *part.tag, &VariantAlternative::tag);
                    if (arm == shape->alternatives.end())
                        reject(loc, "invalid captured tag");
                    descend(arm - shape->alternatives.begin());
                }
                if (slot->kind == Value::Result && part.tag == "ok" && part.field == 1)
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
Value Emitter::joinClosures(const Values& values, const std::vector<Block*>& exits,
                            const Loc& loc) {
    using Target = std::variant<const RuntimeExpr*, KeyedFunction>;
    std::map<Target, unsigned> indices;
    std::vector<Values> columns;
    auto* choice = b.CreatePHI(b.getInt32Ty(), values.size(), "closure.target");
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
            b.SetInsertPoint(exits[i]->getTerminator());
            for (unsigned j = 0; j < item.fields.size(); ++j) {
                auto* to = add(item.fields[j]);
                tag = j ? b.CreateSelect(b.CreateICmpEQ(item.data, b.getInt32(j)), to, tag) : to;
            }
        } else if (item.callback || item.closure)
            tag = add(item);
        choice->addIncoming(tag, exits[i]);
    }
    Value result{Value::Callback, choice, false, nullptr, type};
    for (auto& column : columns)
        result.fields.push_back(mergeValues(column, exits, type, loc));
    return result;
}

Normal Emitter::applyChoice(const Value& receiver, const RuntimeNode& node, const Values& inputs,
                            bool tail, bool terminal) {
    auto* join = block("closure.join");
    auto* first = block("closure.arm");
    auto* select = b.CreateSwitch(receiver.data, first, receiver.fields.size() - 1);
    std::vector<Block*> exits;
    Values results;
    auto incoming = owners;
    std::vector<std::vector<Owner>> paths;
    for (unsigned i = 0; i < receiver.fields.size(); ++i) {
        auto* arm = i ? block("closure.arm") : first;
        if (i)
            select->addCase(b.getInt32(i), arm);
        b.SetInsertPoint(arm);
        owners = incoming;
        auto& selected = receiver.fields[i];
        Normal value;
        if (selected.closure) {
            value = applyClosure(selected, node, inputs, tail, terminal);
        } else {
            // Reuse the checked direct call path. Its operands have
            // already run before the switch, even on an exceptional edge.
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

} // namespace ebi::aot
