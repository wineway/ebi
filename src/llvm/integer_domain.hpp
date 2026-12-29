#pragma once

#include "ebi/types.hpp"

namespace ebi::aot {
// The normalized intervals are the exact subset of the carrier accepted
// at a native boundary. The carrier alone cannot express interior gaps.
struct IntegerStorage {
    unsigned width;
    bool isSigned;
    Ty members;
};

IntegerStorage integerStorage(const Ty& type, const Loc& loc);
bool sameNativeType(const Ty& left, const Ty& right);
} // namespace ebi::aot
