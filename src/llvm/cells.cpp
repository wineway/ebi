#include "../runtime/ebi_runtime.h"
#include "continuation.hpp"
#include "ebi/heap.hpp"
#include "ebi/layout.hpp"

#include <llvm/IR/Constants.h>

#include <algorithm>
#include <cstddef>

namespace ebi::aot {
V* Emitter::cellArray(const Ty& type, const Value& input, const Loc& loc) {
    if (input.kind != Value::View || !input.type || !arrayContainer(input.type) ||
        !arraySubtype(input.type, type))
        reject(loc, "cell array element representation differs from its input");
    const auto count = lower(layoutLength(type->args.front()))->get_ui();
    require(b.CreateICmpEQ(input.length, b.getInt64(count)), Length);
    return input.data;
}

Value Emitter::cell(const RuntimeNode& node, const Values& args) {
    auto& loc = node->loc;
    auto& name = node->text;
    if (!runtimeContext || inGuard || args.empty())
        reject(loc, "typed heap operation outside a resource context");
    bool alloc = name == "alloc";
    bool read = name == "load" || name == "take";
    bool write = alloc || name == "store";
    if (!alloc && args.front().kind != Value::Cell)
        reject(loc, "expected a typed cell handle");
    auto payload = heapPayload(node->type, node->args.front()->type, alloc);
    if (!payload || (!alloc && !equal(args.front().type->args.front(), payload)))
        reject(loc, "typed cell format does not match the checked operation");
    auto [layout, id, shape] = heapLayout(payload, layoutAbi(program.wordBits), loc);
    auto& type = cellDescriptors[{id, shape}];
    if (!type) {
        auto* descriptor = llvm::ConstantStruct::getAnon(
            {b.getInt32(EBI_RT_CELL_ABI), b.getInt32(layout.alignment),
             b.getInt64(layout.size.get_ui()), b.CreateGlobalString(id, "cell.type"),
             b.CreateGlobalString(shape, "cell.shape")});
        type =
            new llvm::GlobalVariable(output, descriptor->getType(), true,
                                     llvm::GlobalValue::PrivateLinkage, descriptor, "cell.layout");
        type->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    }

    auto image = imageLayout(payload, loc, ImageUse::Cell);
    V* values{};
    if (write && view(payload)) {
        // A fixed array is already an image. The runtime copies its elements
        // before returning and never retains the producer's address.
        values = cellArray(payload, args.back(), loc);
    } else if (read || write) {
        values = imageSlot(image, loc, ImageUse::Cell);
        if (write)
            writeImage(image, args.back(), values, loc);
    }

    std::vector<V*> operands;
    auto* handleSlot = alloc ? temporary(b.getInt64Ty()) : nullptr;
    if (alloc)
        operands.push_back(handleSlot);
    else if (read)
        operands.push_back(values);
    operands.push_back(runtimeContext);
    if (!alloc) {
        operands.push_back(args.front().data);
        if (name == "take" || name == "free")
            operands.back() = transfer(args.front(), loc, operands.back(), "ebi_rt_v1_cell_" + name,
                                       operands.size() - 1, node->args[0]->valueId);
    }
    operands.push_back(type);
    if (write)
        operands.push_back(values);
    auto* raw = runtimeCall("cell_" + name, operands);
    llvm::cast<llvm::CallInst>(raw)->setMetadata(
        "ebi.cell", llvm::MDNode::get(output.getContext(),
                                      llvm::ConstantAsMetadata::get(b.getInt32(node->valueId))));
    if (!specialization.path.empty()) {
        llvm::SmallVector<llvm::Metadata*> path;
        for (auto callId : specialization.path)
            path.push_back(llvm::ConstantAsMetadata::get(b.getInt32(callId)));
        llvm::cast<llvm::CallInst>(raw)->setMetadata("ebi.cell.path",
                                                     llvm::MDNode::get(output.getContext(), path));
    }
    auto* status = resourceStatus(raw, alloc);
    cells.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                       {"value_id", node->valueId},
                                       {"source", loc.str()},
                                       {"operation", name},
                                       {"identity", id},
                                       {"shape", shape},
                                       {"payload", describeImage(image, loc)},
                                       {"logical_bytes", layout.size.get_ui()},
                                       {"abi", EBI_RT_CELL_ABI}});

    if (alloc) {
        auto cellType = ty(K::Name, "cell", {payload}, "ebi_heap", loc);
        auto [result, success] = readPayload(cellType, b.getInt64Ty(), handleSlot, status, loc);
        acquire(result, success, nullptr, node.get());
        return Value::ok(status, result);
    }
    if (!read)
        return atomValue("ok");
    auto result = readImage(image, values, b.getTrue(), loc, ImageSource::Snapshot);
    if (resident)
        resident->snapshot(llvm::cast<llvm::AllocaInst>(values), node->valueId, result, loc);
    return result;
}

} // namespace ebi::aot
