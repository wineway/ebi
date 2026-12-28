#include "ebi/arrays.hpp"
#include "emitter.hpp"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>

namespace ebi::aot {
namespace {
bool filtered(const Ty& type) {
    return type && type->kind == K::Name && type->module == "ebi_vector" &&
           type->name == "filtered" && type->args.size() == 2;
}

bool numericArray(const Ty& type) {
    return arrayContainer(type) && type->name == "array" && type->args.size() == 2;
}

uint64_t capacity(const Ty& length, const std::optional<SequenceBound>& bound, const Loc& loc) {
    if (!bound && length->kind != K::Integer)
        fail(loc, "E_LLVM_UNSUPPORTED: a numeric sequence requires a fixed capacity or a "
                  "bounded value parameter with the same length index");
    auto count = bound ? bound->capacity : lower(length);
    if (!count || *count < 0 || !count->fits_ulong_p())
        fail(loc, "E_LLVM_RANGE: invalid numeric sequence capacity");
    return count->get_ui();
}
} // namespace

// Share the ordinary Apply path, including capture lookup, failure propagation
// and call restrictions. The callback expression and the data argument have
// already been evaluated. These two local bindings never enter the source IR.
Normal Emitter::sequenceCallback(const RuntimeNode& operation, const Value& fn, Value input) {
    const auto& ref = operation->args.front();
    auto signature = base(ref->type);
    if (fn.kind != Value::Callback || signature->kind != K::Fun || signature->args.size() != 2)
        reject(ref->loc, "expected a unary numeric sequence callback");
    auto use = [&](unsigned id, const Ty& type) {
        auto var = std::make_shared<RuntimeExpr>(Op::Var, ref->loc, "");
        var->binding = id;
        var->type = type;
        return var;
    };
    auto apply = std::make_shared<RuntimeExpr>(Op::Apply, ref->loc, "");
    apply->args = {use(1, ref->type), use(2, signature->args.front())};
    apply->valueId = ref->valueId;
    apply->type = signature->args.back();
    input.logical = signature->args.front();
    Env bindings{{{1, fn}, {2, std::move(input)}}};
    const auto incoming = owners;
    auto value = callback(apply, bindings);
    if (incoming != owners)
        reject(ref->loc, "a sequence callback cannot retain an owner between iterations");
    return value;
}

Value Emitter::numericSequence(const RuntimeNode& node, const Values& args) {
    const auto& loc = node->loc;
    const auto& name = node->text;
    if (inGuard || !node->type || node->stack || node->gc)
        reject(loc, "unsupported sequence construction or guard");
    const bool vector = node->module == "ebi_vector";
    if (vector && (name == "at" || name == "length")) {
        if (args.empty() || args[0].kind != Value::View || !filtered(args[0].type))
            reject(loc, "expected a materialized filter result");
        return collection(node, args);
    }

    const bool map = !vector && name == "map", filter = !vector && name == "filter";
    const bool tuple = !vector && name == "from_tuple", fill = !vector && name == "fill";
    const bool sum = vector && name == "sum";
    if (!(map || filter || tuple || fill || sum) || args.size() != (sum || tuple ? 1u : 2u))
        reject(loc, "unexpected numeric sequence operation");

    const auto planned = sequencePlans.find(node.get());
    const auto* chain = planned == sequencePlans.end() ? nullptr : &planned->second;
    if (chain && !sum) {
        if ((map && node != chain->map) ||
            (filter && (node != chain->filter || args[1].deferred != chain->map.get())) ||
            (!map && !filter))
            reject(loc, "inconsistent sequence producer in fusion plan");
        Value deferred{Value::DeferredSequence};
        deferred.type = node->type;
        deferred.deferred = node.get();
        deferred.fields = args;
        return deferred;
    }

    // The only consumer of a deferred chain is the planned sum. Retain the
    // actual evaluated operands, including the original input's address.
    const Value* input = map || filter ? &args[1] : sum ? &args[0] : nullptr;
    const Value *mapper = nullptr, *predicate = nullptr;
    if (chain) {
        if (node != chain->sum || !input || input->deferred != chain->filter.get() ||
            input->fields.size() != 2 || input->fields[1].deferred != chain->map.get() ||
            input->fields[1].fields.size() != 2)
            reject(loc, "inconsistent sequence consumer in fusion plan");
        predicate = &input->fields[0];
        mapper = &input->fields[1].fields[0];
        input = &input->fields[1].fields[1];
    }
    if (input && (input->kind != Value::View || !input->data || !input->length ||
                  (sum && !chain ? !filtered(input->type) : !numericArray(input->type))))
        reject(loc, "requires an initialized contiguous numeric sequence");

    const auto& layout = sum ? input->type : node->type;
    if (!numericArray(layout) && !filtered(layout))
        reject(loc, "expected a numeric sequence layout");
    const auto& lengthIndex = layout->args.front();
    const auto bound = nativeSequenceBound(lengthIndex, current->source, program.wordBits);
    const auto count = capacity(lengthIndex, bound, loc);
    const auto& element = layout->args.back();
    arrayFormat(element, loc);
    auto* cell = storage(element, loc);
    V* length = b.getInt64(count);
    if (bound) {
        const auto it = sequenceLengths.find(bound->parameter);
        if (!input || specialized() || it == sequenceLengths.end() ||
            it->second->getFunction() != current->function)
            reject(loc, "numeric sequence length is unavailable in this frame");
        // Use the live value from the same signature and iteration, including
        // private calls where the public entry checks do not run.
        const auto& scalar = current->source.inputs[bound->parameter]->args[1];
        require(fits({Value::Int, it->second}, scalar, loc), BadArgument);
        length = b.CreateZExtOrTrunc(it->second, b.getInt64Ty(), "sequence.length");
    }
    if (input) {
        if (!equal(input->type->args.front(), lengthIndex))
            reject(loc, "sequence length index differs from the input");
        // The retained prefix can be shorter than the original array.
        // Every array stage must preserve the exact live length.
        require(sum && !chain ? b.CreateICmpULE(input->length, length)
                              : b.CreateICmpEQ(input->length, length),
                Length);
    }

    V* outputData{};
    uint64_t bytes{};
    if (!sum) {
        const auto stride = output.getDataLayout().getTypeAllocSize(cell).getFixedValue();
        auto& used = sequenceScratch[current->function];
        if (!stride || count > (maxSequenceScratch - used) / stride)
            reject(loc, "numeric sequence temporaries exceed 32768 bytes in one native frame");
        bytes = count * stride;
        used += bytes;
        outputData = temporary(llvm::ArrayType::get(cell, count));
        outputData->setName("sequence." + name + ".data");
    }
    llvm::json::Object report{{"function", current->function->getName().str()},
                              {"operation", chain ? "map-filter-sum" : name},
                              {"source", loc.str()},
                              {"value_id", node->valueId},
                              {"capacity", count},
                              {"scratch_bytes", bytes}};
    if (bound) {
        report["length_index"] = lengthIndex->name;
        report["length_parameter"] = bound->parameter + 1;
    }
    if (chain) {
        report["map_source"] = chain->map->loc.str();
        report["filter_source"] = chain->filter->loc.str();
    }
    sequenceLoops.push_back(std::move(report));

    auto materialized = [&](V* initialized) {
        Value view{Value::View, outputData, false, initialized, layout};
        view.localSequence = true;
        return view;
    };
    auto store = [&](V* index, V* scalar) {
        // As for stack arrays, prevent large scratch initializations and
        // identity maps from becoming calls outside the native ABI.
        b.CreateStore(scalar, b.CreateGEP(cell, outputData, index), bytes >= 64);
    };
    if (tuple) {
        if (args[0].kind != Value::Aggregate || args[0].fields.size() != count)
            reject(loc, "array construction requires the complete tuple");
        for (size_t i = 0; i < count; ++i)
            store(b.getInt64(i), pack(args[0].fields[i], element, loc));
        return materialized(length);
    }

    V* initial{};
    if (fill) {
        require(compare("=:=", args[0], {Value::Int, length}, loc), Length);
        initial = pack(args[1], element, loc);
    }

    const std::string prefix = "sequence." + (chain ? std::string("fused") : name);
    auto* enter = b.GetInsertBlock();
    auto* header = block(prefix + ".head");
    auto* body = block(prefix + ".body");
    auto* exit = block(prefix + ".done");
    b.CreateBr(header);
    b.SetInsertPoint(header);
    auto* index = b.CreatePHI(b.getInt64Ty(), 2, "index");
    index->addIncoming(b.getInt64(0), enter);
    llvm::PHINode* state{};
    if (sum || filter) {
        auto* type = sum ? storage(node->type, loc) : b.getInt64Ty();
        state = b.CreatePHI(type, 2, sum ? "total" : "retained");
        state->addIncoming(llvm::Constant::getNullValue(type), enter);
    }
    auto* extent = input ? input->length : length;
    b.CreateCondBr(b.CreateICmpULT(index, extent), body, exit);
    b.SetInsertPoint(body);

    // A callback may have no normal exit. In that case the loop still
    // has an empty-input edge but no backedge or fabricated payload.
    auto iteration = [&]() {
        V* next{};
        if (fill)
            store(index, initial);
        else {
            const auto& source = input->type->args.back();
            auto* physical = storage(source, loc);
            auto* address = b.CreateGEP(physical, input->data, index);
            auto* scalar = b.CreateAlignedLoad(physical, address, llvm::Align(1));
            auto value = unpack(source, scalar, nullptr, loc);
            if (map) {
                auto result = sequenceCallback(node, args[0], value);
                if (!result)
                    return;
                store(index, pack(*result, element, loc));
            }
            if (chain) {
                const auto& mapped = chain->map->type->args.back();
                auto result = sequenceCallback(chain->map, *mapper, value);
                if (!result)
                    return;
                value = unpack(mapped, pack(*result, mapped, loc), nullptr, loc);
            }

            // A rejected element never advances the initialized prefix. In a
            // fused loop, select zero only for the proven integer reduction.
            if (filter || chain) {
                auto keep = chain ? sequenceCallback(chain->filter, *predicate, value)
                                  : sequenceCallback(node, args[0], value);
                if (!keep)
                    return;
                if (keep->kind != Value::Bool)
                    reject(loc, "expected a Boolean filter predicate");
                if (filter) {
                    auto* append = block("sequence.filter.append");
                    auto* advance = block("sequence.filter.next");
                    b.CreateCondBr(keep->data, append, advance);
                    b.SetInsertPoint(append);
                    store(state, scalar);
                    b.CreateBr(advance);
                    b.SetInsertPoint(advance);
                    next = b.CreateAdd(state, b.CreateZExt(keep->data, b.getInt64Ty()));
                } else {
                    if (value.kind != Value::Int)
                        reject(loc, "sequence fusion requires an integer reduction");
                    value.data =
                        b.CreateSelect(keep->data, value.data,
                                       llvm::Constant::getNullValue(value.data->getType()));
                }
            }
            if (sum) {
                auto accumulator = unpack(node->type, state, nullptr, loc);
                next = pack(arithmetic("+", accumulator, value, loc), node->type, loc);
            }
        }
        auto* from = b.GetInsertBlock();
        index->addIncoming(b.CreateAdd(index, b.getInt64(1)), from);
        if (state)
            state->addIncoming(next, from);
        b.CreateBr(header);
    };
    iteration();
    b.SetInsertPoint(exit);
    if (sum)
        return unpack(node->type, state, nullptr, loc);
    return materialized(filter ? static_cast<V*>(state) : extent);
}
} // namespace ebi::aot
