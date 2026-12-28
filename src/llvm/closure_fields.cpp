#include "ebi/callbacks.hpp"
#include "ebi/contracts.hpp"
#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {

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
    auto nested = [&](unsigned binding, const std::vector<size_t>& fields, const Value& slot) {
        for (size_t i = 0; i < slot.fields.size(); ++i) {
            auto path = fields;
            path.push_back(i);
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
        if (!slot.closure || !slot.closure->resources)
            continue;
        closure.resources = true;
        if (slot.closure->consuming ||
            (contract->callbacks && contract->callbacks->escapingLambdas.contains(node->valueId))) {
            closure.consuming |= slot.closure->consuming;
            nested(binding, {}, slot);
        }
    }
}

} // namespace ebi::aot
