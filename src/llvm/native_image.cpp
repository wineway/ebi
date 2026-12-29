#include "../runtime/cell_format.hpp"
#include "ebi/arrays.hpp"
#include "ebi/heap.hpp"
#include "emitter.hpp"

#include <algorithm>
#include <llvm/IR/Constants.h>

namespace ebi::aot {
namespace {
const std::string& constructorName(const Ty& arm) {
    return arm->kind == K::Product ? arm->args.front()->name : arm->name;
}
} // namespace

bool Emitter::needsImage(const Ty& type) {
    if (type->kind == K::Adt)
        return true;
    if (type->kind == K::Union)
        return !integerDomain(type) && !numericUnion(type) && !booleanType(type);
    if (type->kind != K::Product)
        return false;

    // Fixed flat machine fields already have a directly verified LLVM
    // structure. More general fields need recursive decoding at the boundary.
    auto machine = [](const Ty& field) {
        return field->module == "ebi" && (simpleInt(field) || field->kind == K::Float);
    };
    if (record(type) && type->layout)
        return !std::ranges::all_of(type->layout->fieldStorage, machine);
    return !std::ranges::all_of(type->args, machine);
}

NativeImage Emitter::imageLayout(const Ty& type, const Loc& loc, ImageUse use) {
    const bool cell = use == ImageUse::Cell;
    const auto view = cell ? LayoutView::Declared : LayoutView::Runtime;
    auto abi = layoutAbi(program.wordBits);
    auto plan = [&](auto&& self, const Ty& t) -> NativeImage {
        NativeImage image{NativeImage::Scalar, t};
        if (t->usageLimit != UsageLimit::None ||
            (t->layout &&
             (t->layout->alignment || (t->layout->mode != "native" && t->layout->mode != "c"))))
            reject(loc, "requires independent fields with a supported layout in " + show(t));
        if (t->kind == K::Product) {
            image.kind = NativeImage::Tuple;
            bool named = record(t);
            if (named && (!t->layout || t->layout->fieldStorage.size() + 1 != t->args.size() ||
                          t->layout->fieldNames.size() + 1 != t->args.size()))
                reject(loc, "requires a declared native record for " + show(t));
            if (!named && !t->name.empty())
                reject(loc, "unsupported native product " + show(t));
            std::vector<std::pair<std::string, Layout>> fields;
            for (size_t i = named; i < t->args.size(); ++i) {
                auto field = named ? layoutType(t->layout->fieldStorage[i - 1], view) : t->args[i];
                auto name = named ? t->layout->fieldNames[i - 1] : std::to_string(i + 1);
                auto& child = image.fields.emplace_back(self(self, field));
                fields.emplace_back(std::move(name), child.layout);
            }
            image.layout = productLayout(fields);
        } else if (cell && arrayContainer(t)) {
            image.kind = NativeImage::Array;
            image.layout = solveLayout(t, abi, loc);
            image.fields.push_back(self(self, t->args.back()));
        } else if (t->kind == K::Literal) {
            image.kind = NativeImage::Constant;
        } else if (integerDomain(t) || t->kind == K::Float ||
                   (!cell && (booleanType(t) || numericUnion(t)))) {
            auto* scalar = storage(t, loc);
            const auto& data = output.getDataLayout();
            image.layout = {data.getTypeAllocSize(scalar).getFixedValue(),
                            static_cast<unsigned>(data.getABITypeAlign(scalar).value())};
        } else if (t->kind == K::Adt || t->kind == K::Union) {
            image.kind = NativeImage::Sum;
            image.arms = layoutAlternatives(t, loc, view);
            if (image.arms.empty())
                reject(loc, "empty native sum");
            std::vector<Layout> arms;
            std::map<std::pair<std::string, size_t>, Types> heads;
            for (const auto& arm : image.arms) {
                auto alt = taggedAlternative(arm);
                if (!alt)
                    reject(loc, "requires a closed tagged alternative in " + show(t));
                auto& previous = heads[{alt->tag, arm->args.size()}];
                for (const auto& prior : previous)
                    if (meet(prior, arm)->kind != K::Bottom)
                        reject(loc, "overlapping native alternatives in " + show(t));
                previous.push_back(arm);
                auto& branch = image.fields.emplace_back(self(self, layoutBranch(arm)));
                arms.push_back(branch.layout);
            }
            image.layout = sumLayout(arms);
        } else {
            reject(loc, "no fixed native field representation for " + show(t));
        }
        // An explicit declaration is authoritative. Cross-check it even
        // when nested in a tuple whose other fields have only ABI layouts.
        if (t->layout || (cell && t == type)) {
            auto physical = solveLayout(t, abi, loc);
            if (physical.size != image.layout.size ||
                physical.alignment != image.layout.alignment ||
                physical.offsets != image.layout.offsets)
                reject(loc, "aggregate ABI differs from the declared layout of " + show(t));
        }
        if (image.layout.size >= (mpz_class(1) << abi.wordBits))
            reject(loc, "native aggregate size exceeds usize()");
        return image;
    };
    return plan(plan, type);
}

llvm::AllocaInst* Emitter::imageSlot(const NativeImage& image, const Loc& loc, ImageUse use) {
    const auto size = image.layout.size.get_ui();
    const auto bytes = std::max<uint64_t>(1, size);
    auto& used = sequenceScratch[current->function];
    if (bytes > maxSequenceScratch - used)
        reject(loc, "native aggregate and sequence temporaries exceed the native frame budget");
    used += bytes;
    // Cells require an addressable image even at size zero. A guarded
    // native result load must cover exactly the bytes written on success.
    auto* slot =
        temporary(llvm::ArrayType::get(b.getInt8Ty(), use == ImageUse::Cell ? bytes : size));
    slot->setAlignment(llvm::Align(image.layout.alignment));
    return slot;
}

V* Emitter::prepareImage(const NativeImage& image, const Value& value, const Loc& loc) {
    auto* slot = imageSlot(image, loc);
    b.CreateMemSetInline(slot, slot->getAlign(), b.getInt8(0),
                         b.getInt64(image.layout.size.get_ui()));
    writeImage(image, value, slot, loc);
    return slot;
}

llvm::json::Object Emitter::describeImage(const NativeImage& image, const Loc& loc) {
    using namespace llvm::json;
    const auto& t = image.type;
    const auto& layout = image.layout;
    Object info{
        {"type", show(t)}, {"bytes", layout.size.get_ui()}, {"alignment", layout.alignment}};
    if (image.kind == NativeImage::Tuple) {
        Array offsets, fields;
        for (size_t i = 0; i < layout.offsets.size(); ++i) {
            const auto& [name, at] = layout.offsets[i];
            const auto& item = t->args[i + record(t)];
            offsets.push_back(at.get_ui());
            fields.push_back(Object{{"name", name},
                                    {"offset", at.get_ui()},
                                    {"storage", show(image.fields[i].type)},
                                    {"domain", show(item)},
                                    {"layout", describeImage(image.fields[i], loc)}});
        }
        info["offsets"] = std::move(offsets);
        info["fields"] = std::move(fields);
        info["tag"] = record(t) ? t->args.front()->name : "";
    } else if (image.kind == NativeImage::Array) {
        info["length"] = lower(layoutLength(t->args.front()))->get_ui();
        info["element"] = describeImage(image.fields.front(), loc);
        info["stride"] = image.fields.front().layout.size.get_ui();
    } else if (image.kind == NativeImage::Sum) {
        const auto& arms = image.arms;
        info["tag_bits"] = 8 * runtime::tagBytes(arms.size());
        info["payload_offset"] = layout.offsets[1].second.get_ui();
        Array variants;
        info["tag_offset"] = 0;
        for (unsigned i = 0; i < arms.size(); ++i) {
            const auto& arm = arms[i];
            variants.push_back(Object{{"tag", constructorName(arm)},
                                      {"ordinal", i},
                                      {"tuple", arm->kind == K::Product},
                                      {"arity", arm->args.size()},
                                      {"layout", describeImage(image.fields[i], loc)}});
        }
        info["constructors"] = std::move(variants);
    } else if (image.kind == NativeImage::Constant) {
        info["literal"] = t->name;
    } else if (integerDomain(t)) {
        auto domain = integerStorage(t, loc);
        info["bits"] = domain.width;
        info["signed"] = domain.isSigned;
    } else if (numericUnion(t)) {
        describeNumeric(info, t, loc);
        info.erase("passing");
    }
    return info;
}

void Emitter::writeImage(const NativeImage& image, const Value& value, V* address, const Loc& loc) {
    const auto& t = image.type;
    const auto& layout = image.layout;
    if (image.kind == NativeImage::Constant) {
        require(compare("=:=", value, atomValue(t->name), loc), BadArgument);
        return;
    }
    if (image.kind == NativeImage::Tuple) {
        if (value.kind != Value::Aggregate)
            return writeImage(image, logicalTuple(value, loc), address, loc);
        if (value.fields.size() != t->args.size())
            reject(loc, "invalid native tuple arity for " + show(t));
        if (record(t))
            checkRecord(value, t, loc);
        for (size_t i = 0; i < layout.offsets.size(); ++i) {
            auto* at = b.CreateInBoundsGEP(b.getInt8Ty(), address,
                                           b.getInt64(layout.offsets[i].second.get_ui()));
            auto field = i + record(t);
            writeImage(image.fields[i], value.fields[field], at, loc);
        }
        return;
    }
    if (image.kind == NativeImage::Sum)
        return writeSum(image, value, address, loc);
    if (image.kind == NativeImage::Array) {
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

void Emitter::writeSum(const NativeImage& image, const Value& value, V* address, const Loc& loc) {
    const auto& arms = image.arms;
    const auto bits = 8 * runtime::tagBytes(arms.size());
    auto [ordinal, selected] = selectVariant(value, arms, loc);
    auto* tag = b.CreateZExtOrTrunc(ordinal, b.getIntNTy(bits));
    b.CreateAlignedStore(tag, address, llvm::Align(bits / 8));

    // Pure enums have no payload. A selected product writes its arguments
    // after the tag, while a record retains its declared field storage.
    if (std::ranges::all_of(selected,
                            [&](const auto& edge) { return arms[edge.first]->kind == K::Literal; }))
        return;
    auto* body = b.CreateInBoundsGEP(b.getInt8Ty(), address,
                                     b.getInt64(image.layout.offsets[1].second.get_ui()));
    auto write = [&](unsigned i, const Value& item) {
        if (arms[i]->kind == K::Literal)
            return;
        if (record(arms[i]))
            return writeImage(image.fields[i], item, body, loc);
        Value tuple{Value::Aggregate};
        tuple.fields.assign(item.fields.begin() + 1, item.fields.end());
        writeImage(image.fields[i], tuple, body, loc);
    };
    if (auto* fixed = llvm::dyn_cast<llvm::ConstantInt>(ordinal)) {
        auto it = selected.find(fixed->getZExtValue());
        if (it == selected.end())
            reject(loc, "missing active native constructor");
        return write(it->first, it->second);
    }
    // A slot may hold unrelated representations on inactive edges. Only
    // the chosen arm can validate and write its fields into the temporary.
    auto* done = block("image.sum.ready");
    auto* invalid = block("image.sum.invalid");
    auto* dispatch = b.CreateSwitch(ordinal, invalid, selected.size());
    failBlock(invalid, b.getInt32(BadArgument));
    for (const auto& [i, item] : selected) {
        auto* entry = block("image.sum.arm");
        dispatch->addCase(b.getInt32(i), entry);
        b.SetInsertPoint(entry);
        write(i, item);
        b.CreateBr(done);
    }
    b.SetInsertPoint(done);
}

Value Emitter::readImage(const NativeImage& image, V* address, V* live, const Loc& loc,
                         ImageSource source) {
    const auto& t = image.type;
    const auto& layout = image.layout;
    auto at = [&](size_t i) {
        return b.CreateInBoundsGEP(b.getInt8Ty(), address,
                                   b.getInt64(layout.offsets[i].second.get_ui()));
    };
    const bool entry = source == ImageSource::Entry;
    const bool argument = entry || source == ImageSource::Argument;
    if (argument && live != b.getTrue() && layout.size != 0) {
        // Host memory supplies only the active payload. One branch guards
        // the whole constructor, including any nested validation and loads.
        auto* before = b.GetInsertBlock();
        auto* arm = block("image.live");
        auto* done = block("image.ready");
        b.CreateCondBr(live, arm, done);
        b.SetInsertPoint(arm);
        auto value = readImage(image, address, b.getTrue(), loc, source);
        auto* loaded = b.GetInsertBlock();
        b.CreateBr(done);
        b.SetInsertPoint(done);
        mergeGuarded(value, before, loaded);
        return value;
    }
    auto load = [&](T* format, V* ptr) -> V* {
        auto* raw = b.CreateAlignedLoad(format, ptr, llvm::Align(1));
        if (argument)
            return raw;
        // A compiler-prepared image and a cell snapshot are initialized
        // throughout. Mask inactive bits before interpreting a float or tag.
        return b.CreateSelect(live, raw, llvm::Constant::getNullValue(format));
    };

    if (image.kind == NativeImage::Constant)
        return atomValue(t->name);
    if (image.kind == NativeImage::Tuple) {
        Value result{Value::Aggregate, nullptr, false, nullptr, t};
        result.logical = t;
        if (record(t))
            result.fields.push_back(atomValue(t->args.front()->name));
        for (size_t i = 0; i < layout.offsets.size(); ++i) {
            auto field = readImage(image.fields[i], at(i), live, loc, source);
            const auto& domain = t->args[i + record(t)];
            if (entry && field.kind == Value::Int && !equal(image.fields[i].type, domain))
                require(fits(field, domain, loc), BadArgument);
            result.fields.push_back(std::move(field));
        }
        return result;
    }
    if (image.kind == NativeImage::Array) {
        auto n = lower(layoutLength(t->args.front()))->get_ui();
        Value result{Value::View, address, false, b.getInt64(n), t};
        result.localSequence = true;
        return result;
    }
    if (image.kind == NativeImage::Scalar) {
        auto* format = storage(t, loc);
        if (numericUnion(t)) {
            auto* bits = load(format->getStructElementType(0), address);
            auto* tag = load(b.getInt8Ty(), b.CreateStructGEP(format, address, 1));
            return unpackNumeric(t, tag, bits, loc, entry);
        }
        auto* raw = load(format, address);
        auto result = unpack(t, raw, nullptr, loc);
        result.logical = t;
        if (entry) {
            if (result.kind == Value::Int)
                require(fits(result, t, loc), BadArgument);
            else if (result.kind == Value::Bool)
                require(b.CreateICmpULE(raw, b.getInt8(1)), BadArgument);
            else if (result.kind == Value::Float)
                require(finite(raw), Nonfinite);
        }
        return result;
    }

    const auto& arms = image.arms;
    const auto bits = 8 * runtime::tagBytes(arms.size());
    auto* ordinal = load(b.getIntNTy(bits), address);
    auto* tag = b.CreateZExtOrTrunc(ordinal, b.getInt32Ty());
    if ((entry || source == ImageSource::Snapshot) && arms.size() < (uint64_t{1} << bits))
        require(b.CreateICmpULT(tag, b.getInt32(arms.size())), entry ? BadArgument : AbiMismatch);
    if (arms.size() == 2 && std::ranges::all_of(arms, booleanType))
        return {Value::Bool, b.CreateICmpEQ(tag, b.getInt32(arms[0]->name == "true" ? 0 : 1))};
    Value result{Value::Variant, tag, false, nullptr, ty(K::Union, {}, arms)};
    result.logical = t;
    auto* body = at(1);
    for (unsigned i = 0; i < arms.size(); ++i) {
        const auto& arm = arms[i];
        auto item = atomValue(constructorName(arm));
        if (arm->kind == K::Product) {
            auto* selected = b.CreateICmpEQ(tag, b.getInt32(i));
            if (!argument)
                selected = b.CreateAnd(live, selected);
            auto tuple = readImage(image.fields[i], body, selected, loc, source);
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

// Only a successful status or a live constructor can supply a payload.
// All other paths supply inert bits, without reading their storage.
void Emitter::mergeGuarded(Value& value, Block* before, Block* loaded) {
    auto merge = [&](V*& data) {
        if (!data || llvm::isa<llvm::Constant>(data))
            return;
        auto* phi = b.CreatePHI(data->getType(), 2, "result.payload");
        phi->addIncoming(data, loaded);
        phi->addIncoming(llvm::Constant::getNullValue(data->getType()), before);
        data = phi;
    };
    merge(value.data);
    merge(value.length);
    for (auto& field : value.fields)
        mergeGuarded(field, before, loaded);
}

// Entry arguments have already been decoded and validated. Carry their
// logical columns into the loop, keeping the original address separately
// for synchronous forwarding. A later iteration never re-reads the host.
Value Emitter::loopImage(Value value, llvm::PHINode* address) {
    llvm::IRBuilder<> builder(head, head->getFirstInsertionPt());
    auto enter = [&](auto&& self, Value& item) -> void {
        if (item.data && !llvm::isa<llvm::Constant>(item.data)) {
            auto* phi = builder.CreatePHI(item.data->getType(), 2, "image.field");
            phi->addIncoming(item.data, address->getIncomingBlock(0));
            item.data = phi;
        }
        for (auto& field : item.fields)
            self(self, field);
    };
    enter(enter, value);
    value.physical = address;
    return value;
}

void Emitter::completeLoopImage(const Value& input, const NativeImage& image, const Loc& loc) {
    auto* address = llvm::cast<llvm::PHINode>(input.physical);
    for (unsigned edge = 1; edge < address->getNumIncomingValues(); ++edge) {
        llvm::IRBuilderBase::InsertPointGuard saved(b);
        auto* block = address->getIncomingBlock(edge);
        b.SetInsertPoint(block->getTerminator());
        // arguments() prepares every backedge in fresh, fully initialized
        // storage. Decode it before the jump without adding any CFG edges.
        auto next = readImage(image, address->getIncomingValue(edge), b.getTrue(), loc,
                              ImageSource::Prepared);
        auto connect = [&](auto&& self, const Value& old, const Value& incoming) -> void {
            if (old.kind != incoming.kind || old.fields.size() != incoming.fields.size())
                reject(loc, "inconsistent aggregate loop input");
            if (old.data != incoming.data) {
                auto* phi = llvm::dyn_cast_or_null<llvm::PHINode>(old.data);
                if (!phi || phi->getParent() != head || !incoming.data ||
                    phi->getType() != incoming.data->getType())
                    reject(loc, "inconsistent aggregate loop column");
                phi->addIncoming(incoming.data, block);
            }
            for (size_t i = 0; i < old.fields.size(); ++i)
                self(self, old.fields[i], incoming.fields[i]);
        };
        connect(connect, input, next);
    }
}
} // namespace ebi::aot
