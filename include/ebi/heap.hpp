#pragma once

#include "ebi/runtime_ir.hpp"

namespace ebi {
void checkHeapCall(const Node& call);
bool heapCell(const Ty& type);
std::string heapIdentity(const Ty& payload);
std::string heapWidths(const Ty& payload);
std::string heapInterface(const Program& program, const Module& module);
void checkHeapStorage(const Ty& payload, const Loc& loc);
Ty heapPayload(const Ty& result, const Ty& first, bool allocation);
Signature heapSignature(const Loc& loc, std::string_view operation, const Ty& payload);
} // namespace ebi
