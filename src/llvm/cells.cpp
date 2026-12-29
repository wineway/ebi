#include "../runtime/cell_format.hpp"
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

    V* values{};
    if (write && view(payload)) {
        // A fixed array is already an image. The runtime copies its elements
        // before returning and never retains the producer's address.
        values = cellArray(payload, args.back(), loc);
    } else if (read || write) {
        const auto bytes = std::max<uint64_t>(1, layout.size.get_ui());
        auto& used = sequenceScratch[current->function];
        if (bytes > maxSequenceScratch - used)
            reject(loc, "cell and sequence temporaries exceed the native frame budget");
        used += bytes;
        auto* image = temporary(llvm::ArrayType::get(b.getInt8Ty(), bytes));
        image->setAlignment(llvm::Align(layout.alignment));
        values = image;
        if (write)
            writeCellValue(payload, args.back(), values, loc);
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
            transfer(args.front(), loc);
    }
    operands.push_back(type);
    if (write)
        operands.push_back(values);
    auto* raw = runtimeCall("cell_" + name, operands);
    llvm::cast<llvm::CallInst>(raw)->setMetadata(
        "ebi.cell", llvm::MDNode::get(output.getContext(),
                                      llvm::ConstantAsMetadata::get(b.getInt32(node->valueId))));
    auto* status = resourceStatus(raw, alloc);
    cells.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                       {"value_id", node->valueId},
                                       {"source", loc.str()},
                                       {"operation", name},
                                       {"identity", id},
                                       {"shape", shape},
                                       {"payload", describeCell(payload, loc)},
                                       {"logical_bytes", layout.size.get_ui()},
                                       {"abi", EBI_RT_CELL_ABI}});

    if (alloc) {
        auto cellType = ty(K::Name, "cell", {payload}, "ebi_heap", loc);
        auto [result, success] = readPayload(cellType, b.getInt64Ty(), handleSlot, status, loc);
        acquire(result, success);
        return Value::ok(status, result);
    }
    if (!read)
        return atomValue("ok");
    auto result = readCellValue(payload, values, b.getTrue(), loc);
    if (resident)
        resident->snapshot(llvm::cast<llvm::AllocaInst>(values), node->valueId, result, loc);
    return result;
}

namespace {
const std::string& constructorName(const Ty& arm) {
    return arm->kind == K::Product ? arm->args.front()->name : arm->name;
}
} // namespace

llvm::json::Object Emitter::describeCell(const Ty& t, const Loc& loc) {
    using namespace llvm::json;
    auto layout = solveLayout(t, layoutAbi(program.wordBits), loc);
    Object info{
        {"type", show(t)}, {"bytes", layout.size.get_ui()}, {"alignment", layout.alignment}};
    if (t->kind == K::Product) {
        Array offsets, fields;
        for (size_t i = 0; i < layout.offsets.size(); ++i) {
            const auto& [name, at] = layout.offsets[i];
            const auto& item = t->args[i + record(t)];
            offsets.push_back(at.get_ui());
            fields.push_back(Object{{"name", name},
                                    {"offset", at.get_ui()},
                                    {"storage", show(item)},
                                    {"domain", show(item)},
                                    {"layout", describeCell(item, loc)}});
        }
        info["offsets"] = std::move(offsets);
        info["fields"] = std::move(fields);
        info["tag"] = record(t) ? t->args.front()->name : "";
    } else if (view(t)) {
        info["length"] = lower(layoutLength(t->args.front()))->get_ui();
        const auto& item = t->args.back();
        info["element"] = describeCell(item, loc);
        info["stride"] = solveLayout(item, layoutAbi(program.wordBits), loc).size.get_ui();
    } else if (t->kind == K::Union || t->kind == K::Adt) {
        auto arms = layoutAlternatives(t, loc);
        info["tag_bits"] = 8 * runtime::tagBytes(arms.size());
        info["payload_offset"] = layout.offsets[1].second.get_ui();
        Array variants;
        for (const auto& arm : arms)
            variants.push_back(Object{{"tag", constructorName(arm)},
                                      {"tuple", arm->kind == K::Product},
                                      {"layout", describeCell(layoutBranch(arm), loc)}});
        info["constructors"] = std::move(variants);
    }
    return info;
}

void Emitter::writeCellValue(const Ty& t, const Value& value, V* address, const Loc& loc) {
    auto layout = solveLayout(t, layoutAbi(program.wordBits), loc);
    if (t->kind == K::Product) {
        if (value.kind != Value::Aggregate || value.fields.size() != t->args.size())
            reject(loc, "invalid cell product " + show(t));
        if (record(t))
            require(compare("=:=", value.fields.front(), atomValue(t->args.front()->name), loc),
                    BadArgument);
        for (size_t i = 0; i < layout.offsets.size(); ++i) {
            auto* at = b.CreateInBoundsGEP(b.getInt8Ty(), address,
                                           b.getInt64(layout.offsets[i].second.get_ui()));
            auto field = i + record(t);
            writeCellValue(t->args[field], value.fields[field], at, loc);
        }
        return;
    }
    if (t->kind == K::Adt || t->kind == K::Union)
        return writeCellSum(t, value, address, loc);
    if (view(t)) {
        auto* data = cellArray(t, value, loc);
        if (layout.size != 0) {
            // Checked machine arrays have contiguous storage. The input
            // view need not carry the alignment of the destination image.
            b.CreateMemCpyInline(address, llvm::Align(layout.alignment), data, llvm::Align(1),
                                 b.getInt64(layout.size.get_ui()));
        }
        return;
    }
    auto* scalar = pack(value, t, loc);
    if (t->kind == K::Float)
        require(finite(scalar), Nonfinite);
    b.CreateAlignedStore(scalar, address, llvm::Align(layout.alignment));
}

void Emitter::writeCellSum(const Ty& t, const Value& value, V* address, const Loc& loc) {
    auto arms = layoutAlternatives(t, loc);
    const auto bits = 8 * runtime::tagBytes(arms.size());
    auto layout = solveLayout(t, layoutAbi(program.wordBits), loc);
    auto* body =
        b.CreateInBoundsGEP(b.getInt8Ty(), address, b.getInt64(layout.offsets[1].second.get_ui()));
    auto writeTag = [&](V* ordinal) {
        b.CreateAlignedStore(b.CreateZExtOrTrunc(ordinal, b.getIntNTy(bits)), address,
                             llvm::Align(bits / 8));
    };
    auto writeArm = [&](const Value& item) {
        if (item.kind == Value::Atom || item.kind == Value::Bool) {
            // An atom ID is local to the compiled unit. Store the declared
            // constructor ordinal, even for a dynamic boolean or reason.
            V* ordinal = b.getInt32(arms.size());
            for (unsigned i = 0; i < arms.size(); ++i) {
                if (arms[i]->kind != K::Literal)
                    continue;
                auto constructor = atomValue(arms[i]->name);
                if (constructor.kind == item.kind)
                    ordinal = b.CreateSelect(b.CreateICmpEQ(item.data, constructor.data),
                                             b.getInt32(i), ordinal);
            }
            require(b.CreateICmpULT(ordinal, b.getInt32(arms.size())), BadArgument);
            writeTag(ordinal);
            return;
        }
        if (item.kind != Value::Aggregate || item.fields.empty())
            reject(loc, "expected a tagged cell constructor");
        auto literal = item.fields.front().logical;
        if ((!literal || literal->kind != K::Literal) && item.logical &&
            item.logical->kind == K::Product && !item.logical->args.empty())
            literal = item.logical->args.front();
        if (!literal || literal->kind != K::Literal)
            reject(loc, "missing cell constructor name");
        for (unsigned i = 0; i < arms.size(); ++i) {
            const auto& arm = arms[i];
            if (arm->kind != K::Product || constructorName(arm) != literal->name ||
                arm->args.size() != item.fields.size())
                continue;
            writeTag(b.getInt32(i));
            if (record(arm))
                writeCellValue(arm, item, body, loc);
            else {
                Value tuple{Value::Aggregate};
                tuple.fields.assign(item.fields.begin() + 1, item.fields.end());
                writeCellValue(layoutBranch(arm), tuple, body, loc);
            }
            return;
        }
        reject(loc, "unknown cell constructor " + literal->name);
    };

    if (value.kind == Value::Variant) {
        // Inactive SSA columns may have a completely different format. Only
        // check and write the selected alternative. A single runtime call
        // follows the join, so a failing conversion cannot partially commit.
        require(b.CreateICmpULT(value.data, b.getInt32(value.fields.size())), BadArgument);
        auto* done = block("cell.sum.ready");
        auto* invalid = block("cell.sum.invalid");
        auto* dispatch = b.CreateSwitch(value.data, invalid, value.fields.size());
        b.SetInsertPoint(invalid);
        b.CreateUnreachable();
        for (unsigned i = 0; i < value.fields.size(); ++i) {
            auto* entry = block("cell.sum.arm");
            dispatch->addCase(b.getInt32(i), entry);
            b.SetInsertPoint(entry);
            writeArm(value.fields[i]);
            b.CreateBr(done);
        }
        b.SetInsertPoint(done);
    } else if (value.kind == Value::Result || value.kind == Value::Command) {
        // The status ABI shares an error representation. Its success
        // constructor is either the atom ok or the pair {ok, Payload}.
        auto writeStatus = [&](bool success) {
            if (!success)
                return writeArm(logicalTuple({Value::Result, value.data}, loc));
            if (value.kind == Value::Command)
                return writeArm(atomValue("ok"));
            writeArm(logicalTuple(Value::ok(b.getInt32(Success), value.fields.front()), loc));
        };
        if (value.kind == Value::Result && value.fields.empty())
            return writeStatus(false);
        if (auto* status = llvm::dyn_cast<llvm::ConstantInt>(value.data))
            return writeStatus(status->isZero());
        auto* ok = block("cell.sum.ok");
        auto* error = block("cell.sum.error");
        auto* done = block("cell.sum.ready");
        b.CreateCondBr(b.CreateIsNull(value.data), ok, error);
        b.SetInsertPoint(ok);
        writeStatus(true);
        b.CreateBr(done);
        b.SetInsertPoint(error);
        writeStatus(false);
        b.CreateBr(done);
        b.SetInsertPoint(done);
    } else
        writeArm(value);
}

Value Emitter::readCellValue(const Ty& t, V* address, V* live, const Loc& loc) {
    auto layout = solveLayout(t, layoutAbi(program.wordBits), loc);
    auto at = [&](size_t i) {
        return b.CreateInBoundsGEP(b.getInt8Ty(), address,
                                   b.getInt64(layout.offsets[i].second.get_ui()));
    };
    auto load = [&](T* format) {
        // The runtime initializes every snapshot byte. Mask overlapping
        // columns before interpreting any inactive float or nested tag.
        auto* raw = b.CreateAlignedLoad(format, address, llvm::Align(layout.alignment));
        return b.CreateSelect(live, raw, llvm::Constant::getNullValue(format));
    };
    if (t->kind == K::Product) {
        Value result{Value::Aggregate, nullptr, false, nullptr, t};
        if (record(t))
            result.fields.push_back(atomValue(t->args.front()->name));
        for (size_t i = 0; i < layout.offsets.size(); ++i)
            result.fields.push_back(readCellValue(t->args[i + record(t)], at(i), live, loc));
        return result;
    }
    if (view(t)) {
        auto n = lower(layoutLength(t->args.front()))->get_ui();
        Value result{Value::View, address, false, b.getInt64(n), t};
        result.localSequence = true;
        return result;
    }
    if (t->kind != K::Union && t->kind != K::Adt)
        return unpack(t, load(storage(t, loc)), nullptr, loc);

    auto arms = layoutAlternatives(t, loc);
    auto* tag =
        b.CreateZExtOrTrunc(load(b.getIntNTy(8 * runtime::tagBytes(arms.size()))), b.getInt32Ty());
    require(b.CreateICmpULT(tag, b.getInt32(arms.size())), AbiMismatch);
    if (arms.size() == 2 && std::ranges::all_of(arms, booleanType))
        return {Value::Bool, b.CreateICmpEQ(tag, b.getInt32(arms[0]->name == "true" ? 0 : 1))};
    if (std::ranges::all_of(
            arms, [](const Ty& arm) { return arm->kind == K::Literal && !booleanType(arm); })) {
        V* id = b.getInt32(atomId(arms.front()->name));
        for (unsigned i = 1; i < arms.size(); ++i)
            id = b.CreateSelect(b.CreateICmpEQ(tag, b.getInt32(i)),
                                b.getInt32(atomId(arms[i]->name)), id);
        return {Value::Atom, id};
    }

    Value result{Value::Variant, tag, false, nullptr, ty(K::Union, {}, arms)};
    result.logical = t;
    auto* body = at(1);
    for (unsigned i = 0; i < arms.size(); ++i) {
        const auto& arm = arms[i];
        auto item = atomValue(constructorName(arm));
        if (arm->kind == K::Product) {
            auto* selected = b.CreateAnd(live, b.CreateICmpEQ(tag, b.getInt32(i)));
            auto tuple = readCellValue(layoutBranch(arm), body, selected, loc);
            if (!record(arm))
                tuple.fields.insert(tuple.fields.begin(), item);
            tuple.type = arm;
            tuple.logical = arm;
            item = std::move(tuple);
        }
        result.fields.push_back(std::move(item));
    }
    return result;
}
} // namespace ebi::aot
