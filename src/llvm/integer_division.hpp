#pragma once

#include <llvm/IR/IRBuilder.h>

namespace ebi::aot {
struct Value;

// The caller checks the divisor and provides enough result bits for the sign.
llvm::Value* wideDivision(llvm::IRBuilder<>& b, const Value& lhs, const Value& rhs, bool quotient,
                          unsigned resultWidth, unsigned directBits);

// Keep compiler-rt division helpers out of the closed set of linked symbols.
void expandLtoDivisions(llvm::Module& module);
} // namespace ebi::aot
