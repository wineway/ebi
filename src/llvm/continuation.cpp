#include "continuation.hpp"

#include <algorithm>

namespace ebi::aot {
void Emitter::Continuation::add(V* value) {
    if (!value || value == forwarded || llvm::isa<llvm::Constant>(value))
        return;
    if (index.try_emplace(value, values.size()).second) {
        values.push_back(value);
        types.push_back(value->getType());
    }
}

V* Emitter::Continuation::get(V* value) const {
    if (!value || llvm::isa<llvm::Constant>(value))
        return value;
    if (value == forwarded)
        return emitter.current->function->getArg(0);
    return values.at(index.at(value));
}

Emitter::Continuation::Continuation(Emitter& outer, const RuntimeNode& node, const Env& env)
    : emitter(outer), loc(node->loc), scopes(outer.afterScopes) {
    auto& flow = *outer.current->source.flow;
    if (outer.current->callerSlot())
        forwarded = outer.current->function->getArg(0);
    auto kind = node->op == Op::Receive ? Step::Receive
                : node->yields()        ? Step::Yield
                                        : Step::Evaluate;
    const LogicalRefs* live{};
    for (const auto& [point, refs] : flow.live)
        if (flow.points.at(point).step == kind && flow.points.at(point).value == node->valueId)
            live = &refs;
    if (!live)
        reject(loc, "missing liveness for a suspending operation");
    const std::string boundary = node->yields()            ? "erlang:yield/0"
                                 : node->op == Op::Receive ? "receive"
                                                           : "a waiting call";

    auto preserve = [&](auto&& self, const Value& value) -> void {
        if (value.kind == Value::ByteRoot &&
            !std::ranges::any_of(outer.owners, [&](const Owner& owner) {
                return owner.kind == Value::ByteRoot && owner.identity == value.data;
            }))
            reject(loc, "missing registration for a live byte heap root");
        if (value.kind == Value::BufferView)
            reject(loc, "cannot retain a buffer-backed slice across " + boundary);
        if (value.data && value.data != forwarded && value.data->getType()->isPointerTy() &&
            !llvm::isa<llvm::Constant>(value.data)) {
            const auto& held = outer.owners;
            auto it = std::ranges::find(held, value.data, &Owner::identity);
            if (it == held.end() || it->kind != Value::StackSlot)
                reject(loc, "cannot retain a borrowed raw address across " + boundary);
        }
        add(value.data);
        add(value.length);
        // A stable caller-region object is kept in place. Reload fields
        // from the slot instead of copying the entire object into state.
        if (value.kind != Value::Aggregate || !value.data)
            for (const auto& field : value.fields)
                self(self, field);
    };
    for (const auto& [id, value] : env) {
        if (!live->contains({LogicalRef::Binding, id}))
            continue;
        preserve(preserve, value);
        bindings.emplace(id, value);
        kept.push_back(id);
    }
    for (auto& scope : scopes) {
        std::erase_if(scope.bindings, [&](const auto& binding) {
            return !live->contains({LogicalRef::Binding, binding.first});
        });
        for (const auto& [_, value] : scope.bindings)
            preserve(preserve, value);
        if (scope.result)
            preserve(preserve, *scope.result);
        add(scope.error);
    }
    for (const auto& release : outer.owners) {
        if (release.kind == Value::Bytes)
            reject(loc,
                   "cannot retain a binary snapshot's temporary descriptor across " + boundary);
        add(release.identity);
        add(release.acquired);
    }
}

void Emitter::Continuation::pack() {
    auto& builder = emitter.b;
    frame = llvm::StructType::get(emitter.context, types, true);
    bytes = emitter.output.getDataLayout().getTypeAllocSize(frame).getFixedValue();
    state = llvm::ConstantPointerNull::get(builder.getPtrTy());
    if (!bytes)
        return;
    state = emitter.temporary(frame);
    for (unsigned i = 0; i < values.size(); ++i)
        builder.CreateAlignedStore(values[i], builder.CreateStructGEP(frame, state, i),
                                   llvm::Align(1));
}

llvm::json::Object Emitter::Continuation::report(llvm::json::Object info) {
    info["bindings"] = std::move(kept);
    info["saved_bytes"] = bytes;
    info["cleanup_count"] = emitter.owners.size();
    // Cleanup-only roots must survive too. Derive offsets from the actual
    // packed frame, which may also contain unaligned scalars and stack slots.
    llvm::json::Array offsets;
    for (const auto& held : emitter.owners) {
        if (held.kind != Value::ByteRoot)
            continue;
        auto it = index.find(held.identity);
        if (it == index.end() || !types[it->second]->isIntegerTy(64))
            reject(loc, "cannot save a byte heap root in the continuation");
        auto* layout = emitter.output.getDataLayout().getStructLayout(frame);
        offsets.push_back(layout->getElementOffset(it->second).getFixedValue());
    }
    if (!offsets.empty())
        info["byte_root_offsets"] = std::move(offsets);
    return info;
}

llvm::Function* Emitter::Continuation::callback(const RuntimeNode& node, llvm::StringRef suffix,
                                                llvm::ArrayRef<T*> inputs) const {
    auto* signature = llvm::FunctionType::get(emitter.b.getInt32Ty(), inputs, false);
    auto* fn = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage,
                                      emitter.current->function->getName() + suffix +
                                          std::to_string(node->valueId),
                                      emitter.output);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->getArg(0)->setName("out");
    fn->getArg(1)->setName("context");
    fn->getArg(2)->setName("state");
    return fn;
}

void Emitter::Continuation::start(llvm::Function* fn, llvm::Function* callee,
                                  const std::vector<V*>& args) const {
    llvm::IRBuilder<> builder(llvm::BasicBlock::Create(emitter.context, "entry", fn));
    std::vector<V*> actual{fn->getArg(0), fn->getArg(1)};
    for (auto* arg : args) {
        if (llvm::isa<llvm::Constant>(arg)) {
            actual.push_back(arg);
            continue;
        }
        unsigned i = index.at(arg);
        actual.push_back(builder.CreateAlignedLoad(
            types[i], builder.CreateStructGEP(frame, fn->getArg(2), i), llvm::Align(1)));
    }
    builder.CreateRet(builder.CreateCall(callee, actual));
}

void Emitter::Continuation::resume(llvm::Function* fn, const std::function<void(Env&)>& emit) {
    auto& builder = emitter.b;
    auto* caller = emitter.current;
    auto* previousContext = emitter.runtimeContext;
    auto priorOwners = emitter.owners;
    llvm::IRBuilderBase::InsertPointGuard insertion(builder);
    Definition continuation = *caller;
    continuation.function = fn;
    emitter.current = &continuation;
    emitter.runtimeContext = fn->getArg(1);
    builder.SetInsertPoint(emitter.block("entry"));
    for (unsigned i = 0; i < types.size(); ++i)
        values[i] = builder.CreateAlignedLoad(
            types[i], builder.CreateStructGEP(frame, fn->getArg(2), i), llvm::Align(1));
    for (auto& release : emitter.owners) {
        release.identity = get(release.identity);
        release.acquired = get(release.acquired);
        release.slot = nullptr;
    }
    auto restore = [&](auto&& self, Value& value) -> void {
        value.data = get(value.data);
        value.length = get(value.length);
        if (value.kind == Value::Aggregate && value.data)
            value = emitter.unpack(value.type, value.data, nullptr, loc);
        else
            for (auto& field : value.fields)
                self(self, field);
    };
    for (auto& [_, value] : bindings)
        restore(restore, value);
    for (auto& scope : scopes) {
        for (auto& [_, value] : scope.bindings)
            restore(restore, value);
        if (scope.result)
            restore(restore, *scope.result);
        scope.error = get(scope.error);
    }
    emitter.afterScopes.swap(scopes);
    emit(bindings);
    emitter.owners = std::move(priorOwners);
    emitter.afterScopes.swap(scopes);
    emitter.current = caller;
    emitter.runtimeContext = previousContext;
}
} // namespace ebi::aot
