#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi {
// Resolved container types are ebi:array(N, T), ebi:slice(T) and ebi:slice(N, T).
bool arrayContainer(const Ty& type);
bool writableSlice(const Ty& type);
bool needsArrays(const Ty& type);
bool containsSlice(const Ty& type);
bool arraySubtype(const Ty& source, const Ty& target);
std::string arrayFormat(const Ty& element, const Loc& loc);
// A retained scalar parameter with the same index as an array input.
// Its upper endpoint reserves space, while its runtime value limits traversal.
struct SequenceBound {
    size_t parameter;
    mpz_class capacity;
};
std::optional<SequenceBound> sequenceBound(const Ty& length, const Types& inputs,
                                           unsigned wordBits);
void checkSlices(const Program& program);
} // namespace ebi
