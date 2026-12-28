#include "ebi/contracts.hpp"
#include "emitter.hpp"
#include "runtime_visit.hpp"

#include <limits>

namespace ebi::aot {
namespace {
// Keep the owner of an undelivered value, including a tagged payload.
// SSA identities are local to the current segment, also after resumption.
bool carries(const Value& value, const Owner& held) {
    if (value.data == held.identity)
        return true;
    for (const auto& field : value.fields)
        if (carries(field, held))
            return true;
    return false;
}

std::optional<Status> builtinError(std::string_view reason) {
    if (reason == "badarith")
        return BadArithmetic;
    if (reason == "badarg")
        return BadArgument;
    if (reason == "system_limit")
        return SystemLimit;
    if (reason == "function_clause")
        return FunctionClause;
    if (reason == "if_clause")
        return IfClause;
    return {};
}

// Match the complete source shape. A tuple reason with an ignored
// payload and the atom spelling its tag are distinct exceptions.
struct CatchReason {
    std::string name;
    std::optional<Status> tuple;
};

std::optional<CatchReason> caughtReason(const RuntimeClause& arm) {
    if (arm.patterns.size() != 1 || arm.patterns.front()->op != Op::Tuple)
        return {};
    const auto& fields = arm.patterns.front()->args;
    auto ignored = [](const RuntimeNode& n) {
        return n->op == Op::Var && n->text == "_";
    };
    if (fields.size() != 3 || fields[0]->op != Op::Atom || fields[0]->text != "error" ||
        !ignored(fields[2]))
        return {};
    const auto& reason = fields[1];
    if (reason->op == Op::Atom)
        return CatchReason{reason->text, {}};
    if (reason->op != Op::Tuple || reason->args.size() != 2 || reason->args[0]->op != Op::Atom ||
        !ignored(reason->args[1]))
        return {};
    const auto& tag = reason->args[0]->text;
    if (tag == "badmatch")
        return CatchReason{"{badmatch,_}", NoMatch};
    if (tag == "case_clause")
        return CatchReason{"{case_clause,_}", CaseClause};
    if (tag == "try_clause")
        return CatchReason{"{try_clause,_}", TryClause};
    return {};
}

Status errorCode(const std::map<std::string, Status>& extra, const std::string& reason) {
    if (auto code = builtinError(reason))
        return *code;
    return extra.at(reason);
}
} // namespace

void Emitter::collectErrorAtoms() {
    // Each output module can contain a different subset of the reachable
    // functions. Number reasons from the complete checked batch before
    // selecting bodies, independently of the ordinary Result atom table.
    auto remember = [&](const std::string& reason) {
        if (!builtinError(reason))
            errorAtoms.try_emplace(reason);
    };
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            visitTerms(fn.clauses, [&](const RuntimeNode& node) {
                if (isLiteralError(node))
                    remember(node->args.front()->text);
                if (node->op == Op::Catch)
                    for (const auto& arm : node->clauses)
                        if (auto reason = caughtReason(arm); reason && !reason->tuple)
                            remember(reason->name);
            });
    if (errorAtoms.size() > std::numeric_limits<int32_t>::max() - 1u)
        reject(owner.loc, "too many distinct literal exception reasons");
    int32_t next{};
    for (auto& [_, code] : errorAtoms)
        code = static_cast<Status>(--next);
}

bool Emitter::literalError(const RuntimeNode& node) {
    if (!isLiteralError(node))
        return false;
    const auto& reason = node->args.front()->text;
    const auto code = errorCode(errorAtoms, reason);
    operations.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                            {"source", node->loc.str()},
                                            {"value_id", node->valueId},
                                            {"operation", "erlang:error"},
                                            {"reason", reason},
                                            {"status", static_cast<int32_t>(code)},
                                            {"tail", node->tail},
                                            {"type", show(node->type)}});
    stop(b.getInt32(code));
    return true;
}

bool supportsPendingBuffer(const FunctionContract& contract, bool tagged) {
    // The checked buffer ABI delivers one handle, either directly or as
    // the sole payload of {ok, B}. No alias or field selection is needed.
    const Path payload = tagged ? Path{{1, 2, "ok"}} : Path{};
    for (const auto& [_, plans] : contract.pendingCleanups) {
        if (plans.size() != 1)
            return false;
        const auto& plan = plans.front();
        if (plan.path != payload || !plan.exceptionOnly || plan.immediate ||
            !plan.existing.empty() || !plan.forwarded.empty() || !plan.binding.empty())
            return false;
    }
    return true;
}

void Emitter::protectedSequence(const RuntimeNode& node, Env& env) {
    const auto& parts = node->args;
    const auto& loc = node->loc;
    if (parts.size() < 2 || parts.size() > 3 || parts[0]->op != Op::Block ||
        parts[1]->op != Op::Catch || !parts[1]->args.empty() ||
        (parts.size() == 3 && (parts[2]->op != Op::Block || parts[2]->args.empty())))
        reject(loc, "expected a terminal try with a protected block");
    const auto& handlers = parts[1]->clauses;
    const bool finalizer = parts.size() == 3;
    if (finalizer) {
        const auto& close = parts[2]->args.front();
        if (close->op == Op::Call && close->module == "ebi_mem" && close->text == "__close_arena") {
            // The synthetic finalizer is already an owner on every exit.
            if (!handlers.empty() || !node->clauses.empty() || parts[2]->args.size() != 1 ||
                close->args.size() != 1 || close->args.front()->op != Op::Var || owners.empty())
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
            auto reason = caughtReason(arm);
            if (!reason)
                reject(arm.loc, "catch requires a literal error:Atom or match reason with ignored "
                                "payload and no trace binding");
            auto code = reason->tuple ? *reason->tuple : errorCode(errorAtoms, reason->name);
            auto& choices = scope.handlers[code];
            if (choices.empty())
                reasons.push_back(reason->name);
            choices.push_back(&arm);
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
    if (node->clauses.empty()) {
        sequence(parts[0]->args, local);
        if (!handlers.empty())
            afterScopes.pop_back();
    } else {
        // Only the scrutinee is protected. An exception in an of guard
        // or body runs this after and propagates to an outer handler.
        auto value = blockValue(parts[0]->args, local);
        if (!handlers.empty())
            afterScopes.pop_back();
        clauses(node->clauses, {value}, local, TryClause);
    }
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
    auto handler = [&](Status code, const auto& choices) {
        auto& arm = scope.catchBlocks[{current->function, code}];
        if (arm)
            return arm;
        llvm::IRBuilderBase::InsertPointGuard saved(b);
        auto incoming = owners;
        arm = block("catch.arm");
        b.SetInsertPoint(arm);
        // The dispatch already matched the literal class and reason. Only
        // a false guard retries the next handler for that same reason.
        for (const auto* choice : choices) {
            auto locals = scope.bindings;
            auto* next = choice->guards.empty() ? nullptr : block("catch.next");
            guards(*choice, locals, next);
            sequence(choice->body, locals);
            owners = incoming;
            if (!next)
                return arm;
            b.SetInsertPoint(next);
        }
        stop(b.getInt32(code));
        return arm;
    };
    if (auto* known = llvm::dyn_cast<llvm::ConstantInt>(error)) {
        for (const auto& [code, choices] : scope.handlers)
            if (known->equalsInt(static_cast<uint32_t>(code))) {
                b.CreateBr(handler(code, choices));
                return;
            }
    } else {
        auto* unhandled = block("catch.unhandled");
        auto* dispatch = b.CreateSwitch(error, unhandled, scope.handlers.size());
        for (const auto& [code, choices] : scope.handlers)
            dispatch->addCase(b.getInt32(code), handler(code, choices));
        b.SetInsertPoint(unhandled);
    }
    stop(error);
}

void Emitter::completeScope(const Value* result, V* error, const Loc& loc) {
    auto scope = std::move(afterScopes.back());
    afterScopes.pop_back();
    auto incoming = owners;
    if (scope.handlers.empty()) {
        // The body relinquishes its locals before entering after. On the
        // way out of after, discard its own locals and cancel a pending
        // delivery if cleanup failed. An outer owner can have moved in the
        // meantime, so the original number of owners is not a boundary.
        const Value* keep = result;
        if (!scope.cleanup)
            keep = !error && scope.result ? &*scope.result : nullptr;
        const auto depth = afterScopes.size();
        bool keepStack = false;
        for (size_t i = owners.size(); i && owners[i - 1].afterDepth > depth; --i) {
            auto& held = owners[i - 1];
            bool live = keep && carries(*keep, held);
            // A pending local value can still refer to a stack slot. Keep
            // the stack below that slot intact until it can be popped.
            if (held.kind == Value::StackSlot) {
                keepStack |= live;
                live = keepStack;
            }
            if (live) {
                // Pending delivery occupies the vacated scope during after.
                // On success the enclosing scope takes responsibility.
                held.afterDepth = depth + (scope.cleanup ? 1 : 0);
                continue;
            }
            release(held);
            owners.erase(owners.begin() + (i - 1));
        }
    }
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
