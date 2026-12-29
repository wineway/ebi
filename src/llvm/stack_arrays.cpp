#include "ebi/arrays.hpp"
#include "emitter.hpp"

#include <limits>

namespace ebi::aot {
// A fixed stack result uses the inline payload. The pointer and length pair
// used when borrowing that payload is not part of the slot.
T* Emitter::arrayStorage(const Ty& physical, const Loc& loc) {
    const bool bytes = resourceBuffer(physical);
    if ((!bytes && (!view(physical) || physical->name != "array")) ||
        physical->args.size() != (bytes ? 1u : 2u) || physical->args.front()->kind != K::Integer)
        reject(loc, "stack storage requires a fixed array length or buffer capacity");

    T* cell = b.getInt8Ty();
    if (!bytes) {
        const auto& element = physical->args.back();
        arrayFormat(element, loc);
        cell = storage(element, loc);
    }
    // DataLayout computes the size of an array in bits before converting it
    // to bytes. Check the multiplication before asking LLVM for that size.
    const auto stride = output.getDataLayout().getTypeAllocSizeInBits(cell).getFixedValue();
    const auto count = lower(physical->args.front());
    if (!count || *count < 0 || *count > std::numeric_limits<uint64_t>::max() / stride)
        reject(loc, "fixed stack payload exceeds the LLVM layout limit");
    return llvm::ArrayType::get(cell, count->get_ui());
}

Value Emitter::stackArray(const RuntimeNode& node, const Values& evaluated) {
    const auto& loc = node->stack.value_or(node->loc);
    // A result can widen a bounded element domain without changing its
    // storage format. Use the validated caller layout in that case.
    auto physical = current->slots && current->slots->forwarded.contains(node.get())
                        ? current->payload
                        : base(node->type);
    auto* layout = llvm::cast<llvm::ArrayType>(arrayStorage(physical, loc));
    auto* cell = layout->getElementType();
    const auto count = layout->getNumElements();
    auto* length = b.getInt64(count);
    const bool bytes = resourceBuffer(physical);
    const bool tuple = node->module == "ebi_array" && node->text == "from_tuple";
    const bool fill = node->module == "ebi_array" && node->text == "fill";
    if (!node->stack || !runtimeContext || inGuard ||
        (bytes ? node->module != "ebi_mem" || node->text != "buffer" : !tuple && !fill))
        reject(loc, "expected an explicit stack array or buffer constructor");

    // Evaluation is already complete. Check all conversions before the first
    // store, and retain the single fill value even for a zero-length array.
    std::vector<V*> fields;
    V* initial = nullptr;
    if (tuple) {
        if (evaluated.size() != 1 || evaluated.front().kind != Value::Aggregate ||
            evaluated.front().fields.size() != count)
            reject(loc, "stack array length differs from its tuple input");
        for (const auto& field : evaluated.front().fields)
            fields.push_back(pack(field, physical->args.back(), loc));
    } else {
        if (evaluated.size() != (bytes ? 1u : 2u) || evaluated[0].kind != Value::Int)
            reject(loc, "invalid stack array or buffer initializer");
        require(compare("=:=", evaluated[0], {Value::Int, length}, loc), BadArgument);
        initial = bytes ? b.getInt8(0) : pack(evaluated[1], physical->args.back(), loc);
    }

    auto* slot = stackDestination(node, physical);
    // Keep initialization inside the controlled ABI. A large inline memset
    // expands at -O0. At -O3 adjacent stores (including inline memsets) can
    // merge into a regular memset and introduce an external call. Preserve
    // the individual chunks for large objects and allow ordinary scalar
    // optimizations on small ones.
    constexpr uint64_t blockBytes = 64;
    const auto size = output.getDataLayout().getTypeAllocSize(layout).getFixedValue();
    const bool preserve = size >= blockBytes;
    if (tuple) {
        for (size_t i = 0; i < fields.size(); ++i)
            b.CreateStore(fields[i], b.CreateGEP(cell, slot, b.getInt64(i)), preserve);
    } else if (count) {
        auto* fixed = llvm::dyn_cast<llvm::Constant>(initial);
        const bool zero = fixed && fixed->isNullValue();
        const bool repeatedByte = zero || cell->isIntegerTy(8);
        const uint64_t units = zero ? size : count;
        const uint64_t chunk = repeatedByte ? blockBytes : 1;
        auto* byte = zero ? b.getInt8(0) : initial;
        if (units >= chunk) {
            auto* before = b.GetInsertBlock();
            auto* loop = block("stack.fill");
            auto* done = block("stack.filled");
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto* index = b.CreatePHI(b.getInt64Ty(), 2);
            index->addIncoming(b.getInt64(0), before);
            if (repeatedByte)
                b.CreateMemSetInline(b.CreateGEP(b.getInt8Ty(), slot, index), llvm::Align(1), byte,
                                     b.getInt64(chunk), preserve);
            else
                b.CreateStore(initial, b.CreateGEP(cell, slot, index), preserve);
            auto* next = b.CreateAdd(index, b.getInt64(chunk));
            index->addIncoming(next, loop);
            b.CreateCondBr(b.CreateICmpULT(next, b.getInt64(units - units % chunk)), loop, done);
            b.SetInsertPoint(done);
        }
        if (const auto tail = units % chunk) {
            auto* start = b.CreateGEP(b.getInt8Ty(), slot, b.getInt64(units - tail));
            b.CreateMemSetInline(start, llvm::Align(1), byte, b.getInt64(tail));
        }
    }
    return {bytes ? Value::StackBuffer : Value::View, slot, false, length, physical};
}
} // namespace ebi::aot
