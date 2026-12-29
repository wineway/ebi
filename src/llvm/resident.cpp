#include "../runtime/ebi_runtime.h"
#include "continuation.hpp"
#include "ebi/layout.hpp"

#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Support/MathExtras.h>

#include <cstddef>

namespace ebi::aot {
namespace {
using Builder = llvm::IRBuilder<>;
using Cursor = ebi_rt_frame_cursor;
using Link = ebi_rt_frame_link;
using Stats = ebi_rt_frame_stats;
constexpr uint64_t alignment = EBI_RT_FRAME_ALIGNMENT;
static_assert(sizeof(Link) == alignment && sizeof(void*) == 8);

// Use the C ABI's physical offsets, independent of LLVM struct padding.
V* field(Builder& builder, V* pointer, uint64_t offset) {
    return builder.CreateConstGEP1_64(builder.getInt8Ty(), pointer, offset);
}

V* adjust(Builder& builder, V* stats, size_t offset, uint64_t delta) {
    auto* address = field(builder, stats, offset);
    auto* next = builder.CreateAdd(builder.CreateLoad(builder.getInt64Ty(), address),
                                   builder.getInt64(delta));
    builder.CreateStore(next, address);
    return next;
}

void setSize(llvm::json::Array& records, size_t start, uint64_t extent) {
    for (size_t i = start; i < records.size(); ++i) {
        auto* info = records[i].getAsObject();
        if (info->get("state_storage"))
            (*info)["frame_bytes"] = extent;
        if (info->get("start")) {
            (*info)["call_offset"] = extent - EBI_RT_FRAME_CALL_BYTES;
            if (!info->getBoolean("slot").value_or(true))
                (*info)["scalar_result_offset"] = extent - EBI_RT_FRAME_RESULT_BYTES;
        }
    }
}
} // namespace

Emitter::Resident::Resident(Emitter& outer)
    : emitter(outer), receipts(outer.waits.size()), yields(outer.yields.size()),
      invokes(outer.invokes.size()), extent(sizeof(Link)) {
    if (!outer.current->waitGroup)
        return;
    // Insert the final prologue at this marker after argument validation
    // and before loop PHIs. Pure tail forwarders need no storage at all.
    outer.resident = this;
    entry = llvm::cast<llvm::Instruction>(
        outer.b.CreateFreeze(llvm::PoisonValue::get(outer.b.getPtrTy()), "frame.marker"));
}

V* Emitter::Resident::base(llvm::Function* segment) const {
    if (segment == entry->getFunction())
        return entry;
    return segment->getArg(2);
}

uint64_t Emitter::Resident::slot(uint64_t size, llvm::Align align) {
    const auto offset = llvm::alignTo(extent, align);
    if (align.value() > alignment || offset > INT64_MAX - alignment ||
        size > INT64_MAX - alignment - offset)
        reject(emitter.current->source.loc, "unrepresentable resident frame");
    extent = offset + size;
    return offset;
}

void Emitter::Resident::reserve(V* value) {
    if (offsets.contains(value))
        return;
    const auto& layout = emitter.output.getDataLayout();
    auto* type = value->getType();
    const auto align = layout.getABITypeAlign(type);
    const auto offset = slot(layout.getTypeAllocSize(type).getFixedValue(), align);
    offsets.emplace(value, offset);

    // Write once when the value becomes available. A PHI belongs to the
    // start of its block, even if liveness was discovered several branches
    // later. A resumed load already names its old slot and bypasses this.
    Builder at(emitter.context);
    auto* fn = emitter.current->function;
    if (auto* inst = llvm::dyn_cast<llvm::Instruction>(value)) {
        auto* block = inst->getParent();
        if (inst->getFunction() != fn || inst->isTerminator())
            reject(emitter.current->source.loc, "invalid resident value definition");
        if (llvm::isa<llvm::PHINode>(inst))
            at.SetInsertPoint(block, block->getFirstInsertionPt());
        else
            at.SetInsertPoint(block, std::next(inst->getIterator()));
    } else if (fn == entry->getFunction()) {
        at.SetInsertPoint(entry->getParent(), std::next(entry->getIterator()));
    } else {
        auto& block = fn->getEntryBlock();
        at.SetInsertPoint(&block, block.getFirstInsertionPt());
    }
    at.CreateAlignedStore(value, field(at, base(fn), offset), align);
}

V* Emitter::Resident::reload(Builder& builder, V* frame, V* value) {
    const auto offset = offsets.at(value);
    const auto align = emitter.output.getDataLayout().getABITypeAlign(value->getType());
    auto* loaded = builder.CreateAlignedLoad(value->getType(), field(builder, frame, offset), align,
                                             "frame.value");
    offsets.emplace(loaded, offset);
    return loaded;
}

void Emitter::Resident::snapshot(llvm::AllocaInst* storage, unsigned source, const Value& result,
                                 const Loc& loc) {
    const auto& layout = emitter.output.getDataLayout();
    const auto bytes = layout.getTypeAllocSize(storage->getAllocatedType()).getFixedValue();
    const auto index = images.size();
    auto visit = [&](auto&& self, const Value& value) -> void {
        if (value.kind == Value::View) {
            // Only views defined by this snapshot are eligible. In particular,
            // a caller's array and a derived slice have no such definition.
            int64_t delta{};
            auto* root = llvm::GetPointerBaseWithConstantOffset(value.data, delta, layout, false);
            if (root != storage || delta < 0 || !value.localSequence || !value.type ||
                !arrayContainer(value.type) || value.type->name != "array" ||
                !llvm::isa<llvm::ConstantInt>(value.length))
                reject(loc, "invalid snapshot array definition");
            auto part = solveLayout(value.type, layoutAbi(emitter.program.wordBits), loc);
            auto at = static_cast<uint64_t>(delta);
            if (at > bytes || part.size > bytes - at ||
                storage->getAlign().value() < part.alignment || at % part.alignment)
                reject(loc, "array outside its snapshot image");
            if (images.size() == index)
                images.push_back({storage, source, bytes});
            projections.emplace(value.data, Projection{index, at, value.type, value.length});
        }
        for (const auto& field : value.fields)
            self(self, field);
    };
    visit(visit, result);
}

const Emitter::Resident::Projection* Emitter::Resident::projection(const Value& value) const {
    if (value.kind != Value::View || !value.localSequence)
        return nullptr;
    auto it = projections.find(value.data);
    if (it == projections.end() || value.length != it->second.length ||
        !equal(value.type, it->second.type))
        return nullptr;
    return &it->second;
}

void Emitter::Resident::reserveImage(size_t index) {
    auto& image = images.at(index);
    if (!image.offset)
        image.offset = slot(image.bytes, image.storage->getAlign());
}

V* Emitter::Resident::project(Builder& builder, V* frame, const Projection& view) {
    const auto& image = images.at(view.image);
    if (!image.offset)
        reject(emitter.current->source.loc, "missing resident snapshot");
    auto* address =
        builder.CreateInBoundsGEP(builder.getInt8Ty(), frame,
                                  builder.getInt64(image.offset + view.offset), "frame.projection");
    projections.emplace(address, view);
    return address;
}

void Emitter::Resident::placeImages() {
    // Liveness is complete now. Redirect the original snapshot destination
    // into its activation so no native pointer or payload copy crosses a wait.
    for (const auto& image : images) {
        if (!image.offset)
            continue;
        auto* fn = image.storage->getFunction();
        Builder at(emitter.context);
        if (fn == entry->getFunction())
            at.SetInsertPoint(entry->getParent(), std::next(entry->getIterator()));
        else {
            auto& block = fn->getEntryBlock();
            at.SetInsertPoint(&block, block.getFirstInsertionPt());
        }
        auto* address = at.CreateInBoundsGEP(at.getInt8Ty(), base(fn), at.getInt64(image.offset),
                                             "frame.snapshot");
        image.storage->replaceAllUsesWith(address);
        image.storage->eraseFromParent();
    }
}

void Emitter::returnStatus(V* status, llvm::CallInst* transfer) {
    auto* ret = b.CreateRet(status);
    if (resident)
        resident->exits.push_back(transfer ? static_cast<llvm::Instruction*>(transfer) : ret);
}

// Grow only if the current segment lacks capacity. The bound is tested by
// subtraction before the pointer advance, including the null initial cursor.
void Emitter::Resident::push(const Values& inputs) {
    auto& builder = emitter.b;
    auto* ctx = emitter.runtimeContext;
    auto* prologue = entry->getParent();
    auto* body = prologue->splitBasicBlock(entry, "frame.body");
    prologue->getTerminator()->eraseFromParent();
    auto* room = emitter.block("frame.room");
    auto* grow = emitter.block("frame.grow");
    auto* install = emitter.block("frame.push");
    auto* failed = emitter.block("frame.failed");
    builder.SetInsertPoint(prologue);
    auto acquire = emitter.output.getOrInsertFunction("ebi_rt_v1_frame_cursor", builder.getPtrTy(),
                                                      builder.getPtrTy());
    auto* cursor = builder.CreateCall(acquire, {ctx}, "cursor");
    builder.CreateCondBr(builder.CreateIsNotNull(cursor), room, failed);
    builder.SetInsertPoint(room);
    auto* top = field(builder, cursor, offsetof(Cursor, top));
    auto* end = field(builder, cursor, offsetof(Cursor, end));
    auto* endAddress =
        builder.CreatePtrToInt(builder.CreateLoad(builder.getPtrTy(), end), builder.getInt64Ty());
    auto* topAddress =
        builder.CreatePtrToInt(builder.CreateLoad(builder.getPtrTy(), top), builder.getInt64Ty());
    auto* available = builder.CreateSub(endAddress, topAddress);
    auto* bytes = builder.getInt64(extent);
    builder.CreateCondBr(builder.CreateICmpUGE(available, bytes), install, grow);
    builder.SetInsertPoint(grow);
    auto* result = emitter.runtimeCall("frame_grow", {ctx, bytes});
    builder.CreateCondBr(builder.CreateIsNull(result), install, failed);
    builder.SetInsertPoint(failed);
    auto* error = builder.CreatePHI(builder.getInt32Ty(), 2);
    error->addIncoming(builder.getInt32(EBI_RT_NOT_OWNER), prologue);
    error->addIncoming(result, grow);
    // The call has accepted its arguments. An internal allocation failure
    // precedes the function body but still discharges transferred owners.
    for (size_t i = inputs.size(); i; --i)
        if (takes(emitter.current->source.inputs[i - 1]))
            emitter.runtimeCall("drop", {ctx, inputs[i - 1].data});
    builder.CreateRet(emitter.processError(error));

    builder.SetInsertPoint(install);
    auto* frame = builder.CreateLoad(builder.getPtrTy(), top, "process.frame");
    auto* currentLink = field(builder, cursor, offsetof(Cursor, frame));
    builder.CreateStore(cursor, field(builder, frame, offsetof(Link, cursor)));
    auto* previous = builder.CreateLoad(builder.getPtrTy(), currentLink);
    builder.CreateStore(previous, field(builder, frame, offsetof(Link, previous)));
    builder.CreateStore(frame, currentLink);
    builder.CreateStore(field(builder, frame, extent), top);
    auto* stats = field(builder, cursor, offsetof(Cursor, stats));
    adjust(builder, stats, offsetof(Stats, frames), 1);
    adjust(builder, stats, offsetof(Stats, pushes), 1);
    auto* used = adjust(builder, stats, offsetof(Stats, used_bytes), extent);
    auto* peak = field(builder, stats, offsetof(Stats, peak_bytes));
    auto* maximum = builder.CreateLoad(builder.getInt64Ty(), peak);
    builder.CreateStore(builder.CreateSelect(builder.CreateICmpUGT(used, maximum), used, maximum),
                        peak);
    builder.CreateBr(body);
    entry->replaceAllUsesWith(frame);
}

// A wait transfers responsibility to its callback. Only final returns and
// true tail transfers come here. Keep musttail immediately adjacent to ret.
void Emitter::Resident::pop(llvm::Instruction* before) {
    auto* fn = before->getFunction();
    auto* frame = base(fn);
    auto* block = before->getParent();
    auto* done = block->splitBasicBlock(before, "frame.done");
    block->getTerminator()->eraseFromParent();
    Builder builder(block);
    auto* cursor =
        builder.CreateLoad(builder.getPtrTy(), field(builder, frame, offsetof(Link, cursor)));
    auto* previous =
        builder.CreateLoad(builder.getPtrTy(), field(builder, frame, offsetof(Link, previous)));
    builder.CreateStore(previous, field(builder, cursor, offsetof(Cursor, frame)));
    builder.CreateStore(frame, field(builder, cursor, offsetof(Cursor, top)));
    auto* stats = field(builder, cursor, offsetof(Cursor, stats));
    adjust(builder, stats, offsetof(Stats, frames), -1);
    adjust(builder, stats, offsetof(Stats, pops), 1);
    adjust(builder, stats, offsetof(Stats, used_bytes), -extent);
    auto* start =
        builder.CreateLoad(builder.getPtrTy(), field(builder, cursor, offsetof(Cursor, base)));
    auto* shrink = Block::Create(emitter.context, "frame.shrink", fn, done);
    auto* atBase = builder.CreateICmpEQ(frame, start);
    auto* hasPrevious = builder.CreateIsNotNull(previous);
    builder.CreateCondBr(builder.CreateAnd(atBase, hasPrevious), shrink, done);
    builder.SetInsertPoint(shrink);
    auto restore = emitter.output.getOrInsertFunction("ebi_rt_v1_frame_shrink",
                                                      builder.getInt32Ty(), builder.getPtrTy());
    builder.CreateCall(restore, {fn->getArg(1)});
    builder.CreateBr(done);
}

void Emitter::Resident::finish(const Values& inputs) {
    if (!entry)
        return;
    emitter.resident = nullptr;
    if (!registrations.empty()) {
        placeImages();
        extent = llvm::alignTo(extent, alignment);
        for (size_t i = invokes; i < emitter.invokes.size(); ++i)
            if (emitter.invokes[i].getAsObject()->get("start")) {
                if (extent > INT64_MAX - EBI_RT_FRAME_CALL_BYTES)
                    reject(emitter.current->source.loc, "unrepresentable waiting call frame");
                extent += EBI_RT_FRAME_CALL_BYTES;
                break;
            }
        for (auto [call, index] : registrations)
            call->setArgOperand(index, emitter.b.getInt64(extent));
        setSize(emitter.waits, receipts, extent);
        setSize(emitter.yields, yields, extent);
        setSize(emitter.invokes, invokes, extent);
        // Share one epilogue per segment. Many control-flow checks can
        // branch to it without replicating the accounting on every error.
        std::map<llvm::Function*, llvm::PHINode*> returns;
        for (auto* exit : exits) {
            auto* ret = llvm::dyn_cast<llvm::ReturnInst>(exit);
            if (!ret) {
                pop(exit);
                continue;
            }
            auto* fn = ret->getFunction();
            auto& result = returns[fn];
            if (!result) {
                auto* end = Block::Create(emitter.context, "frame.return", fn);
                Builder build(end);
                result = build.CreatePHI(build.getInt32Ty(), 2, "status");
                pop(build.CreateRet(result));
            }
            result->addIncoming(ret->getReturnValue(), ret->getParent());
            Builder(ret).CreateBr(result->getParent());
            ret->eraseFromParent();
        }
        push(inputs);
    }
    entry->eraseFromParent();
}
} // namespace ebi::aot
