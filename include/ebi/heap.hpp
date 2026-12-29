#pragma once

#include "ebi/layout.hpp"
#include "ebi/runtime_ir.hpp"

namespace ebi {
void checkHeapCall(const Node& call);
bool heapCell(const Ty& type);
std::string heapIdentity(const Ty& payload);
std::string heapShape(const Ty& payload);
// The checked replacement theorem covers only flat unsigned fields.
bool heapProofFormat(const Ty& payload);
std::string heapProofWidths(const Ty& payload);
bool heapTemplate(const Ty& payload);
void checkHeapTemplate(const Ty& payload, const Loc& loc);
void constrainHeap(Function& function, const Ty& payload, const Loc& loc);
void constrainHeapUse(Function& caller, const Node& use, const Subst& arguments);
void checkHeapInstances(const Program& program);
std::string heapInterface(const Program& program, const Module& module);
void checkHeapStorage(const Ty& payload, const Loc& loc);
struct HeapLayout {
    Layout layout;
    std::string identity, shape;
};
HeapLayout heapLayout(const Ty& payload, const LayoutAbi& abi, const Loc& loc);
Ty heapPayload(const Ty& result, const Ty& first, bool allocation);
Signature heapSignature(const Loc& loc, std::string_view operation, const Ty& payload);
} // namespace ebi
