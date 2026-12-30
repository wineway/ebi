#include "emitter.hpp"
#include "if_conversion.hpp"
#include "runtime_visit.hpp"

namespace ebi::aot {
void Emitter::decision(llvm::Instruction& test, const Value& subject) {
    if (subject.kind != Value::Bool)
        return;
    const auto* use = subject.decisionUse;
    if (use && use->unpredictable) {
        conditionalInputs->mark(test);
        return;
    }
    // A private ABI Boolean is unpacked from one byte. Defer the PHI
    // check until every possible recursive backedge has been lowered.
    auto* unpack = llvm::dyn_cast<llvm::TruncInst>(subject.data);
    if (!unpack || !unpack->getSrcTy()->isIntegerTy(8))
        return;
    auto* value = unpack->getOperand(0);
    auto* phi = llvm::dyn_cast<llvm::PHINode>(value);
    if (phi && !phi->getNumIncomingValues())
        return;
    auto* arg = llvm::dyn_cast<llvm::Argument>(phi ? phi->getIncomingValue(0) : value);
    auto found = booleanInputs.find(arg);
    if (found == booleanInputs.end() || arg->getParent() != current->function)
        return;
    // A literal in a function head tests the input directly. For an
    // expression, require the original parameter binding as well as SSA
    // identity. Rebinding it or testing an aliased value is a separate use.
    if (use) {
        auto bound = [&](const RuntimeClause& row) {
            if (found->second >= row.patterns.size())
                return false;
            const auto& pat = row.patterns[found->second];
            return pat->op == Op::Var && pat->binding == use->binding;
        };
        if (use->op != Op::Var || !use->binding ||
            std::ranges::none_of(current->source.clauses, bound))
            return;
    }
    pendingDecisions.push_back({&test, value, &current->source, found->second});
}

void Emitter::noteMarkedCall(const RuntimeNode& node, llvm::CallInst& call) {
    if (!node->target || node->op != Op::Call || node->target->module != owner.name ||
        node->target->external || node->target->checked)
        return;
    for (unsigned i = 0; i < node->args.size(); ++i) {
        auto it = markedOperands.find(node->args[i].get());
        if (it != markedOperands.end())
            markedCalls.push_back({&call, it->second, node.get(), i});
    }
}

void Emitter::finishDecisions() {
    if (pendingDecisions.empty() || markedCalls.empty())
        return;
    // Require unanimity on the source parameter, including callers not
    // emitted into a given private implementation and any escaping references.
    std::set<std::pair<Key, unsigned>> candidates;
    for (const auto& item : pendingDecisions)
        candidates.emplace(item.source->key, item.index);
    for (const auto& fn : owner.functions)
        visitTerms(fn.clauses, [&](const RuntimeNode& node) {
            if (!node->target || node->target->module != owner.name)
                return;
            auto& key = node->target->key;
            for (auto it = candidates.lower_bound({key, 0});
                 it != candidates.end() && it->first == key;) {
                unsigned i = it->second;
                if (node->op != Op::Call || i >= node->args.size() || !node->args[i]->unpredictable)
                    it = candidates.erase(it);
                else
                    ++it;
            }
        });

    // Check the actual mapping as well. A slot implementation may have
    // removed a logical input, and one source input can occupy several
    // physical parameters. Match the exact previously prepared operand.
    for (const auto& item : pendingDecisions) {
        if (!candidates.contains({item.source->key, item.index}))
            continue;
        llvm::Value* value = item.argument;
        if (auto* phi = llvm::dyn_cast_or_null<llvm::PHINode>(value)) {
            if (phi->getNumIncomingValues() != 1)
                continue;
            value = phi->getIncomingValue(0);
        }
        auto* arg = llvm::dyn_cast_or_null<llvm::Argument>(value);
        auto* test = llvm::dyn_cast_or_null<llvm::Instruction>(item.test);
        if (!test || !arg || arg->getParent() != test->getFunction() ||
            !booleanInputs.contains(arg) || booleanInputs.at(arg) != item.index)
            continue;
        auto* fn = arg->getParent();
        if (!fn->hasLocalLinkage() || fn->hasAddressTaken() || fn->use_empty())
            continue;
        auto marked = [&](llvm::User* use) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(use);
            if (!call || call->getCalledFunction() != fn || call->arg_size() != fn->arg_size())
                return false;
            return std::ranges::any_of(markedCalls, [&](const Actual& actual) {
                return actual.call == call && actual.index == item.index &&
                       actual.source->target->key == item.source->key &&
                       actual.value == call->getArgOperand(arg->getArgNo());
            });
        };
        if (llvm::all_of(fn->users(), marked))
            conditionalInputs->mark(*test);
    }
}
} // namespace ebi::aot
