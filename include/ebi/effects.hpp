#pragma once

#include "ebi/core.hpp"

namespace ebi {
struct EffectParameter {
    const Function* owner;
    size_t index;
    bool onResult;
};

// A witness for a single member of a may-effect set. Propagating an effect
// through a call only needs one new link, even for a long recursive chain.
struct EffectOrigin {
    Loc loc;
    std::string operation;
    std::shared_ptr<const EffectOrigin> next;
    std::optional<EffectParameter> parameter;
    bool exceptionOnly = next && next->exceptionOnly;
};
using EffectSet = std::map<std::string, std::shared_ptr<const EffectOrigin>>;
struct EffectExpr {
    // Stable keys are primitive labels or symbolic paths like arg1.field(2).call.
    // Keep a witness for known members even if an unknown dominates the bound.
    EffectSet terms;
    void add(const std::string& term, const Loc& where, std::string operation,
             bool exceptionOnly = false);
    void unknown(const Loc& where, std::string reason);
    std::string str() const;
};

// Only apply to resolved calls. A signature in an external header never
// supplies intrinsic evidence, even if the name matches an Erlang BIF.
enum class BuiltinEffect { Pure, RuntimeData, IO, Process, Fresh, Spawn, Memory, Unknown };
BuiltinEffect builtinEffect(const Expr& e);

// A checked expression has its original value type in every callback
// context. No effect variable participates in value type unification.
struct Computation {
    Ty type;
    EffectExpr now;
};
struct InvocationEffects {
    unsigned lambda{};
    EffectExpr now, child;
    std::map<unsigned, Computation> expressions;
};
struct EffectSummary : InvocationEffects {
    // Callable values returned to a caller or supplied to one of its callbacks.
    std::map<std::string, EffectExpr> latent;
    std::vector<InvocationEffects> contexts;
    size_t iterations{};
    std::string normalized() const;
};

// Private indices only live for one checked program. The callback pass resolves
// call contexts before ownership computes implicit cleanup at the same sites.
struct EffectCall {
    std::map<size_t, const Expr*> targets; // context -> supplied callback, if any
    std::map<std::string, EffectParameter> symbols;
    std::string unknown;
    const Expr* origin{};
};
struct EffectContext {
    const Function* function;
    const Expr* lambda{};
    bool requiresPure{}, requiresTotal{};
    const Expr* supplied{};
    const Expr* called{};
    std::map<const Expr*, EffectCall> calls, spawned;
    std::map<std::string, EffectCall> returned;
    std::map<const Expr*, std::map<std::string, EffectCall>> arguments;
};
struct EffectGraph {
    std::vector<EffectContext> contexts;
    std::map<const Function*, size_t> roots;
    size_t iterations{};
};

void addResourceEffects(const Function& owner, const Clauses& rows, const Node& anchor,
                        EffectExpr& now);
void inferEffects(Program& program, const EffectGraph& graph);
std::string dumpEffects(const Function& function);
} // namespace ebi
