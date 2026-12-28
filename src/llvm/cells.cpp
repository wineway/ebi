#include "../runtime/ebi_runtime.h"
#include "ebi/heap.hpp"
#include "ebi/layout.hpp"
#include "emitter.hpp"

#include <llvm/IR/Constants.h>

#include <algorithm>
#include <cstddef>

namespace ebi::aot {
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
    checkHeapStorage(payload, loc);
    auto layout = solveLayout(payload, layoutAbi(program.wordBits), loc);
    if (layout.alignment > alignof(std::max_align_t))
        reject(loc, "unsupported cell alignment");

    // The descriptors are immutable, module-local constants. Identity compares
    // the declaration and ordered field names by content across linked units.
    const auto id = heapIdentity(payload);
    auto widths = heapWidths(payload);
    bool aggregate = record(payload);
    auto fields = aggregate ? payload->layout->fieldStorage : Types{payload};
    auto* descriptor = llvm::ConstantStruct::getAnon(
        {b.getInt32(EBI_RT_CELL_V1), b.getInt32(layout.alignment), b.getInt64(layout.size.get_ui()),
         b.CreateGlobalString(id, "cell.type"), b.CreateGlobalString(widths, "cell.fields")});
    auto* type =
        new llvm::GlobalVariable(output, descriptor->getType(), true,
                                 llvm::GlobalValue::PrivateLinkage, descriptor, "cell.layout");
    type->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);

    auto* i32 = b.getInt32Ty();
    auto* vector = llvm::ArrayType::get(i32, std::max<size_t>(1, fields.size()));
    auto* values = (read || write) ? temporary(vector) : nullptr;
    auto element = [&](unsigned i) {
        return b.CreateInBoundsGEP(vector, values, {b.getInt32(0), b.getInt32(i)});
    };
    if (write) {
        auto& input = args.back();
        if (aggregate) {
            if (input.kind != Value::Aggregate || input.fields.size() != fields.size() + 1)
                reject(loc, "invalid cell record");
            require(
                compare("=:=", input.fields.front(), atomValue(payload->args.front()->name), loc),
                BadArgument);
        }
        for (unsigned i = 0; i < fields.size(); ++i) {
            auto& field = aggregate ? input.fields[i + 1] : input;
            auto* scalar = pack(field, fields[i], loc);
            b.CreateStore(b.CreateZExtOrTrunc(scalar, i32), element(i));
        }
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
                                       {"widths", widths},
                                       {"payload", describe(payload, loc)},
                                       {"logical_bytes", layout.size.get_ui()},
                                       {"abi", EBI_RT_CELL_V1}});

    if (alloc) {
        auto cellType = ty(K::Name, "cell", {payload}, "ebi_heap", loc);
        auto [result, success] = readPayload(cellType, b.getInt64Ty(), handleSlot, status, loc);
        acquire(result, success, nullptr, node.get());
        return Value::ok(status, result);
    }
    if (!read)
        return atomValue("ok");
    Value recordValue{Value::Aggregate, nullptr, false, nullptr, payload};
    if (aggregate)
        recordValue.fields.push_back(atomValue(payload->args.front()->name));
    for (unsigned i = 0; i < fields.size(); ++i) {
        auto* rawField = b.CreateLoad(i32, element(i));
        Value field{Value::Int, rawField};
        require(fits(field, fields[i], loc), AbiMismatch);
        if (!aggregate)
            return field;
        recordValue.fields.push_back(field);
    }
    return recordValue;
}
} // namespace ebi::aot
