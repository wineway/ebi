#include "../runtime/ebi_runtime.h"
#ifdef EBI_WITH_GC
#include "../runtime/ebi_views.h"
#endif
#include "ebi/contracts.hpp"
#include "ebi/flow.hpp"
#include "ebi/heap.hpp"
#include "emitter.hpp"

#include <llvm/Support/SaveAndRestore.h>

#include <algorithm>
#include <array>

namespace ebi::aot {

bool needsStack(const RuntimeProgram& program) {
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            if (fn.requirements.contains("stack"))
                return true;
    return false;
}

bool mayParkHere(const RuntimeFunction& fn) {
    return fn.flow && std::ranges::any_of(fn.flow->points, [](const auto& point) {
               return point.step == Step::Receive || point.step == Step::Yield;
           });
}

bool needsMailbox(const RuntimeProgram& program) {
    if (program.sendsMessages || needsProcesses(program))
        return true;
    return std::ranges::any_of(program.modules, [](const auto& module) {
        return std::ranges::any_of(module.functions, mayParkHere);
    });
}

bool needsContext(const RuntimeProgram& program) {
    if (program.needsMemory || needsStack(program) || needsMailbox(program))
        return true;
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            if (resourceType(fn.output) || std::ranges::any_of(fn.inputs, resourceType))
                return true;
    return false;
}

bool runtimeSymbol(llvm::StringRef name) {
    static constexpr std::array symbols{
#ifdef EBI_WITH_GC
        "ebi_rt_v1_view_create",
        "ebi_rt_v1_view_info",
        "ebi_rt_v1_view_write_to_buffer",
        "ebi_rt_v1_view_drop",
#endif
        "ebi_rt_v1_alloc",         "ebi_rt_v1_read",           "ebi_rt_v1_write",
        "ebi_rt_v1_alloc_uninit",  "ebi_rt_v1_arena_alloc_uninit", "ebi_rt_v1_require_initialized",
        "ebi_rt_v1_check_range",   "ebi_rt_v1_load_u8",
        "ebi_rt_v1_copy",          "ebi_rt_v1_free",           "ebi_rt_v1_drop",
        "ebi_rt_v1_freeze",        "ebi_rt_v1_release_binary", "ebi_rt_v1_arena_open",
        "ebi_rt_v1_arena_alloc",   "ebi_rt_v1_arena_close",    "ebi_rt_v1_stack_push",
        "ebi_rt_v1_stack_pop",     "ebi_rt_v1_sync_enter",     "ebi_rt_v1_sync_leave",
        "ebi_rt_v1_stack_read",    "ebi_rt_v1_stack_write",    "ebi_rt_v1_stack_copy",
        "ebi_rt_v1_process_enter", "ebi_rt_v1_process_leave",  "ebi_rt_v1_receive_frame",
        "ebi_rt_v1_invoke_frame",  "ebi_rt_v1_yield_frame",    "ebi_rt_v1_cell_alloc",
        "ebi_rt_v1_frame_cursor",  "ebi_rt_v1_frame_grow",     "ebi_rt_v1_frame_shrink",
        "ebi_rt_v1_cell_load",     "ebi_rt_v1_cell_store",     "ebi_rt_v1_cell_take",
        "ebi_rt_v1_cell_free",     "ebi_rt_v1_send_atom",   "ebi_rt_v1_self_pid",
        "ebi_rt_v1_spawn",         "ebi_rt_v1_send_pid"};
    return std::ranges::any_of(symbols, [&](const auto* symbol) { return name == symbol; });
}

bool Emitter::buffer(const Ty& type) {
    return type->kind == K::Name && type->name == "buffer" &&
           (type->module == "ebi_mem" || type->module == "ebi");
}
bool Emitter::handle(const Ty& type) {
    return buffer(type) || heapCell(type);
}
bool Emitter::takes(const Ty& raw) {
    return modeType(raw) && raw->name == "unique" && handle(base(raw));
}

V* Emitter::runtimeCall(llvm::StringRef name, llvm::ArrayRef<V*> args) {
    auto symbol = ("ebi_rt_v1_" + name).str();
    if (!runtimeContext || !runtimeSymbol(symbol))
        reject(current->source.loc, "missing native resource binding for " + symbol);
    std::vector<T*> params;
    for (auto* arg : args)
        params.push_back(arg->getType());
    T* result = name == "release_binary" ? b.getVoidTy() : static_cast<T*>(b.getInt32Ty());
    auto* type = llvm::FunctionType::get(result, params, false);
    auto target = output.getOrInsertFunction(symbol, type);
    return b.CreateCall(target, args);
}

// Internal reservations and suspension records have no user-visible
// allocation result. Translate their failures to the controlled entry ABI.
V* Emitter::processError(V* status) {
    auto* systemLimit = b.CreateICmpEQ(status, b.getInt32(EBI_RT_SYSTEM_LIMIT));
    auto* noMemory = b.CreateICmpEQ(status, b.getInt32(EBI_RT_ENOMEM));
    auto* limit = b.CreateOr(systemLimit, noMemory);
    auto* error = b.CreateSelect(b.CreateICmpEQ(status, b.getInt32(EBI_RT_CLOSED)),
                                 b.getInt32(Closed), b.getInt32(ResourceTrap));
    error = b.CreateSelect(b.CreateICmpEQ(status, b.getInt32(EBI_RT_NOT_OWNER)),
                           b.getInt32(NotOwner), error);
    return b.CreateSelect(limit, b.getInt32(SystemLimit), error);
}

V* Emitter::processStatus(V* status) {
    // Emit the success test before the error mapping on every host compiler.
    auto* success = b.CreateIsNull(status);
    auto* error = processError(status);
    return b.CreateSelect(success, b.getInt32(Success), error);
}

void Emitter::acquire(const Value& value, V* acquired, V* slot, const RuntimeExpr* site) {
    if (value.kind == Value::Buffer || value.kind == Value::Cell || value.kind == Value::Bytes ||
        value.kind == Value::Arena || value.kind == Value::ByteRoot) {
        // Only a binary's destructor uses its storage slot. Handles are
        // dropped by identity, which stays valid across a selection even
        // when the original producer's output slot no longer dominates it.
        owners.push_back({value.kind, value.data, acquired,
                          value.kind == Value::Bytes ? slot : nullptr, afterScopes.size()});
        if (value.kind == Value::Cell || value.kind == Value::Buffer) {
            acquisitions.push_back(
                {site ? site->loc : current->source.loc, site ? site->valueId : 0});
            owners.back().origin = acquisitions.size();
        }
    }
}

void Emitter::release(const Owner& acquisition) {
    auto* condition = llvm::dyn_cast<llvm::ConstantInt>(acquisition.acquired);
    auto* after = condition && condition->isOne() ? nullptr : block("drop.done");
    if (after)
        branch(acquisition.acquired, after);
    if (acquisition.kind == Value::StackSlot)
        runtimeCall("stack_pop", {runtimeContext, acquisition.identity});
    else if (acquisition.kind == Value::ByteRoot)
        runtimeCall("view_drop", {runtimeContext, acquisition.identity});
    else if (acquisition.kind == Value::Bytes)
        runtimeCall("release_binary", {acquisition.slot});
    else if (acquisition.kind == Value::Arena)
        runtimeCall("arena_close", {runtimeContext, acquisition.identity});
    else
        runtimeCall("drop", {runtimeContext, acquisition.identity});
    if (after) {
        b.CreateBr(after);
        b.SetInsertPoint(after);
    }
}

void Emitter::unwind() {
    for (auto it = owners.rbegin(); it != owners.rend(); ++it)
        release(*it);
}

void Emitter::releaseLocals(size_t first, const Value& result) {
    for (size_t i = owners.size(); i; --i) {
        const auto& held = owners[i - 1];
        if (held.origin <= first)
            continue;
        auto carries = [&](this auto&& self, const Value& value) -> bool {
            if ((value.kind == Value::Cell || value.kind == Value::Buffer) &&
                held.names(value.data))
                return true;
            return std::ranges::any_of(value.fields, self);
        };
        if (carries(result))
            continue;
        release(held);
        owners.erase(owners.begin() + i - 1);
    }
}

// Branch-local cleanup preserves the original failure and the successful
// path's compile-time ownership map.
void Emitter::stop(V* status) {
    // A handler or finalizer reached from a guard runs in its own context.
    llvm::SaveAndRestore guard(inGuard, false);
    if (!afterScopes.empty())
        return completeScope(nullptr, status, current->source.loc);
    unwind();
    returnStatus(status);
}
void Emitter::failBlock(Block* failure, V* status) {
    llvm::IRBuilderBase::InsertPointGuard saved(b);
    b.SetInsertPoint(failure);
    stop(status);
}

void Emitter::discard(const RuntimeNode& term, const Value& result) {
    if (!contextual || !activeContract())
        return;
    const auto& plans = activeContract()->cleanups;
    auto it = plans.find(term->valueId);
    if (it == plans.end())
        return;
    std::set<V*> dropping;
    for (const auto& cleanup : it->second) {
        if (!cleanup.immediate || cleanup.exceptionOnly)
            continue;
        const auto* actual = &result;
        for (const auto& part : cleanup.path) {
            if (actual->kind == Value::Result && part.field == 1 && part.tag == "ok" &&
                !actual->fields.empty())
                actual = &actual->fields.front();
            else if (actual->kind == Value::Aggregate && part.arity == actual->fields.size())
                actual = &actual->fields.at(part.field);
            else
                reject(term->loc, "unsupported immediate resource projection");
        }
        if (actual->kind == Value::Callback && (actual->closure || actual->callbackChoice())) {
            auto collect = [&](this auto&& self, const Value& value) -> void {
                if (value.kind == Value::Callback)
                    for (const auto& field : value.fields)
                        self(field);
                else
                    dropping.insert(value.data);
            };
            collect(*actual);
            continue;
        }
        if ((actual->kind != Value::Buffer && actual->kind != Value::Cell) ||
            std::ranges::none_of(owners, [&](const auto& o) { return o.names(actual->data); }))
            reject(term->loc, "unsupported immediate resource projection");
        dropping.insert(actual->data);
    }
    for (size_t i = owners.size(); i && !dropping.empty(); --i) {
        const auto& held = owners[i - 1];
        if (std::ranges::any_of(dropping, [&](auto* data) { return held.names(data); })) {
            release(held);
            owners.erase(owners.begin() + i - 1);
        }
    }
}

Value Emitter::bytes(const RuntimeNode& node) {
    if (!contextual && (!specialization.tupleScope || node->gc))
        reject(node->loc, "binary data requires the resource ABI");
    std::string data;
    for (auto& field : node->args) {
        if (field->op != Op::Segment || field->args.size() != 1 || !field->text.empty() ||
            field->args.front()->op != Op::Int)
            reject(field->loc, "only literal byte segments are supported");
        mpz_class byte(field->args.front()->text);
        if (byte < 0 || byte > 255)
            reject(field->loc, "expected a byte literal");
        data.push_back(static_cast<char>(byte.get_ui()));
    }
    auto* ptr = b.CreateGlobalString(data, "binary");
    auto* count = b.getInt64(data.size());
    if (!node->gc) {
        Value literal{Value::Bytes, ptr, false, count, node->type};
        literal.literalBytes = true;
        return literal;
    }
    // The constant supplies the initializer only. No address of the literal
    // or the movable payload becomes part of the value or its continuation.
    auto* slot = temporary(b.getInt64Ty());
    auto* status = runtimeCall("view_create", {slot, runtimeContext, ptr, count});
    propagate(processStatus(status), false);
    Value root{Value::ByteRoot, b.CreateLoad(b.getInt64Ty(), slot), false, nullptr, node->type};
    acquire(root, b.getTrue());
    operations.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                            {"source", node->gc->str()},
                                            {"constructor", node->loc.str()},
                                            {"value_id", node->valueId},
                                            {"operation", "gc:hint/1"},
                                            {"runtime", "ebi_rt_v1_view_create"},
                                            {"payload_bytes", data.size()}});
    return root;
}

Value Emitter::byteRootSize(const Value& value) {
#ifdef EBI_WITH_GC
    static_assert(sizeof(ebi_rt_view_info) == 32 && offsetof(ebi_rt_view_info, size) == 16);
#endif
    auto* word = b.getInt64Ty();
    auto* info = llvm::StructType::get(context, {word, word, word, word});
    auto* slot = temporary(info);
    auto* status = runtimeCall("view_info", {slot, runtimeContext, value.data});
    resourceStatus(status, false);
    return {Value::Int, b.CreateLoad(word, b.CreateStructGEP(info, slot, 2))};
}

V* Emitter::resourceStatus(V* raw, bool alloc, bool bounds, bool regional) {
    V* status = b.getInt32(AbiMismatch);
    auto mapStatus = [&](unsigned from, unsigned to) {
        status = b.CreateSelect(b.CreateICmpEQ(raw, b.getInt32(from)), b.getInt32(to), status);
    };
    mapStatus(EBI_RT_OK, Success);
    mapStatus(EBI_RT_ENOMEM, alloc ? atomId("enomem") : OutOfMemory);
    mapStatus(EBI_RT_SYSTEM_LIMIT, alloc && !regional ? atomId("system_limit") : SystemLimit);
    mapStatus(EBI_RT_BOUNDS, bounds ? atomId("bounds") : BadArgument);
    mapStatus(EBI_RT_BADARG, BadArgument);
    mapStatus(EBI_RT_NOT_OWNER, NotOwner);
    mapStatus(EBI_RT_CLOSED, Closed);
    mapStatus(EBI_RT_TRAP, ResourceTrap);
    propagate(status, alloc || bounds, /*runtimeOnly=*/true);
    return status;
}

Value Emitter::memory(const RuntimeNode& node, const Values& args) {
    const auto& loc = node->loc;
    const auto& name = node->text;
    if (!runtimeContext || inGuard)
        reject(loc, "native resource operation outside its context");
    auto argument = [&](size_t index, Value::Kind kind) -> const Value& {
        if (index >= args.size() || args[index].kind != kind)
            reject(loc, "invalid native argument to ebi_mem:" + name);
        return args[index];
    };
    V* valid = b.getTrue();
    auto integer = [&](size_t index) {
        const auto& n = argument(index, Value::Int);
        valid = b.CreateAnd(valid, fits(n, range(0, mpz_class("18446744073709551615")), loc));
        return extend(n, 64);
    };
    const bool opening = name == "__arena" && args.size() == 1;
    const bool allocate = name == "alloc" || name == "alloc_uninit";
    const bool regional = allocate && args.size() == 2;
    const bool alloc = opening || allocate;
    const bool snapshot = name == "read" || name == "freeze";
    const bool bounds = name == "read" || name == "write" || name == "copy";
    const bool stacked = std::ranges::any_of(
        args, [](const Value& value) { return value.kind == Value::StackBuffer; });
    const bool fromRoot = name == "write" && args.size() == 3 && args[2].kind == Value::ByteRoot;
    if (fromRoot && stacked)
        fail(loc, "E_TARGET_CAPABILITY: writing a byte heap value requires a heap or arena buffer");
    // A stack slot is a borrowed address, never a handle. Both sides of a
    // copy must use the same ABI, and a stack buffer has no individual release.
    if (stacked && (!bounds || args.front().kind != Value::StackBuffer ||
                    (name == "copy" && (args.size() != 5 || args[2].kind != Value::StackBuffer))))
        reject(loc, "stack buffers require read, write or a copy between two stack buffers");
    auto bufferKind = stacked ? Value::StackBuffer : Value::Buffer;
    auto payload = snapshot ? ty(K::Binary) : ty(K::Name, "buffer", {}, "ebi_mem");
    T* repr{};
    V* slot{};
    std::vector<V*> operands;
    if (alloc || snapshot) {
        repr = storage(payload, loc);
        slot = temporary(repr);
        operands.push_back(slot);
    }
    operands.push_back(runtimeContext);
    if (alloc) {
        if (regional) {
            operands.push_back(argument(0, Value::Arena).data);
            operands.push_back(integer(1));
        } else {
            operands.push_back(integer(0));
        }
    } else {
        auto& buffer = argument(0, bufferKind);
        operands.push_back(buffer.data);
        if (name == "free" || name == "freeze") {
            // The operation accepts ownership before constructing the result.
            // In particular a freezing trap cannot return the handle.
            operands.back() = transfer(buffer, loc, operands.back(), "ebi_rt_v1_" + name,
                                       operands.size() - 1, node->args[0]->valueId);
        } else if (name == "write" || name == "read") {
            operands.push_back(integer(1));
            if (fromRoot)
                operands.push_back(args[2].data);
            else if (name == "write") {
                auto& data = argument(2, Value::Bytes);
                operands.push_back(data.data);
                operands.push_back(data.length);
            } else
                operands.push_back(integer(2));
        } else if (name == "copy") {
            operands.push_back(integer(1));
            operands.push_back(argument(2, bufferKind).data);
            operands.push_back(integer(3));
            operands.push_back(integer(4));
        } else
            reject(loc, "unsupported native operation ebi_mem:" + name);
    }

    // Never truncate an invalid count into an actual runtime call.
    auto* before = b.GetInsertBlock();
    auto* invoke = block("resource.call");
    auto* after = block("resource.result");
    b.CreateCondBr(valid, invoke, after);
    b.SetInsertPoint(invoke);
    auto operation = opening    ? "arena_open"
                     : regional ? "arena_" + name
                     : fromRoot ? "view_write_to_buffer"
                     : stacked  ? "stack_" + name
                                : name;
    auto* invoked = runtimeCall(operation, operands);
    b.CreateBr(after);
    b.SetInsertPoint(after);
    auto* raw = b.CreatePHI(b.getInt32Ty(), 2);
    raw->addIncoming(b.getInt32(regional ? EBI_RT_ENOMEM
                                : alloc  ? EBI_RT_SYSTEM_LIMIT
                                         : EBI_RT_BOUNDS),
                     before);
    raw->addIncoming(invoked, invoke);
    auto* status = resourceStatus(raw, alloc, bounds, regional);

    if (name == "free")
        return atomValue("ok");
    if (!slot)
        return {Value::Command, status};
    auto [value, success] = readPayload(payload, repr, slot, alloc || bounds ? status : nullptr, loc);
    if (opening)
        value.kind = Value::Arena;
    // An arena owns its children collectively. No per-child destructor.
    if (!regional)
        acquire(value, success, slot, node.get());
    return name == "freeze" ? value : Value::ok(status, value);
}
} // namespace ebi::aot
