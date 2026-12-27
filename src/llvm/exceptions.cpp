#include "emitter.hpp"

namespace ebi::aot {
void Emitter::protectedSequence(const RuntimeNode& node, Env& env) {
    const auto& parts = node->args;
    const auto& loc = node->loc;
    if (parts.size() < 2 || parts.size() > 3 || parts[0]->op != Op::Block ||
        parts[1]->op != Op::Catch || !parts[1]->args.empty() || !node->clauses.empty() ||
        (parts.size() == 3 && (parts[2]->op != Op::Block || parts[2]->args.empty())))
        reject(loc, "expected a terminal try without of");
    const auto& handlers = parts[1]->clauses;
    const bool finalizer = parts.size() == 3;
    if (finalizer) {
        const auto& close = parts[2]->args.front();
        if (close->op == Op::Call && close->module == "ebi_mem" && close->text == "__close_arena") {
            // The synthetic finalizer is already an owner on every exit.
            if (!handlers.empty() || parts[2]->args.size() != 1 || close->args.size() != 1 ||
                close->args.front()->op != Op::Var || owners.empty())
                reject(loc, "malformed arena finalizer");
            auto it = env.find(close->args.front()->binding);
            if (it == env.end() || it->second.kind != Value::Arena ||
                owners.back().identity != it->second.data)
                reject(loc, "arena owner differs from its finalizer");
            operations.push_back(
                llvm::json::Object{{"function", current->function->getName().str()},
                                   {"source", close->loc.str()},
                                   {"value_id", close->valueId},
                                   {"operation", "ebi_mem:__close_arena"},
                                   {"path", "success and unwind"}});
            return sequence(parts[0]->args, env);
        }
    }

    // The handler is active only during the protected body. Its normal
    // return, a rethrow and a failure in the handler all run the finalizer.
    if (finalizer) {
        operations.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                                {"source", loc.str()},
                                                {"value_id", node->valueId},
                                                {"operation", "try/after"},
                                                {"path", "preserve pending result or exception"}});
        afterScopes.push_back({parts[2], env});
    }
    if (!handlers.empty()) {
        AfterScope scope;
        scope.bindings = env;
        scope.protectedDepth = owners.size();
        llvm::json::Array reasons;
        for (const auto& arm : handlers) {
            auto unsupported = [&] {
                reject(arm.loc, "catch requires a literal error:system_limit or error:badarith "
                                "without guards or trace bindings");
            };
            if (!arm.guards.empty() || arm.patterns.size() != 1 || arm.patterns[0]->op != Op::Tuple)
                unsupported();
            const auto& fields = arm.patterns[0]->args;
            if (fields.size() != 3 || fields[0]->op != Op::Atom || fields[0]->text != "error" ||
                fields[1]->op != Op::Atom || fields[2]->op != Op::Var || fields[2]->text != "_")
                unsupported();
            const auto& name = fields[1]->text;
            if (name != "system_limit" && name != "badarith")
                unsupported();
            Status status = name == "system_limit" ? SystemLimit : BadArithmetic;
            if (scope.handlers.emplace(status, &arm).second)
                reasons.push_back(name);
        }
        // Stack slots and immutable byte roots cannot be transferred. Other
        // outer owners could have been consumed before the body failed.
        size_t roots{};
        for (const auto& held : owners) {
            if (held.kind == Value::ByteRoot)
                ++roots;
            else if (held.kind != Value::StackSlot)
                reject(loc, "catch cannot restore a transferred outer resource");
        }
        if (current->callerSlot())
            reject(loc, "catch requires a result independent of the caller slot");
        llvm::json::Object operation{{"function", current->function->getName().str()},
                                     {"source", loc.str()},
                                     {"value_id", node->valueId},
                                     {"operation", "try/catch"},
                                     {"reasons", std::move(reasons)},
                                     {"preserved_slots", scope.protectedDepth - roots}};
        if (roots)
            operation["preserved_byte_roots"] = roots;
        operations.push_back(std::move(operation));
        afterScopes.push_back(std::move(scope));
    }
    auto local = env;
    sequence(parts[0]->args, local);
    if (!handlers.empty())
        afterScopes.pop_back();
    if (finalizer)
        afterScopes.pop_back();
}

void Emitter::handleError(AfterScope& scope, V* error) {
    // Restore the original stack top before entering a handler. The result
    // of a partially completed inner call must not consume the handler's quota.
    if (owners.size() < scope.protectedDepth)
        reject(current->source.loc, "a protected outer stack slot or byte root was lost");
    while (owners.size() > scope.protectedDepth) {
        release(owners.back());
        owners.pop_back();
    }

    // Every failure edge in the same segment shares a handler body.
    // A resumed segment gets new blocks and the reloaded bindings.
    auto handler = [&](Status code, const RuntimeClause& clause) {
        auto& arm = scope.catchBlocks[{current->function, code}];
        if (!arm) {
            llvm::IRBuilderBase::InsertPointGuard saved(b);
            auto incoming = owners;
            auto locals = scope.bindings;
            arm = block("catch.arm");
            b.SetInsertPoint(arm);
            sequence(clause.body, locals);
            owners = std::move(incoming);
        }
        return arm;
    };
    if (auto* known = llvm::dyn_cast<llvm::ConstantInt>(error)) {
        for (auto [code, clause] : scope.handlers)
            if (known->equalsInt(code)) {
                b.CreateBr(handler(code, *clause));
                return;
            }
    } else {
        auto* unhandled = block("catch.unhandled");
        auto* dispatch = b.CreateSwitch(error, unhandled, scope.handlers.size());
        for (auto [code, clause] : scope.handlers)
            dispatch->addCase(b.getInt32(code), handler(code, *clause));
        b.SetInsertPoint(unhandled);
    }
    stop(error);
}

void Emitter::completeScope(const Value* result, V* error, const Loc& loc) {
    auto scope = std::move(afterScopes.back());
    afterScopes.pop_back();
    auto incoming = owners;
    if (!scope.handlers.empty()) {
        if (error)
            handleError(scope, error);
        else
            finish(*result, loc);
    } else if (scope.cleanup) {
        AfterScope pending;
        if (result)
            pending.result = *result;
        pending.error = error;
        afterScopes.push_back(std::move(pending));
        auto locals = scope.bindings;
        sequence(scope.cleanup->args, locals);
        afterScopes.pop_back();
    } else if (error || scope.error) {
        // A later exception in an explicit after replaces the saved one.
        stop(error ? error : scope.error);
    } else {
        finish(*scope.result, loc);
    }
    owners = std::move(incoming);
    afterScopes.push_back(std::move(scope));
}

} // namespace ebi::aot
