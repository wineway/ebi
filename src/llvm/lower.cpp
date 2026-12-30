#include "continuation.hpp"
#include "ebi/arrays.hpp"
#include "ebi/contracts.hpp"
#include "ebi/heap.hpp"
#include "ebi/layout.hpp"
#include "ebi/updates.hpp"
#include "if_conversion.hpp"
#include "record_reuse_ir.hpp"
#include "resource_specialization.hpp"
#include "wait_callbacks.hpp"

#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <algorithm>
#include <array>

namespace ebi::aot {
bool Emitter::booleanType(const Ty& type) {
    return (type->kind == K::Union && equal(type, boolean())) ||
           (type->kind == K::Literal && (type->name == "true" || type->name == "false"));
}

// Preserve the established status ABI for Result and commands. Other
// closed unions use the private scalar representation when available.
bool statusUnion(const Ty& type) {
    if (type->kind != K::Union)
        return false;
    unsigned successes{};
    bool failure{};
    for (const auto& alt : type->args) {
        if (alt->kind == K::Literal && alt->name == "ok") {
            ++successes;
            continue;
        }
        if (alt->kind != K::Product || record(alt) || alt->args.size() != 2 ||
            alt->args[0]->kind != K::Literal)
            return false;
        if (alt->args[0]->name == "ok")
            ++successes;
        else if (alt->args[0]->name == "error" && subtype(alt->args[1], ty(K::Atom)))
            failure = true;
        else
            return false;
    }
    return successes == 1 && failure;
}

namespace {
bool plainName(const std::string& name) {
    return std::ranges::all_of(name, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_';
    });
}

Ty physicalField(const Ty& type, size_t index) {
    if (type->name.starts_with('#')) {
        if (type->layout && !type->layout->fieldStorage.empty())
            return base(type->layout->fieldStorage.at(index));
        ++index;
    }
    return base(type->args.at(index));
}
} // namespace

std::string symbol(const std::string& module, const Key& key) {
    auto name = "ebi_" + std::to_string(module.size()) + "_" + module + "_" + key.first + "_" +
                std::to_string(key.second);
    return key.first.starts_with("$ebi$") ? "ebi.private." + llvm::toHex(name) : name;
}

void Emitter::reject(const Loc& loc, const std::string& reason) {
    fail(loc, "E_LLVM_UNSUPPORTED: llvm/linux-x86_64 " + reason);
}

Block* Emitter::block(std::string_view name) {
    return Block::Create(context, llvm::StringRef(name), current->function);
}

void Emitter::branch(V* condition, Block* failure, const Value* subject) {
    auto* next = block("pass");
    auto* test = b.CreateCondBr(condition, next, failure);
    if (conditionalInputs && subject)
        decision(*test, *subject);
    b.SetInsertPoint(next);
}

void Emitter::require(V* condition, unsigned status) {
    if (auto* known = llvm::dyn_cast<llvm::ConstantInt>(condition); known && known->isOne())
        return;
    auto* failure = block("reject");
    branch(condition, failure);
    failBlock(failure, b.getInt32(status));
}

void Emitter::propagate(V* status, bool tagged, bool runtimeOnly) {
    auto* success = b.CreateICmpEQ(status, b.getInt32(Success));
    if (tagged) {
        // The runtime adapter produces only mapped nonnegative codes. Keep
        // its audited unsigned comparison. Source calls can also propagate
        // negative exception atoms, which must never be treated as Results.
        auto predicate = runtimeOnly ? llvm::CmpInst::ICMP_UGE : llvm::CmpInst::ICMP_SGE;
        success = b.CreateOr(success, b.CreateICmp(predicate, status, b.getInt32(FirstReason)));
    }
    auto* failure = block("propagate");
    branch(success, failure);
    failBlock(failure, status);
}

llvm::AllocaInst* Emitter::temporary(T* type) {
    auto& entry = current->function->getEntryBlock();
    llvm::IRBuilder<> storageBuilder(&entry, entry.begin());
    return storageBuilder.CreateAlloca(type);
}

unsigned Emitter::atomId(const std::string& name) {
    auto [it, _] = atoms.try_emplace(name, FirstReason + static_cast<unsigned>(atoms.size()));
    return it->second;
}

Value Emitter::atomValue(const std::string& name) {
    Value value = name == "true" || name == "false" ? Value{Value::Bool, b.getInt1(name == "true")}
                                                     : Value{Value::Atom, b.getInt32(atomId(name))};
    value.logical = atom(name);
    return value;
}

bool Emitter::view(const Ty& type) {
    return indexedVector(type) || (type->kind == K::Name && type->module == "ebi" &&
                                   (type->name == "slice" || type->name == "array"));
}

bool record(const Ty& type) {
    return type->kind == K::Product && type->name.starts_with('#');
}

T* Emitter::storage(const Ty& type, const Loc& loc, bool nativeABI) {
    if (processes && type->kind == K::Pid)
        return b.getInt64Ty();
    if (contextual && resourceHandle(type))
        return b.getInt64Ty();
    if (contextual && type->kind == K::Binary)
        return llvm::StructType::get(context, {b.getPtrTy(), b.getInt64Ty()});
    if (integerDomain(type))
        return b.getIntNTy(integerStorage(type, loc).width);
    if (type->kind == K::Float)
        return type->name == "f32" ? b.getFloatTy() : b.getDoubleTy();
    if (numericUnion(type))
        return numericLayout(type, loc).slot;
    if (booleanType(type))
        return b.getInt8Ty();
    if (type->kind == K::Literal || type->kind == K::Atom)
        return b.getInt32Ty();
    if (view(type)) {
        const auto& element = type->args.back();
        if (indexedVector(type))
            vectorExtent(type, loc);
        else if ((!simpleInt(element) && element->kind != K::Float) || element->module != "ebi")
            reject(loc, "requires scalar machine elements, got " + show(type));
        return llvm::StructType::get(context, {b.getPtrTy(), b.getInt64Ty()});
    }
    if (type->kind == K::Product) {
        if (type->layout && (type->layout->alignment ||
                             (type->layout->mode != "native" && type->layout->mode != "c")))
            reject(type->layout->loc, "requires native or C layout");
        // Only private slots may hold atom IDs and booleans in a tuple.
        // Restoring a live tuple after suspension must use the same layout.
        bool privateTuple = !nativeABI && !stackPlans.empty() && !record(type) && !type->layout;
        std::vector<T*> fields;
        for (size_t i = record(type) ? 1 : 0; i < type->args.size(); ++i) {
            auto field = physicalField(type, i - record(type));
            bool immediate = privateTuple && (field->kind == K::Literal || booleanType(field));
            if (!immediate && !simpleInt(field) && field->kind != K::Float)
                reject(loc, "requires scalar aggregate fields, got " + show(type));
            fields.push_back(storage(field, loc));
        }
        return llvm::StructType::get(context, fields);
    }
    reject(loc, "has no controlled ABI for " + show(type));
}

Ty Emitter::resultType(const Ty& type, bool& tagged, const Loc& loc) {
    auto result = scalarDomain(type);
    if (result->kind != K::Union || !statusUnion(result) || result->layout ||
        (!contextual &&
         std::ranges::any_of(result->args, [](const Ty& arm) { return arm->kind == K::Literal; })))
        return result;
    Ty payload;
    for (const auto& alternative : result->args) {
        if (contextual && alternative->kind == K::Literal && alternative->name == "ok" &&
            !payload) {
            payload = alternative;
            continue;
        }
        if (alternative->kind != K::Product || alternative->args.size() != 2 ||
            alternative->args[0]->kind != K::Literal)
            reject(loc, "requires a scalar or {ok, T} | {error, Reason} result");
        const auto& tag = alternative->args[0]->name;
        if (tag == "ok" && !payload)
            payload = scalarDomain(alternative->args[1]);
        else if (tag != "error")
            reject(loc, "unsupported result tag " + tag);
    }
    if (!payload)
        reject(loc, "no successful result case in " + show(type));
    tagged = true;
    return payload;
}

Value Emitter::unpack(const Ty& type, V* scalar, V* length, const Loc& loc) {
    if (processes && type->kind == K::Pid)
        return {Value::Process, scalar, false, nullptr, type};
    if (integerDomain(type)) {
        auto domain = integerStorage(type, loc);
        Value result{Value::Int, scalar, domain.isSigned};
        result.integerFacts = std::move(domain.members);
        return result;
    }
    if (type->kind == K::Float)
        return {Value::Float, scalar};
    if (numericUnion(type)) {
        auto* tag = b.CreateExtractValue(scalar, 1);
        return unpackNumeric(type, tag, b.CreateExtractValue(scalar, 0), loc);
    }
    if (booleanType(type))
        return {Value::Bool, b.CreateTrunc(scalar, b.getInt1Ty())};
    if (type->kind == K::Literal || type->kind == K::Atom)
        return {Value::Atom, scalar};
    if (contextual && resourceHandle(type))
        return {heapCell(type) ? Value::Cell : Value::Buffer, scalar, false, nullptr, type};
    if (view(type) || (contextual && type->kind == K::Binary)) {
        if (!length) {
            length = b.CreateExtractValue(scalar, 1);
            scalar = b.CreateExtractValue(scalar, 0);
        }
        return {type->kind == K::Binary ? Value::Bytes : Value::View, scalar, false, length, type};
    }
    if (type->kind == K::Product) {
        Value aggregate{Value::Aggregate, scalar, false, nullptr, type};
        auto* layout = llvm::cast<llvm::StructType>(storage(type, loc));
        if (record(type))
            aggregate.fields.push_back(atomValue(type->args.front()->name));
        for (unsigned i = 0; i < layout->getNumElements(); ++i) {
            auto* ptr = b.CreateStructGEP(layout, scalar, i);
            auto* field = b.CreateAlignedLoad(layout->getElementType(i), ptr, llvm::Align(1));
            aggregate.fields.push_back(unpack(physicalField(type, i), field, nullptr, loc));
        }
        return aggregate;
    }
    reject(loc, "cannot unpack " + show(type));
}

V* Emitter::pack(const Value& value, const Ty& type, const Loc& loc) {
    if (numericUnion(type)) {
        auto [tag, bits, slot] = encodeNumeric(value, type, loc);
        auto* payload = b.CreateInsertValue(llvm::Constant::getNullValue(slot), bits, 0);
        return b.CreateInsertValue(payload, tag, 1);
    }
    if (value.kind == Value::BufferView)
        reject(loc, "a buffer-backed slice cannot cross a function boundary");
    auto* format = storage(type, loc);
    if (processes && value.kind == Value::Process && type->kind == K::Pid)
        return value.data;
    if (value.kind == Value::Int && integerDomain(type)) {
        require(fitsStorage(value, integerStorage(type, loc), value.integerFacts), IntegerLimit);
        return b.CreateIntCast(value.data, format, value.negative);
    }
    if (value.kind == Value::Float && value.data->getType() == format)
        return value.data;
    if (booleanType(type)) {
        if (value.kind == Value::Bool)
            return b.CreateZExt(value.data, format);
        if (value.kind == Value::Atom) {
            // Status reasons store the identity of the atom. Decode only
            // the two Boolean atoms when materializing a Boolean column.
            auto* yes = b.CreateICmpEQ(value.data, b.getInt32(atomId("true")));
            auto* no = b.CreateICmpEQ(value.data, b.getInt32(atomId("false")));
            require(b.CreateOr(yes, no), BadArgument);
            return b.CreateZExt(yes, format);
        }
    }
    if (value.kind == Value::Atom && (type->kind == K::Literal || type->kind == K::Atom))
        return value.data;
    if (value.kind == Value::Cell && heapCell(type) && equal(value.type, type))
        return value.data;
    if (value.kind == Value::Buffer && resourceBuffer(type))
        return value.data;
    if ((value.kind == Value::View && view(type)) ||
        (value.kind == Value::Bytes && type->kind == K::Binary)) {
        V* data = b.CreateInsertValue(llvm::PoisonValue::get(format), value.data, 0);
        return b.CreateInsertValue(data, value.length, 1);
    }
    reject(loc, "cannot represent a value as " + show(type));
}

// The tag does not identify a declaration across modules. Check identity
// before omitting the tag from either form of native record storage.
void Emitter::checkRecord(const Value& value, const Ty& type, const Loc& loc) {
    if (!value.type || !record(value.type) || !preservesRecords(value.type, type))
        reject(loc, "requires the declared native record " + show(type));
    require(compare("=:=", value.fields.front(), atomValue(type->args.front()->name), loc),
            BadArgument);
}

// Prepare and check all fields before publishing even the first one. A native
// record's tag is implicit and the padding is neither read nor copied.
Emitter::PreparedFields Emitter::prepareFields(const Value& value, const Ty& type, const Loc& loc) {
    if (value.kind != Value::Aggregate || value.fields.size() != type->args.size())
        reject(loc, "invalid flat aggregate result");
    auto* layout = llvm::cast<llvm::StructType>(storage(type, loc));
    if (record(type))
        checkRecord(value, type, loc);
    PreparedFields fields{layout};
    for (unsigned i = 0; i < layout->getNumElements(); ++i)
        fields.values.push_back(pack(value.fields[i + record(type)], physicalField(type, i), loc));
    return fields;
}

llvm::SmallVector<llvm::StoreInst*> Emitter::storeFields(const PreparedFields& fields,
                                                         V* destination,
                                                         const std::set<unsigned>* writes) {
    llvm::SmallVector<llvm::StoreInst*> stores;
    for (unsigned i = 0; i < fields.values.size(); ++i) {
        if (writes && !writes->contains(i))
            continue;
        auto* address = b.CreateStructGEP(fields.layout, destination, i);
        auto* store = b.CreateAlignedStore(fields.values[i], address, llvm::Align(1));
        if (recordTrace)
            stores.push_back(store);
    }
    return stores;
}

V* Emitter::finite(V* value) {
    auto width = value->getType()->isFloatTy() ? 32 : 64;
    auto* bitsValue = b.CreateBitCast(value, b.getIntNTy(width));
    auto* mask = llvm::ConstantInt::get(bitsValue->getType(),
                                        width == 32 ? 0x7f800000ULL : 0x7ff0000000000000ULL);
    return b.CreateICmpNE(b.CreateAnd(bitsValue, mask), mask);
}

void Emitter::scan(const Value& input) {
    auto* before = b.GetInsertBlock();
    auto* loop = block("validate");
    auto* body = block("check.finite");
    auto* exit = block("validated");
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    auto* index = b.CreatePHI(b.getInt64Ty(), 2);
    index->addIncoming(b.getInt64(0), before);
    b.CreateCondBr(b.CreateICmpULT(index, input.length), body, exit);
    b.SetInsertPoint(body);
    auto* cell = storage(input.type->args.back(), current->source.loc);
    auto* address = b.CreateGEP(cell, input.data, index);
    auto* value = b.CreateAlignedLoad(cell, address, llvm::Align(1));
    require(finite(value), Nonfinite);
    index->addIncoming(b.CreateAdd(index, b.getInt64(1)), b.GetInsertBlock());
    b.CreateBr(loop);
    b.SetInsertPoint(exit);
}

void Emitter::validateInputs(const Values& inputs) {
    const auto& fn = current->source;
    // Validate all scalar indices and shared lengths before scanning views.
    validateIndices(inputs);
    for (size_t i = 0; i < inputs.size(); ++i) {
        const auto& value = inputs[i];
        auto type = scalarDomain(fn.inputs[i]);
        if (current->imageInputs.at(i))
            continue; // readImage checked every active field during the initial load.
        if (value.kind == Value::View || value.kind == Value::Bytes) {
            auto* cell =
                value.kind == Value::Bytes ? b.getInt8Ty() : storage(type->args.back(), fn.loc);
            auto size = output.getDataLayout().getTypeAllocSize(cell).getFixedValue();
            require(b.CreateICmpULE(value.length, b.getInt64(INT64_MAX / size)), BadArgument);
            auto* bytes = b.CreateMul(value.length, b.getInt64(size));
            auto* pointer = b.CreatePtrToInt(value.data, b.getInt64Ty());
            auto* present = b.CreateIsNotNull(value.data);
            auto* empty = b.CreateIsNull(value.length);
            require(b.CreateOr(present, empty), BadArgument);
            require(b.CreateICmpULE(bytes, b.CreateNot(pointer)), BadArgument);
        } else if (value.kind == Value::Float)
            require(finite(value.data), Nonfinite);
        else if (value.kind == Value::Int)
            require(fits(value, type, fn.loc), BadArgument);
        else if (type->kind == K::Literal)
            require(compare("=:=", value, atomValue(type->name), fn.loc), BadArgument);
        else if (value.kind == Value::Aggregate) {
            // Physical storage is fixed at declaration. Refinements on every
            // field, including unused fields, still constrain the entry.
            for (size_t j = record(type) ? 1 : 0; j < type->args.size(); ++j) {
                const auto& field = value.fields.at(j);
                if (field.kind == Value::Float)
                    require(finite(field.data), Nonfinite);
                else
                    require(fits(field, base(type->args[j]), fn.loc), BadArgument);
            }
        }
    }
    for (const auto& value : inputs)
        if (value.kind == Value::View && value.type->args.back()->kind == K::Float)
            scan(value);
}

llvm::json::Object Emitter::describe(const Ty& input, const Loc& loc) {
    using namespace llvm::json;
    auto type = scalarDomain(input);
    auto* repr = storage(type, loc, true);
    const auto& data = output.getDataLayout();
    Object info{{"type", show(input)},
                {"bytes", data.getTypeAllocSize(repr).getFixedValue()},
                {"alignment", data.getABITypeAlign(repr).value()}};
    if (integerDomain(type) && type->kind == K::Union) {
        const auto domain = integerStorage(type, loc);
        info["passing"] = "scalar";
        info["bits"] = domain.width;
        info["signed"] = domain.isSigned;
        Array intervals;
        for (const auto& arm : type->args)
            intervals.push_back(show(arm));
        info["domains"] = std::move(intervals);
    } else if (numericUnion(type))
        describeNumeric(info, type, loc);
    else if (type->kind == K::Product) {
        auto* layout = data.getStructLayout(llvm::cast<llvm::StructType>(repr));
        auto contract = solveLayout(type, layoutAbi(program.wordBits), loc);
        if (contract.size != layout->getSizeInBytes().getFixedValue() ||
            contract.alignment != layout->getAlignment().value() ||
            contract.offsets.size() != repr->getStructNumElements())
            reject(loc, "physical aggregate layout differs from its declaration");
        Array offsets, fields;
        for (unsigned i = 0; i < repr->getStructNumElements(); ++i) {
            auto field = layout->getElementOffset(i).getFixedValue();
            if (contract.offsets[i].second != field)
                reject(loc, "physical offset differs for " + contract.offsets[i].first);
            offsets.push_back(field);
            fields.push_back(Object{{"name", contract.offsets[i].first},
                                    {"offset", field},
                                    {"storage", show(physicalField(type, i))},
                                    {"domain", show(type->args[i + record(type)])}});
        }
        info["offsets"] = std::move(offsets);
        info["fields"] = std::move(fields);
        info["stride"] = contract.size.get_ui();
        info["tag"] = record(type) ? type->args.front()->name : "";
        info["passing"] = "pointer";
    } else if (type->kind == K::Binary) {
        info["passing"] = "byte pointer and count";
        info["stride"] = 1;
    } else if (resourceHandle(type)) {
        if (heapCell(type))
            info["cell"] = describeImage(imageLayout(type->args.front(), loc, ImageUse::Cell), loc);
        info["passing"] = "opaque handle";
        info["ownership"] = takes(input) ? "consumed" : "borrowed";
    } else if (view(type)) {
        info["passing"] = "pointer and count";
        info["stride"] = data.getTypeAllocSize(storage(type->args.back(), loc)).getFixedValue();
    } else
        info["passing"] = "scalar";
    return info;
}

void Emitter::declare(const RuntimeModule& module, const RuntimeFunction& function) {
    const auto& loc = function.loc;
    bool checkedProbe = probe && &module == &owner && function.checkedExport;
    bool boundary = (&module == &owner && function.exported) || checkedProbe;
    if (boundary && (contains(function.output, K::Pid) ||
                     std::ranges::any_of(function.inputs,
                                         [](const Ty& type) { return contains(type, K::Pid); })))
        reject(loc, "process identifiers cannot cross a public native boundary");
    bool generated = !function.exported && !checkedProbe && function.instance;
    if (!plainName(module.name) || (!generated && !plainName(function.key.first)))
        reject(loc, "requires identifier names in the controlled ABI");
    if (function.exported) {
        for (auto input : function.inputs) {
            while (modeType(input))
                input = input->args.front();
            if (!requiresIndexEvidence(input, loc))
                continue;
            if (view(input) && !dependent(input->args.back()))
                continue;
            while (input->kind == K::Val)
                input = input->args[1];
            if (input->kind == K::Fin || input->kind == K::Nat || finUnion(input) ||
                simpleInt(input))
                continue;
            fail(input->loc.file.empty() ? loc : input->loc,
                 "E_EXPORT: LLVM cannot validate dependent fields in " + show(input) + " at " +
                     module.name + ":" + label(function.sourceKey));
        }
    }
    auto key = KeyedFunction{module.name, function.key};
    auto* slots = stackPlans.empty() ? nullptr : &stackPlans.at(key);
    bool callerSlot = slots && slots->callerSlot;
    if (callerSlot && boundary)
        reject(loc, "a stack result requires a checked internal caller");
    bool tagged{};
    const bool internal = variantLayouts && !function.exported && !checkedProbe;
    std::optional<VariantLayout> resultLayout;
    if (internal && !callerSlot && !statusUnion(function.output))
        resultLayout = variantLayout(function.output, loc);
    auto payload = callerSlot ? slots->slotType
                   : resultLayout ? function.output
                                  : resultType(function.output, tagged, loc);
    auto aggregate = [&](const Ty& type) {
        if (!variantLayouts && !function.exported && type->kind == K::Union)
            reject(loc, "private tagged layout disabled for " + show(type));
        return imageLayout(type, loc);
    };
    std::optional<NativeImage> resultImage;
    if (!callerSlot && !resultLayout && needsImage(payload))
        resultImage = aggregate(payload);
    if (!callerSlot && view(payload) && (payload->name != "slice" || function.exported))
        reject(loc, "returning a view requires a checked entry and a borrowed slice");
    if (contextual && function.contract) {
        const auto& c = *function.contract;
        static constexpr std::array actions{"acquire", "read", "write", "move", "return", "drop"};
        for (const auto& event : c.events) {
            ownership.push_back(
                llvm::json::Object{{"function", module.name + ":" + label(function.sourceKey)},
                                   {"source", event.loc.str()},
                                   {"value_id", event.valueId},
                                   {"resource_id", event.resource},
                                   {"action", actions.at(unsigned(event.action))},
                                   {"origin", event.source},
                                   {"evidence", "checked source event"}});
        }
        // An unnamed handle returned by an inner call is already held in
        // owners. Every failure in a later operand or entry check unwinds
        // it, and arguments() commits the handoff immediately before entry.
        bool unsupportedOperand = std::ranges::any_of(c.argumentCleanups, [](const auto& entry) {
            // A tagged or tuple argument can carry several owners.
            // Each has an SSA handle and its own acquisition condition.
            return std::ranges::any_of(entry.second, [](const Cleanup& plan) {
                return !plan.existing.empty() || !plan.forwarded.empty() || !plan.binding.empty();
            });
        });
        bool handle = !callerSlot && resourceHandle(payload);
        if (unsupportedOperand || !supportsPublishedOwners(function) ||
            !supportsPendingOwners(function, handle, tagged))
            reject(loc, "nested resource scopes need pending-cleanup support");
        // Named selections retain their acquisitions in the scope's
        // conditional owner list. An immediate discard would also drop
        // the existing alternative unless it can exclude that edge.
        for (const auto& [_, plans] : c.cleanups)
            for (const auto& plan : plans)
                if (plan.immediate && !plan.existing.empty())
                    reject(loc, "conditional ownership requires an alias-aware cleanup");
        if (function.exported &&
            (resourceType(function.output) || std::ranges::any_of(function.inputs, resourceType)))
            reject(loc, "handles require a checked-only entry");
    }
    std::vector<T*> params{b.getPtrTy()};
    if (contextual)
        params.push_back(b.getPtrTy());
    llvm::json::Array args;
    std::vector<std::optional<VariantLayout>> argumentLayouts;
    std::vector<std::optional<NativeImage>> argumentImages;
    for (const auto& raw : function.inputs) {
        auto& image = argumentImages.emplace_back();
        auto type = scalarDomain(raw);
        if (writableSlice(raw)) {
            // Only checked code can construct this descriptor. In particular
            // a hidden probe cannot replace a loan with a host pointer.
            const auto& contract = function.contract;
            auto index = argumentLayouts.size();
            if (function.exported || boundary || !contract ||
                contract->inputs.size() != function.inputs.size() ||
                contract->inputs[index].permission != Permission::Write ||
                !equal(contract->inputs[index].type, raw))
                reject(loc, "an exclusive byte slice requires a checked internal caller");
            if (type->args.size() == 2 && type->args.front()->kind != K::Integer)
                reject(loc, "a writable byte slice requires a concrete or dynamic length");
            argumentLayouts.emplace_back();
            params.insert(params.end(), 3, b.getInt64Ty());
            args.push_back(llvm::json::Object{{"type", show(raw)},
                                              {"bytes", 24},
                                              {"alignment", 8},
                                              {"stride", 1},
                                              {"passing", "opaque handle, byte offset and count"},
                                              {"ownership", "borrow_mut"}});
            continue;
        }
        bool local = !stackPlans.empty() && !boundary && raw->kind == K::Name &&
                     raw->name == "local" && (type->kind == K::Product || view(type));
        if (raw->kind == K::Name && raw != type && raw->name != "borrow" && !local &&
            !(contextual && resourceHandle(type) && (takes(raw) || raw->name == "borrow_mut")))
            reject(loc, "cannot honor " + show(raw) + " in the prototype");
        auto& layout = argumentLayouts.emplace_back();
        if (internal && !local && !modeType(raw))
            layout = variantLayout(type, loc);
        if (layout) {
            params.push_back(layout->storage);
            args.push_back(describeVariant(*layout));
            continue;
        }
        if (!local && needsImage(type)) {
            image = aggregate(type);
            params.push_back(b.getPtrTy());
            auto info = describeImage(*image, loc);
            info["passing"] = "pointer";
            info["stride"] = image->layout.size.get_ui();
            args.push_back(std::move(info));
            continue;
        }
        if (type->kind == K::Atom)
            reject(loc, "has no controlled ABI for atom() inputs");
        auto* physical = storage(type, loc);
        if (numericUnion(type)) {
            params.push_back(b.getInt8Ty());
            params.push_back(physical->getStructElementType(0));
        } else if (view(type) || type->kind == K::Binary) {
            params.push_back(b.getPtrTy());
            params.push_back(b.getInt64Ty());
        } else
            params.push_back(type->kind == K::Product ? b.getPtrTy() : physical);
        args.push_back(local && type->kind == K::Product ? describeStack(type, loc)
                                                         : describe(raw, loc));
    }
    auto name = symbol(module.name, function.key);
    auto* signature = llvm::FunctionType::get(b.getInt32Ty(), params, false);
    auto linkage = boundary ? llvm::Function::ExternalLinkage : llvm::Function::InternalLinkage;
    auto* fn = llvm::Function::Create(signature, linkage, name, output);
    if (!allowInline)
        fn->addFnAttr(llvm::Attribute::NoInline);
    if (checkedProbe)
        fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
    if (function.contract && function.contract->directForward) {
        // Keep a distinct machine-code body to audit, including private
        // functions which the optimizer would otherwise specialize away.
        if (function.exported || !resourceHandle(payload) ||
            !std::ranges::all_of(function.inputs, [](auto& t) { return resourceHandle(base(t)); }))
            reject(loc, "direct handoff verification requires checked handle parameters");
    }
    if (function.contract &&
        (function.contract->directForward ||
         (function.contract->update && function.contract->update->checkedWrite))) {
        fn->addFnAttr(llvm::Attribute::NoInline);
        llvm::appendToCompilerUsed(output, {fn});
    }
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->getArg(0)->setName("out");
    if (contextual)
        fn->getArg(1)->setName("context");
    bool command = tagged && payload->kind == K::Literal && payload->name == "ok" &&
                   std::ranges::any_of(base(function.output)->args, [](const auto& t) {
                       return t->kind == K::Literal && t->name == "ok";
                   });
    auto resultInfo = callerSlot     ? describeStack(payload, loc)
                      : resultLayout ? describeVariant(*resultLayout)
                      : resultImage  ? describeImage(*resultImage, loc)
                                     : describe(payload, loc);
    definitions.emplace(key, Definition{function, fn, payload, tagged, boundary, command, slots, 0,
                                        std::move(argumentLayouts), std::move(resultLayout),
                                        std::move(argumentImages), std::move(resultImage)});
    resultInfo["passing"] = "caller-owned result slot";
    if (callerSlot)
        resultInfo["region"] = "caller stack";
    else if (resourceHandle(payload))
        resultInfo["ownership"] = "transferred";
    if (payload->kind == K::Binary)
        resultInfo["release"] = "ebi_rt_v1_release_binary";
    reports.push_back(
        llvm::json::Object{{"source", loc.str()},
                           {"function", module.name + ":" + label(function.sourceKey)},
                           {"symbol", name},
                           {"visibility", checkedProbe ? "test-hidden"
                                          : boundary   ? "external"
                                                       : "internal"},
                           {"parameters", std::move(args)},
                           {"payload", std::move(resultInfo)},
                           {"tagged", tagged}});
}

void Emitter::define(Definition& definition) {
    current = &definition;
    recordChoice = nullptr;
    sequenceLengths.clear();
    owners.clear();
    auto& fn = definition.source;
    auto* entry = block("entry");
    b.SetInsertPoint(entry);
    auto* func = current->function;
    if (fn.contract && fn.contract->directForward) {
        // Checked-only calls always receive the caller's result slot and
        // validated context. Lower the actual clause and cleanup obligations.
        // An independent audit compares the computed result with the claim.
        runtimeContext = func->getArg(1);
        Values args;
        for (size_t i = 0; i < fn.inputs.size(); ++i) {
            args.push_back(unpack(base(fn.inputs[i]), func->getArg(i + 2), nullptr, fn.loc));
            if (takes(fn.inputs[i]))
                acquire(args.back(), b.getTrue());
        }
        clauses(fn.clauses, args, {});
        owners.clear();
        return;
    }
    require(b.CreateIsNotNull(func->getArg(0)), BadArgument);
    Values inputs;
    unsigned n = 1;
    runtimeContext = contextual ? func->getArg(n++) : nullptr;
    if (runtimeContext)
        require(b.CreateIsNotNull(runtimeContext), BadArgument);
    for (const auto& arg : fn.inputs) {
        auto type = scalarDomain(arg);
        // A private working slot occupies argument zero. It supplies the
        // old fields at the original position in source evaluation order.
        bool fromSlot = definition.slotInput(inputs.size());
        auto* data = fromSlot ? func->getArg(0) : func->getArg(n++);
        if (writableSlice(arg)) {
            auto* offset = func->getArg(n++);
            auto* length = func->getArg(n++);
            inputs.push_back(Value::bufferView(data, offset, length, true));
            continue;
        }
        if (numericUnion(type)) {
            auto* bits = func->getArg(n++);
            inputs.push_back(unpackNumeric(type, data, bits, fn.loc, definition.boundary));
            continue;
        }
        if (const auto& image = definition.imageInputs.at(inputs.size())) {
            require(b.CreateIsNotNull(data), BadArgument);
            // Read all active fields here, before user code, even when
            // the first clause ignores the parameter. Private calls have
            // already validated the prepared image.
            auto source = definition.boundary ? ImageSource::Entry : ImageSource::Argument;
            auto value = readImage(*image, data, b.getTrue(), fn.loc, source);
            value.imageType = image->type;
            inputs.push_back(std::move(value));
            continue;
        }
        if (definition.variantInputs.at(inputs.size())) {
            // The private parameter is decoded from the loop PHI below.
            inputs.push_back({Value::Variant, data});
            continue;
        }
        V* length = (view(type) || type->kind == K::Binary) ? func->getArg(n++) : nullptr;
        if (type->kind == K::Product)
            require(b.CreateIsNotNull(data), BadArgument);
        if (definition.boundary && booleanType(type)) {
            auto* valid = type->kind == K::Literal
                              ? b.CreateICmpEQ(data, b.getInt8(type->name == "true"))
                              : b.CreateICmpULE(data, b.getInt8(1));
            require(valid, BadArgument);
        }
        inputs.push_back(unpack(type, data, length, fn.loc));
        if (conditionalInputs) {
            if (booleanType(type) && func->hasLocalLinkage() && !fn.exported && !fn.checkedExport)
                booleanInputs.emplace(data, inputs.size() - 1);
            // A scalar at the controlled boundary is supplied by the host.
            // For private scalars the optimizer must also prove every caller.
            if (definition.boundary && (booleanType(type) || simpleInt(type)) &&
                data->getType()->isIntegerTy())
                conditionalInputs->note(*data);
            // Only the host and a separately verified writable parameter
            // guarantee a complete initialized object at the call boundary.
            if ((definition.boundary || fromSlot) &&
                (flatIntegerRecord(type) || flatIntegerTuple(type)))
                conditionalInputs->note(*data, llvm::cast<llvm::StructType>(storage(type, fn.loc)));
        }
    }
    if (definition.boundary)
        validateInputs(inputs);

    Resident frame(*this);
    auto proof = reduction();
    llvm::json::Object version{{"symbol", func->getName().str()},
                               {"applied", versionLoops && bool(proof)}};
    if (proof && versionLoops) {
        // Keep candidacy on the checked IR path, independent of JSON reports.
        const auto& array = inputs.at(proof->view);
        // A link-time import drops its private copy. Only the defining
        // translation unit owns that kernel and its feature query.
        if (cpuLimit && proof->lengthBound >= minimumDispatchLength &&
            (!separateUnits || func->getName() == symbol(owner.name, fn.key)))
            if (auto* length = llvm::dyn_cast_or_null<llvm::Argument>(array.length))
                reductionLengths.push_back(length);
        auto* atStart = b.CreateIsNull(inputs.at(proof->index).data);
        auto* zeroSum = b.CreateIsNull(inputs.at(proof->accumulator).data);
        auto* initial = b.CreateAnd(atStart, zeroSum);
        auto* bounded = b.CreateICmpULE(array.length, b.getInt64(proof->lengthBound));
        auto* fallback = block("checked.loop");
        branch(b.CreateAnd(initial, bounded), fallback);
        loop(&*proof, inputs);
        b.SetInsertPoint(fallback);
        version["reason"] = "unsigned reduction from zero, immutable view, unit step";
        version["length_limit"] = proof->lengthBound;
        version["checked_conversion"] = proof->conversion->valueId;
        version["source"] = proof->conversion->loc.str();
        version["fallback"] = "original checked operations";
    } else {
        version["reason"] = versionLoops ? "no verified reduction" : "versioning disabled";
    }
    versions.push_back(std::move(version));
    loop(nullptr, inputs);
    frame.finish(inputs);
}

void Emitter::loop(const Reduction* proof, const Values& initial) {
    active = proof;
    const auto& fn = current->source;
    auto* func = current->function;
    // A loop owns its working storage for the entire invocation. Snapshot
    // the validated fields once, without copying padding or granting write
    // access to the original address, even for overlapping host arguments.
    std::map<unsigned, V*> slots;
    std::optional<unsigned> direct;
    Block *gate{}, *seed{};
    if (!active && current->recordLoop) {
        direct = recordZeroReturn(fn);
        if (direct) {
            gate = b.GetInsertBlock();
            seed = block("loop.seed");
            b.SetInsertPoint(seed);
        }
        for (const auto& [input, _] : current->recordLoop->moves) {
            auto fields = prepareFields(initial.at(input), fn.inputs.at(input), fn.loc);
            auto* slot = temporary(fields.layout);
            slot->setName("loop.slot");
            storeFields(fields, slot);
            slots.emplace(input, slot);
        }
    }
    // Self tail calls jump to PHIs even at -O0. Those calls already carry
    // validated inputs, so they never repeat a whole-view boundary scan.
    auto* before = b.GetInsertBlock();
    head = block(active ? "bounded.loop" : "loop");
    b.CreateBr(head);
    b.SetInsertPoint(head);
    loopArgs.clear();
    sequenceLengths.clear();
    // The final discriminator of an acyclic writer is not a source input.
    const auto end = func->arg_size() - (current->writer != nullptr);
    for (unsigned i = contextual ? 2 : 1; i < end; ++i) {
        auto* phi = b.CreatePHI(func->getArg(i)->getType(), 2);
        phi->addIncoming(slots.contains(i - 1) ? slots.at(i - 1) : func->getArg(i), before);
        loopArgs.push_back(phi);
    }
    Values inputs;
    unsigned n = 0;
    for (const auto& arg : fn.inputs) {
        auto type = scalarDomain(arg);
        // Selected updates are acyclic. The slot stays with the caller
        // and cannot participate in a backedge or a tail handoff.
        if (current->slotInput(inputs.size())) {
            inputs.push_back(initial.at(inputs.size()));
            continue;
        }
        V* data = loopArgs[n++];
        // Use the current iteration's witness, including on a self tail call.
        if (arg->kind == K::Val && integerDomain(type))
            sequenceLengths.emplace(inputs.size(), loopArgs[n - 1]);
        if (writableSlice(arg)) {
            auto* offset = loopArgs[n++];
            auto* length = loopArgs[n++];
            inputs.push_back(Value::bufferView(data, offset, length, true));
            continue;
        }
        if (numericUnion(type)) {
            inputs.push_back(unpackNumeric(type, data, loopArgs[n++], fn.loc));
            continue;
        }
        if (current->imageInputs.at(inputs.size())) {
            inputs.push_back(loopImage(initial.at(inputs.size()), loopArgs[n - 1]));
            continue;
        }
        if (const auto& layout = current->variantInputs.at(inputs.size())) {
            inputs.push_back(unpackVariant(data, *layout, fn.loc));
            continue;
        }
        V* length = (view(type) || type->kind == K::Binary) ? loopArgs[n++] : nullptr;
        if (active && active->index == inputs.size() && data->getType()->getIntegerBitWidth() > 64)
            data = b.CreateTrunc(data, b.getInt64Ty());
        inputs.push_back(unpack(type, data, length, fn.loc));
        if (resourceBuffer(type) && modeType(arg) && (arg->name == "borrow_mut" || takes(arg)))
            inputs.back().writableBytes = true;
    }
    owners.clear();
    for (size_t i = 0; i < inputs.size(); ++i)
        if (takes(fn.inputs[i]))
            acquire(inputs[i], b.getTrue());
    if (direct) {
        dispatchClauses(fn.clauses, inputs, {}, FunctionClause, [&](size_t i, Env& env) {
            const auto& body = fn.clauses[i].body;
            if (!i) {
                // The identity clause reads either the validated argument
                // or the final working slot. Only positive counts seed a
                // slot. Both paths share the ordinary result checks.
                llvm::IRBuilder<> test(gate);
                const auto counter = current->recordLoop->countdown.counter;
                auto* zero = test.CreateIsNull(initial.at(counter).data);
                test.CreateCondBr(zero, b.GetInsertBlock(), seed);
                auto* address = b.CreatePHI(b.getPtrTy(), 2, "loop.result");
                address->addIncoming(initial.at(*direct).data, gate);
                address->addIncoming(inputs.at(*direct).data, head);
                env.names.at(body.front()->binding) = unpack(fn.output, address, nullptr, fn.loc);
            }
            sequence(body, env);
        });
    } else if (!indexedFold(inputs))
        clauses(fn.clauses, inputs, {});
    for (size_t i = 0; i < inputs.size(); ++i)
        if (const auto& image = current->imageInputs.at(i))
            completeLoopImage(inputs[i], *image, fn.loc);
    preserveLoopInputs(inputs);
    if (recordTrace && !loopArgs.empty() && loopArgs.front()->getNumIncomingValues() > 1)
        recordTrace->noteLoop(fn, loopArgs);
    owners.clear();
    active = nullptr;
}

llvm::json::Object Emitter::generate(RecordReuseIR* trace, const RecordReusePlan* selection) {
    recordTrace = trace;
    recordPlan = selection;
    if (recordTrace)
        recordTrace->bind(output);
    collectErrorAtoms();
    if (fuseSequences) {
        for (const auto& chain : sequenceChains(program))
            for (const auto& stage : {chain.map, chain.filter, chain.sum})
                if (!sequencePlans.emplace(stage.get(), chain).second)
                    reject(stage->loc, "overlapping sequence fusion plans");
    }
    if (needsStack(program))
        stackPlans = planStackSlots(program);
    for (auto [module, fn] : planCalls())
        declare(*module, *fn);
    if (recordPlan)
        declareLocalUpdates();
    if (needsMailbox(program))
        findWaiters();
    for (auto& [key, function] : definitions)
        define(function);
    for (auto& [key, function] : localUpdates)
        define(function);
    // Keep independently budgeted array and vector scratch in separate
    // frames. A fused loop with no reserved payload can still be inlined.
    for (const auto& [function, bytes] : sequenceScratch)
        if (bytes)
            function->addFnAttr(llvm::Attribute::NoInline);
    finalizeTailCalls();
    eraseHandoffs();
    for (const auto& read : resultReads)
        auditResultRead(read);
    finishLocalChoices();
    if (conditionalInputs)
        finishDecisions();
    llvm::json::Object reasons;
    for (const auto& [atom, number] : atoms)
        reasons[atom] = number;
    llvm::json::Object errors;
    for (const auto& [atom, status] : errorAtoms)
        errors[atom] = static_cast<int32_t>(status);
    llvm::json::Object report{
        {"schema", 1},
        {"module", owner.name},
        {"entries", std::move(reports)},
        {"variant_options", llvm::json::Object{{"layout", variantLayouts},
                                               {"normalize", normalizeMonads},
                                               {"inline", allowInline}}},
        {"binds", std::move(binds)},
        {"variant_costs", llvm::json::Object{{"reachable_instances", retainedInstances},
                                             {"specialized_calls", specializedCalls},
                                             {"packs", variantPacks},
                                             {"unpacks", variantUnpacks}}},
        {"atoms", std::move(reasons)},
        {"error_atoms", std::move(errors)},
        {"sequence_fusion", fuseSequences},
        {"sequence_loops", std::move(sequenceLoops)},
        {"host_calls", std::move(hostCalls)},
        {"process_group", processes},
        {"process_calls", std::move(processCalls)},
        {"operations", std::move(operations)},
        {"ownership", std::move(ownership)},
        {"handoffs", std::move(handoffReport)},
        {"cells", std::move(cells)},
        {"stack_sites", std::move(stackSites)},
        {"receives", std::move(waits)},
        {"yields", std::move(yields)},
        {"invokes", std::move(invokes)},
        {"loop_versions", std::move(versions)},
        {"status", llvm::json::Object{{"ok", unsigned(Success)},
                                      {"badarith", unsigned(BadArithmetic)},
                                      {"badarg", unsigned(BadArgument)},
                                      {"match", unsigned(NoMatch)},
                                      {"function_clause", unsigned(FunctionClause)},
                                      {"if_clause", unsigned(IfClause)},
                                      {"case_clause", int32_t(CaseClause)},
                                      {"try_clause", int32_t(TryClause)},
                                      {"integer_limit", unsigned(IntegerLimit)},
                                      {"length", unsigned(Length)},
                                      {"nonfinite", unsigned(Nonfinite)},
                                      {"resource_trap", unsigned(ResourceTrap)},
                                      {"not_owner", unsigned(NotOwner)},
                                      {"closed", unsigned(Closed)},
                                      {"abi_mismatch", unsigned(AbiMismatch)},
                                      {"resource_enomem", unsigned(OutOfMemory)},
                                      {"resource_system_limit", unsigned(SystemLimit)},
                                      {"waiting", unsigned(Waiting)}}},
        {"resource_context", contextual},
        {"calling_convention", contextual
                                   ? "i32 status (ptr result, ptr context, ...), System V x86-64"
                                   : "i32 status (ptr result, ...), System V x86-64"},
        {"preconditions",
         contextual
             ? "live caller storage and exclusive V1 context, valid checked handles, nonaliasing "
               "result, nearest-even, gradual underflow"
             : "live caller storage, nonaliasing result, nearest-even, gradual underflow"}};
    if (!reductionLengths.empty())
        report["cpu_dispatch"] = dispatchReductions(output, reductionLengths, *cpuLimit);
    return report;
}

llvm::json::Object translate(const RuntimeProgram& program, const RuntimeModule& owner,
                             llvm::Module& output, bool probe, bool versionLoops,
                             LoweringOptions lowering, const HostInteger* host) {
    if (auto* result = lowering.recordReuse)
        *result = {.analyzeOnly = result->analyzeOnly};
    if (auto specialized = specializeWaitingCallbacks(program)) {
        auto module = std::ranges::find(specialized->modules, owner.name, &RuntimeModule::name);
        if (module == specialized->modules.end())
            throw Error("missing native entry module " + owner.name);
        return Emitter(*specialized, *module, output, probe, versionLoops, lowering, host).generate();
    }
    Emitter emitter(program, owner, output, probe, versionLoops, lowering, host);
    return lowering.recordReuse ? emitter.generateWithReuse(lowering) : emitter.generate();
}
} // namespace ebi::aot
