#include "../permissions.hpp"
#include "ebi/callbacks.hpp"
#include "emitter.hpp"

#include <llvm/IR/PatternMatch.h>
#include <llvm/Transforms/Utils/Local.h>

#include <algorithm>

namespace ebi::aot {
namespace {
// A column holds an entire alternative, not an extra source tuple field.
// Use the ordinal for such a column and the checked atom for a tuple with
// a computed head. No test is needed when all paths agree on the transfer.
struct Selection {
    const Value* value;
    unsigned ordinal{};
    Ty tags;
};
using Route = std::vector<Selection>;

struct ArgumentTransfer {
    const Value* field;
    std::string path;
    std::vector<Route> transfers;
    bool borrowed{};
};

// Compare only trees of tag tests. Stop at the tested SSA operands:
// independent choices can have identical tags and opposite outcomes.
bool sameChoice(V* left, V* right) {
    if (left == right)
        return true;
    auto* a = llvm::dyn_cast<llvm::Instruction>(left);
    auto* b = llvm::dyn_cast<llvm::Instruction>(right);
    if (!a || !b || a->getOpcode() != b->getOpcode())
        return false;
    if (llvm::isa<llvm::ICmpInst>(a))
        return a->isIdenticalTo(b);
    if (a->getOpcode() != llvm::Instruction::And && a->getOpcode() != llvm::Instruction::Or)
        return false;
    return sameChoice(a->getOperand(0), b->getOperand(0)) &&
           sameChoice(a->getOperand(1), b->getOperand(1));
}

std::optional<bool> transferWhenAcquired(V* acquired, V* condition) {
    using namespace llvm::PatternMatch;
    if (!condition)
        return true;
    if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(condition))
        return constant->isOne();
    auto outcome = [&](V* test) -> std::optional<bool> {
        if (sameChoice(test, condition))
            return true;
        V* opposite;
        if (match(test, m_Not(m_Value(opposite))) && sameChoice(opposite, condition))
            return false;
        return std::nullopt;
    };
    if (auto result = outcome(acquired))
        return result;
    V* guard;
    if (match(acquired, m_And(m_Value(), m_Value(guard))))
        return outcome(guard);
    return std::nullopt;
}
} // namespace

// A checked in-process specialization has no physical call or result slot.
// Reuse each SSA field, ending the old holder only after all arguments and
// entry checks. The fresh acquisition determines the cleanup order.
void Emitter::specializeHandoff(const Value& value, const RuntimeNode& site,
                                const std::string& target, unsigned argument, size_t first,
                                const std::string& path, V* condition) {
    if (value.kind == Value::Buffer || value.kind == Value::Cell) {
        bool found = false;
        V* moved = nullptr;
        V* keep = nullptr;
        for (auto& held : owners) {
            if (held.origin <= first || !held.names(value.data))
                continue;
            if (held.kind != value.kind || !value.data->getType()->isIntegerTy(64))
                reject(site->loc, "specialization changed the handle representation");
            found = true;
            // A forwarder often presents the same choice again. Only split
            // a holder when its acquisition leaves both outcomes possible.
            auto selected = transferWhenAcquired(held.acquired, condition);
            if (selected == false)
                continue;
            noteHandoff(held, site->loc, site->valueId,
                        argument ? "specialized argument" : "specialized result", target, argument,
                        path);
            auto* transferred = held.acquired;
            if (selected) {
                held.acquired = nullptr;
            } else {
                if (!keep)
                    keep = b.CreateNot(condition);
                held.acquired = b.CreateAnd(transferred, keep);
                transferred = b.CreateAnd(transferred, condition);
            }
            // All sources of this SSA handle are disjoint. The new holder
            // has a single cleanup position regardless of the source.
            moved = moved ? b.CreateOr(moved, transferred) : transferred;
        }
        // A failure alternative can leave an inert payload column. It never
        // establishes a cleanup obligation or authorizes transfer of a loan.
        auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value.data);
        if (!found && !(value.inactiveHandle && constant && constant->isZero()))
            reject(site->loc, "specialized handoff needs the current owner");
        if (moved) {
            std::erase_if(owners, [](const Owner& held) { return !held.acquired; });
            acquire(value, moved, nullptr, site.get());
        }
    }
    for (size_t i = 0; i < value.fields.size(); ++i) {
        auto pos = i + (value.kind == Value::Result ? 2 : 1);
        specializeHandoff(value.fields[i], site, target, argument, first,
                          path + "." + std::to_string(pos), condition);
    }
}

bool Emitter::specializeArgument(const Value& input, const Ty& formal, const RuntimeNode& call,
                                 const std::string& target, size_t index,
                                 const FunctionContract* contract, ArgumentPaths& supplied) {
    const auto& site = call->args.at(index + (call->op == Op::Apply));
    const auto& loc = site->loc;
    bool resources = false;
    CallbackSlot slot{index};
    std::vector<const Value*> tuples;
    Route selection;
    std::vector<ArgumentTransfer> fields;

    // Expanding a computed tuple head can put the same value in several
    // columns. Each physical handle, including a closure's owned captures,
    // has just one handoff at this argument.
    auto record = [&](auto&& self, const Value& field, const std::string& path,
                      const Path& position, bool owned) -> void {
        if (field.kind != Value::Cell && field.kind != Value::Buffer) {
            for (size_t i = 0; i < field.fields.size(); ++i)
                self(self, field.fields[i], path + "." + std::to_string(i + 1), position, owned);
            return;
        }
        auto it = std::ranges::find_if(fields, [&](const ArgumentTransfer& item) {
            return item.field->kind == field.kind && item.field->data == field.data;
        });
        if (it == fields.end()) {
            fields.push_back({&field, path});
            it = std::prev(fields.end());
        }
        if (!owned) {
            it->borrowed = true;
            return;
        }
        // A tuple can still carry its computed head directly rather than
        // an ordinal. Keep exactly the discriminators used by this path.
        auto route = selection;
        for (size_t i = 0; i < position.size(); ++i) {
            if (position[i].tags.empty() || position[i].tags == slot.fields[i].tags)
                continue;
            const auto& tuple = *tuples[i];
            if (!tuple.tupleHeadDomain())
                reject(loc, "missing discriminator for a conditional owner");
            Types tags;
            for (const auto& name : position[i].tags)
                tags.push_back(atom(name));
            route.push_back({&tuple, 0, unionOf(std::move(tags))});
        }
        it->transfers.push_back(std::move(route));
    };

    auto takesReceiver = [&](const Value& field, const Path& position) {
        auto* caller = activeContract();
        auto* receiver = contract ? contract->callbacks.get() : nullptr;
        if (!caller || !caller->callbacks || (contract && !receiver))
            reject(loc, "missing callback receiver contract");
        auto use = caller->callbacks->use(call->valueId, {index, position}, receiver);
        if (!use)
            reject(loc, "missing callback receiver evidence");
        bool owned = use->access.contains(CallbackAccess::Transfer) || !use->retained.empty() ||
                     (use->calls && field.consumingCallback());
        receiverModes(formal, position, [&](Permission mode) { owned |= mode == Permission::Own; });
        return owned;
    };

    auto collect = [&](auto&& self, const Value& field, const std::string& path) -> void {
        if (field.kind == Value::Callback) {
            supplied.callbacks.push_back(slot.fields);
            if (!field.resourceCallback())
                return;
        } else if ((field.kind == Value::Cell || field.kind == Value::Buffer) &&
                   !field.inactiveHandle) {
            supplied.handles.push_back(slot.fields);
        }
        if (field.kind == Value::Callback || field.kind == Value::Cell ||
            field.kind == Value::Buffer) {
            resources = true;
            for (const auto& position : argumentPositions(formal, slot.fields)) {
                if (field.kind == Value::Callback) {
                    record(record, field, path, position, takesReceiver(field, position));
                    continue;
                }
                auto access = resourceAccess(formal, position);
                if (access.permission == Permission::Value || access.conditional)
                    reject(loc,
                           "missing or ambiguous resource permission for a specialized argument");
                record(record, field, path, position, access.permission == Permission::Own);
            }
            return;
        }
        for (unsigned j = 0; j < field.fields.size(); ++j) {
            if (field.kind == Value::Variant) {
                selection.push_back({&field, j});
            } else {
                tuples.push_back(&field);
                Projection step{j, static_cast<unsigned>(field.fields.size())};
                if (field.kind == Value::Result)
                    step = {1, 2, {"ok"}};
                else
                    step.tags = headTags(field.tupleHeadDomain());
                slot.fields.push_back(std::move(step));
            }
            auto pos = j + (field.kind == Value::Result ? 2 : 1);
            self(self, field.fields[j], path + "." + std::to_string(pos));
            if (field.kind == Value::Variant)
                selection.pop_back();
            else {
                slot.fields.pop_back();
                tuples.pop_back();
            }
        }
    };
    collect(collect, input, {});

    for (const auto& field : fields) {
        if (field.transfers.empty())
            continue;
        // A repeated handoff may need none of the proposed tag tests.
        // Only instructions created for this field can be discarded.
        auto* block = b.GetInsertBlock();
        auto start = b.GetInsertPoint();
        auto* before = start == block->begin() ? nullptr : &*std::prev(start);
        V* condition = nullptr;
        if (field.borrowed) {
            for (const auto& route : field.transfers) {
                V* selected = nullptr;
                for (const auto& branch : route) {
                    auto& value = *branch.value;
                    auto* test = branch.tags
                                     ? memberOf(value.fields.front(), value.tupleHeadDomain(),
                                                branch.tags, loc)
                                     : b.CreateICmpEQ(value.data, b.getInt32(branch.ordinal));
                    selected = selected ? b.CreateAnd(selected, test) : test;
                }
                if (!selected)
                    reject(loc, "ambiguous transfer of a borrowed handle");
                condition = condition ? b.CreateOr(condition, selected) : selected;
            }
        }
        specializeHandoff(*field.field, site, target, index + 1, 0, field.path, condition);
        if (condition && b.GetInsertBlock() == block && condition->use_empty()) {
            auto end = b.GetInsertPoint();
            while (end != block->begin()) {
                auto* last = &*std::prev(end);
                if (last == before || !llvm::isInstructionTriviallyDead(last))
                    break;
                end = last->eraseFromParent();
            }
        }
    }
    return resources;
}
} // namespace ebi::aot
