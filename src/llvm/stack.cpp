#include "ebi/layout.hpp"
#include "emitter.hpp"

namespace ebi::aot {
namespace {
Ty fieldType(const Ty& product, unsigned field) {
    if (product->name.starts_with('#')) {
        if (product->layout && !product->layout->fieldStorage.empty())
            return base(product->layout->fieldStorage.at(field));
        ++field;
    }
    return base(product->args.at(field));
}
} // namespace

// A product of small immediate values can have a private slot ABI even
// when it does not have an observable Plain Native layout in the language.
T* Emitter::stackStorage(const Ty& physical, const Loc& loc) {
    if (buffer(physical) || view(physical))
        return arrayStorage(physical, loc);
    if (physical->kind != K::Product)
        reject(loc, "unsupported stack layout for " + show(physical));
    auto* layout = llvm::cast<llvm::StructType>(storage(physical, loc));
    for (unsigned i = 0; i < layout->getNumElements(); ++i) {
        auto field = fieldType(physical, i);
        if (simpleInt(field) && (!lower(field) || !upper(field)))
            reject(loc, "stack integer fields require a fixed domain");
    }
    if (physical->layout) {
        auto contract = solveLayout(physical, layoutAbi(program.wordBits), loc);
        auto* actual = output.getDataLayout().getStructLayout(layout);
        if (contract.size != actual->getSizeInBytes().getFixedValue() ||
            contract.alignment != actual->getAlignment().value() ||
            contract.offsets.size() != layout->getNumElements())
            reject(loc, "stack object disagrees with its declared layout");
        for (unsigned i = 0; i < layout->getNumElements(); ++i)
            if (contract.offsets[i].second != actual->getElementOffset(i).getFixedValue())
                reject(loc, "stack field disagrees with its declared offset");
    }
    return layout;
}

llvm::json::Object Emitter::describeStack(const Ty& physical, const Loc& loc) {
    auto* type = stackStorage(physical, loc);
    const auto& data = output.getDataLayout();
    llvm::json::Object info{{"type", show(physical)},
                            {"bytes", data.getTypeAllocSize(type).getFixedValue()},
                            {"alignment", data.getABITypeAlign(type).value()},
                            {"passing", "pointer"}};
    if (auto* aggregate = llvm::dyn_cast<llvm::StructType>(type)) {
        auto* layout = data.getStructLayout(aggregate);
        llvm::json::Array offsets;
        for (unsigned i = 0; i < aggregate->getNumElements(); ++i)
            offsets.push_back(layout->getElementOffset(i).getFixedValue());
        info["offsets"] = std::move(offsets);
    } else if (auto* array = llvm::dyn_cast<llvm::ArrayType>(type)) {
        info["capacity"] = array->getNumElements();
        info["stride"] = data.getTypeAllocSize(array->getElementType()).getFixedValue();
    }
    return info;
}

V* Emitter::stackDestination(const RuntimeNode& node, const Ty& physical) {
    const auto& loc = node->stack.value_or(node->loc);
    if (!runtimeContext || !current->slots || failedGuard)
        reject(loc, "stack construction requires an active runtime region");
    bool forwarded = current->slots->forwarded.contains(node.get());
    if (forwarded && (!current->callerSlot() || !equal(physical, current->payload)))
        reject(loc, "incompatible caller result slot");
    auto* type = stackStorage(physical, loc);
    auto size = output.getDataLayout().getTypeAllocSize(type).getFixedValue();
    auto alignment = output.getDataLayout().getABITypeAlign(type).value();
    auto kind = node->stack ? (forwarded ? "caller-construction" : "temporary")
                            : (forwarded ? "caller-forward" : "caller-reservation");
    stackSites.push_back(llvm::json::Object{{"source", loc.str()},
                                            {"symbol", current->function->getName().str()},
                                            {"value_id", node->valueId},
                                            {"kind", kind},
                                            {"type", show(physical)},
                                            {"bytes", size},
                                            {"alignment", alignment}});
    if (forwarded)
        return current->function->getArg(0);

    // The target starts with process storage. The separate guarded native
    // variant fills the last argument with storage in its own frame.
    auto* out = temporary(b.getPtrTy());
    auto* status =
        runtimeCall("stack_push", {out, runtimeContext, b.getInt64(size), b.getInt64(alignment),
                                   llvm::ConstantPointerNull::get(b.getPtrTy())});
    propagate(b.CreateSelect(b.CreateIsNull(status), b.getInt32(Success), processError(status)),
              false);
    auto* destination = b.CreateLoad(b.getPtrTy(), out, "stack.slot");
    owners.push_back({Value::StackSlot, destination, b.getTrue(), nullptr, afterScopes.size()});
    return destination;
}

Value Emitter::stackValue(const Ty& physical, V* destination, const Loc& loc) {
    if (physical->kind == K::Product)
        return unpack(physical, destination, nullptr, loc);
    auto* array = llvm::cast<llvm::ArrayType>(arrayStorage(physical, loc));
    return {buffer(physical) ? Value::StackBuffer : Value::View, destination, false,
            b.getInt64(array->getNumElements()), physical};
}

Value Emitter::stackTuple(const RuntimeNode& node, const Values& fields) {
    const auto& loc = *node->stack;
    auto type = current->slots && current->slots->forwarded.contains(node.get()) ? current->payload
                                                                                 : base(node->type);
    if (type->kind != K::Product || type->args.size() != fields.size())
        reject(loc, "a stack product needs a known matching arity");
    auto* layout = llvm::cast<llvm::StructType>(stackStorage(type, loc));
    // All conversions and the quota check must finish before the first store.
    std::vector<V*> packed;
    for (unsigned i = 0; i < layout->getNumElements(); ++i)
        packed.push_back(pack(fields.at(i + record(type)), fieldType(type, i), loc));
    auto* slot = stackDestination(node, type);
    for (unsigned i = 0; i < packed.size(); ++i)
        b.CreateStore(packed[i], b.CreateStructGEP(layout, slot, i));
    return stackValue(type, slot, loc);
}
} // namespace ebi::aot
