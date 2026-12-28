#include "ebi/effects.hpp"

#include "ebi/slice_loans.hpp"
#include "guard_effects.hpp"

#include <algorithm>

namespace ebi {
namespace {
// A local, unconditional entry accepts every already evaluated argument.
// A repeated name is a match and can still fail before the handoff.
bool unconditionalEntry(const Expr& call) {
    if (call.module == "ebi_heap" && !call.target)
        return call.text == "free" || call.text == "take";
    if (call.module == "ebi_mem" && !call.target)
        return call.text == "free" || call.text == "freeze";
    if (!call.module.empty() || !call.target || call.target->external ||
        call.target->clauses.size() != 1)
        return false;
    auto& row = call.target->clauses.front();
    if (!row.guards.empty())
        return false;
    std::set<unsigned> bound;
    for (auto& p : row.patterns) {
        if (p->op != Op::Var)
            return false;
        if (p->text != "_" && (!p->binding || !bound.insert(p->binding).second))
            return false;
    }
    return true;
}

// The scope plan protects a parameter until the consuming entry takes over.
// Only suppress this fallback if nothing can run or fail before that point.
// In particular, retain it for computed operands, indirect calls and matches.
bool immediateHandoff(const FunctionContract& contract, const Clauses& rows, const Node& parameter,
                      ResourceId resource) {
    if (parameter->op != Op::Var || !parameter->binding)
        return false;
    // A closure shares its enclosing function's ownership plan but has its
    // own parameter bindings and entry point.
    for (auto& row : rows) {
        if (std::ranges::find(row.patterns, parameter) == row.patterns.end() || row.body.empty())
            continue;
        auto& call = *row.body.front();
        if (guardMayThrow(row) || call.op != Op::Call || call.erased || call.moduleVariable ||
            !unconditionalEntry(call) ||
            !std::ranges::all_of(call.args, [](const Node& arg) { return arg->op == Op::Var; }))
            return false;
        for (auto& arg : call.args)
            if (arg->binding == parameter->binding &&
                std::ranges::any_of(contract.events, [&](const ResourceEvent& event) {
                    return event.action == Action::Move && event.resource == resource &&
                           event.valueId == arg->valueId;
                }))
                return true;
    }
    return false;
}
} // namespace

void addResourceEffects(const Function& owner, const Clauses& rows, const Node& anchor,
                        EffectExpr& now) {
    // The four plans are keyed by the same Core IDs as runtime lowering.
    // Acquire may name an incoming argument or a forwarded alias. Neither a
    // new allocation nor a destructor follows from that event alone.
    auto& e = *anchor;
    auto& contract = *owner.contract;
    auto cleanup = [&](const auto& plans, const char* kind) {
        auto found = plans.find(e.valueId);
        if (found == plans.end())
            return;
        for (auto& plan : found->second) {
            if (plan.exceptionOnly && immediateHandoff(contract, rows, anchor, plan.resource))
                continue;
            std::string origin = plan.immediate ? "full-expression" : kind;
            if (plan.exceptionOnly)
                origin += " exception";
            now.add("drop", e.loc, "implicit drop (" + origin + ")", plan.exceptionOnly);
            if (!plan.exceptionOnly)
                break;
        }
    };
    cleanup(contract.cleanups, "scope");
    cleanup(contract.argumentCleanups, "operand");
    cleanup(contract.boundCleanups, "binding");
    cleanup(contract.pendingCleanups, "pending result");

    if (e.stack)
        now.add("region", *e.stack, "stack");
    if (e.gc) {
        now.add("resource", *e.gc, "gc:hint/1");
        now.add("drop", *e.gc, "remove byte heap root");
    }
    if (e.op != Op::Call || e.target || e.moduleVariable)
        return;
    if (e.module == "ebi_mem" || e.module == "ebi_heap") {
        auto name = e.module + ":" + label({e.text, static_cast<int>(e.args.size())});
        if (e.arenaIntrinsic || ((e.text == "alloc" || e.text == "alloc_uninit") && e.args.size() == 2))
            now.add("region", e.loc, name);
        if (!e.arenaIntrinsic)
            now.add("resource", e.loc, name);
    } else if (e.module == "ebi_slice" && e.args.size() == 3 &&
               (e.text == "put" || e.text == "checked_sub_mut" ||
                (e.text == "checked_sub" && byteBuffer(e.args.front()->type)))) {
        now.add("resource", e.loc, "ebi_slice:" + e.text + "/3");
    }
}
} // namespace ebi
