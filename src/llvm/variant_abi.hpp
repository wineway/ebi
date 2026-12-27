#pragma once

#include "ebi/variants.hpp"

namespace llvm {
class Type;
}

namespace ebi::aot {
// A private parameter and the corresponding caller-owned result slot share
// this representation. Each logical field maps to one physical scalar slot.
// Alternative indices refer to the checked shape, independent of tag spelling.
struct VariantLayout {
    Ty type;
    VariantShape shape;
    llvm::Type* storage{};
    std::vector<std::vector<unsigned>> slots;
    std::optional<unsigned> discriminant;
    std::optional<unsigned> zeroArm;
};
} // namespace ebi::aot
