#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi::aot {
inline bool selfPrimitive(const RuntimeExpr& node) {
    return node.op == Op::Call && !node.target && node.text == "self" && node.args.empty() &&
           (node.module.empty() || node.module == "erlang");
}

inline bool spawnPrimitive(const RuntimeExpr& node) {
    return node.op == Op::Call && !node.target && node.text == "spawn" && node.args.size() == 1 &&
           (node.module.empty() || node.module == "erlang");
}

inline bool isLiteralError(const RuntimeNode& node) {
    return node->op == Op::Call && !node->target && node->text == "error" &&
           (node->module.empty() || node->module == "erlang") && node->type &&
           node->type->kind == K::Bottom && node->args.size() == 1 &&
           node->args.front()->op == Op::Atom && !node->stack && !node->gc;
}

enum class VisitScope { All, CurrentProcess };

// Include captures' bodies, patterns and guards in target dependency checks.
template <VisitScope scope = VisitScope::All, class Visitor>
void visitTerms(const RuntimeClauses& roots, Visitor visitor) {
    RuntimeNodes pending;
    auto push = [&](const RuntimeNodes& nodes) {
        pending.insert(pending.end(), nodes.begin(), nodes.end());
    };
    auto clauses = [&](const RuntimeClauses& rows) {
        for (const auto& row : rows) {
            push(row.patterns);
            for (const auto& guard : row.guards)
                push(guard);
            push(row.body);
        }
    };
    clauses(roots);
    while (!pending.empty()) {
        auto node = pending.back();
        pending.pop_back();
        visitor(node);
        // A spawn argument is the child's entry. Its suspension points
        // cannot split the caller or redirect the caller's cleanup.
        if (scope == VisitScope::CurrentProcess && spawnPrimitive(*node))
            continue;
        push(node->args);
        clauses(node->clauses);
    }
}
} // namespace ebi::aot
