#pragma once

#include "ebi/core.hpp"

namespace ebi {
// A guard runs before any handoff in the body. Pure boolean tests and
// comparisons can select another clause without unwinding. Their operands
// (including arithmetic and partial builtins) still need their own checks.
inline bool guardMayThrow(const Clause& clause) {
    for (const auto& sequence : clause.guards)
        for (const auto& test : sequence) {
            bool partial = false;
            walk(test, [&](const Node& node) {
                if (node->op == Op::Call || node->op == Op::Binary)
                    partial = true;
                if (node->op == Op::BinaryOp && (!node->type || node->type->kind == K::Bottom ||
                                                 !subtype(base(node->type), boolean())))
                    partial = true;
            });
            if (partial)
                return true;
        }
    return false;
}
} // namespace ebi
