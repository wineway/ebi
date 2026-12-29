#include "continuation.hpp"

#include <algorithm>

namespace ebi::aot {
namespace {
// A named function and a closure over constants have no runtime state
// to reload. A closure containing SSA values from the old function cannot
// be used in a new segment without a separate capture layout.
bool staticValue(const Value& value) {
    for (auto* part : {value.data, value.length, value.offset, value.physical})
        if (part && !llvm::isa<llvm::Constant>(part))
            return false;
    if (value.closure)
        for (const auto& [_, capture] : value.closure->captures)
            if (!staticValue(capture))
                return false;
    return std::ranges::all_of(value.fields, staticValue);
}
} // namespace

void Emitter::Continuation::add(V* value) {
    if (!value || value == forwarded || llvm::isa<llvm::Constant>(value))
        return;
    if (index.try_emplace(value, values.size()).second) {
        values.push_back(value);
        emitter.resident->reserve(value);
    }
}

size_t Emitter::Continuation::afterDepth() const {
    // Compiler-only binds do not extend the source handler depth.
    return std::ranges::count_if(scopes, [](const AfterScope& scope) { return !scope.next; });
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
    if (!outer.resident)
        reject(loc, "missing resident layout for a suspending operation");
    state = outer.resident->base(outer.current->function);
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
        if (value.kind == Value::Callback && !staticValue(value))
            reject(loc, "cannot preserve a dynamic callback capture across " + boundary);
        if (value.kind == Value::DeferredSequence)
            reject(loc, "cannot preserve a deferred sequence across " + boundary);
        if (value.kind == Value::BufferView)
            reject(loc, "cannot retain a buffer-backed slice across " + boundary);
        if (auto* view = outer.resident->projection(value)) {
            outer.resident->reserveImage(view->image);
            imageViews[view->image].insert(view->offset);
            return;
        }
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
    for (const auto& [id, value] : env.names) {
        if (!live->contains({LogicalRef::Binding, id}))
            continue;
        preserve(preserve, value);
        bindings.names.emplace(id, value);
        kept.push_back(id);
    }
    for (auto& scope : scopes) {
        // Neither the previous segment's blocks nor their incoming values
        // belong to this callback. Only lexical state survives a wait.
        scope.join.reset();
        scope.catchBlocks.clear();
        std::erase_if(scope.bindings.names, [&](const auto& binding) {
            return !live->contains({LogicalRef::Binding, binding.first});
        });
        for (const auto& [_, value] : scope.bindings.names)
            preserve(preserve, value);
        for (const auto& [_, value] : scope.bindings.evaluated)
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
        for (auto* alias : release.aliases)
            add(alias);
        add(release.acquired);
    }
}

V* Emitter::Continuation::schedule(llvm::StringRef name, llvm::ArrayRef<V*> inputs,
                                   llvm::ArrayRef<V*> callbacks) {
    llvm::SmallVector<V*> args(inputs);
    args.push_back(state);
    const unsigned sizeIndex = args.size();
    args.push_back(emitter.b.getInt64(0));
    args.append(callbacks.begin(), callbacks.end());
    auto* call = llvm::cast<llvm::CallInst>(emitter.runtimeCall(name, args));
    emitter.resident->registrations.emplace_back(call, sizeIndex);
    return call;
}

llvm::json::Object Emitter::Continuation::report(llvm::json::Object info) {
    info["bindings"] = std::move(kept);
    const auto& layout = emitter.output.getDataLayout();
    llvm::json::Array slots;
    uint64_t bytes = 0;
    for (auto* value : values) {
        slots.push_back(emitter.resident->offsets.at(value));
        bytes += layout.getTypeAllocSize(value->getType()).getFixedValue();
    }
    if (!imageViews.empty()) {
        llvm::json::Array images;
        for (const auto& [id, views] : imageViews) {
            const auto& image = emitter.resident->images.at(id);
            llvm::json::Array positions;
            for (auto offset : views)
                positions.push_back(offset);
            images.push_back(llvm::json::Object{{"value_id", image.source},
                                                {"offset", image.offset},
                                                {"bytes", image.bytes},
                                                {"alignment", image.storage->getAlign().value()},
                                                {"views", std::move(positions)}});
            bytes += image.bytes;
        }
        info["snapshot_images"] = std::move(images);
    }
    info["slot_offsets"] = std::move(slots);
    info["live_bytes"] = bytes;
    info["saved_bytes"] = 0;
    info["state_storage"] = "process-stack";
    info["cleanup_count"] = emitter.owners.size();
    // A cleanup-only root needs its actual offset in the shared activation.
    llvm::json::Array offsets;
    for (const auto& held : emitter.owners) {
        if (held.kind != Value::ByteRoot)
            continue;
        auto it = index.find(held.identity);
        if (it == index.end() || !held.identity->getType()->isIntegerTy(64))
            reject(loc, "cannot save a byte heap root in the continuation");
        offsets.push_back(emitter.resident->offsets.at(held.identity));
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
        actual.push_back(emitter.resident->reload(builder, fn->getArg(2), arg));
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
    for (auto*& value : values)
        value = emitter.resident->reload(builder, fn->getArg(2), value);
    for (auto& release : emitter.owners) {
        release.identity = get(release.identity);
        for (auto*& alias : release.aliases)
            alias = get(alias);
        release.acquired = get(release.acquired);
        release.slot = nullptr;
    }
    std::map<V*, V*> addresses;
    auto restore = [&](auto&& self, Value& value) -> void {
        // Only logical fields cross a wait. A private physical operand
        // belongs to the old invocation, even if its layout is unchanged.
        value.physical = nullptr;
        value.imageType.reset();
        if (auto* view = emitter.resident->projection(value)) {
            auto& address = addresses[value.data];
            if (!address)
                address = emitter.resident->project(builder, fn->getArg(2), *view);
            value.data = address;
        } else
            value.data = get(value.data);
        value.length = get(value.length);
        if (value.kind == Value::Aggregate && value.data)
            value = emitter.unpack(value.type, value.data, nullptr, loc);
        else
            for (auto& field : value.fields)
                self(self, field);
    };
    for (auto& [_, value] : bindings.names)
        restore(restore, value);
    for (auto& scope : scopes) {
        for (auto& [_, value] : scope.bindings.names)
            restore(restore, value);
        for (auto& [_, value] : scope.bindings.evaluated)
            restore(restore, value);
        if (scope.result)
            restore(restore, *scope.result);
        scope.error = get(scope.error);
    }
    emitter.afterScopes.swap(scopes);
    emit(bindings);
    emitter.finishBinds(0);
    emitter.owners = std::move(priorOwners);
    emitter.afterScopes.swap(scopes);
    emitter.current = caller;
    emitter.runtimeContext = previousContext;
}
} // namespace ebi::aot
