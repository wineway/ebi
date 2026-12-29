#include "ebi/contracts.hpp"
#include "emitter.hpp"
#include "runtime_visit.hpp"

#include <llvm/Support/SaveAndRestore.h>

#include <algorithm>
#include <limits>

namespace ebi::aot {
namespace {
// Keep the owner of an undelivered value, including a tagged payload.
// SSA identities are local to the current segment, also after resumption.
bool carries(const Value& value, const Owner& held) {
    if (held.names(value.data))
        return true;
    for (const auto& field : value.fields)
        if (carries(field, held))
            return true;
    return false;
}

// Sharing cleanup is optional. In particular, joining an unsigned value
// at the SSA limit with a signed result would need one more bit. Keep
// separate exits so each result still gets its own checked conversion.
bool canShareAfter(const AfterScope& scope, const std::vector<Owner>& owners, const Value& value) {
    if (value.kind != Value::Int && value.kind != Value::Bool && value.kind != Value::Float)
        return false;
    if (!scope.join)
        return true;
    const auto& first = scope.join->results.front();
    if (scope.join->owners != owners || first.kind != value.kind)
        return false;
    if (value.kind != Value::Int)
        return first.data->getType() == value.data->getType();
    return std::ranges::none_of(scope.join->results, [&](const Value& previous) {
        if (value.negative == previous.negative)
            return false;
        const auto& positive = value.negative ? previous : value;
        return positive.width() == Value::maxIntegerWidth;
    });
}

// Follow only constants and complete select trees. In particular, a
// failed wait registration cannot yield an arithmetic exception. Unknown
// statuses, including calls to other modules, retain the full dispatch.
bool possibleReason(V* value, Status code) {
    if (auto* known = llvm::dyn_cast<llvm::ConstantInt>(value))
        return known->equalsInt(static_cast<uint32_t>(code));
    if (auto* choice = llvm::dyn_cast<llvm::SelectInst>(value))
        return possibleReason(choice->getTrueValue(), code) ||
               possibleReason(choice->getFalseValue(), code);
    return true;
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

bool supportsPendingOwners(const RuntimeFunction& function, bool handle, bool tagged) {
    const auto& pending = function.contract->pendingCleanups;
    if (pending.empty())
        return true;
    // The checked ABI delivers a single handle. A local try can instead
    // hold a static closure across after. Its owned fields are explicit
    // SSA values, all retained by carries() and cancelled on failure.
    std::set<unsigned> closures;
    visitTerms(function.clauses, [&](const RuntimeNode& node) {
        if (node->op == Op::Try && node->type && base(node->type)->kind == K::Fun)
            closures.insert(node->valueId);
    });
    const Path payload = tagged ? Path{{1, 2, {"ok"}}} : Path{};
    for (const auto& [site, plans] : pending) {
        bool closure = closures.contains(site);
        if (!closure && (!handle || plans.size() != 1))
            return false;
        for (const auto& plan : plans)
            if ((closure ? !plan.path.empty() : plan.path != payload) || !plan.exceptionOnly ||
                plan.immediate || !plan.existing.empty() || !plan.forwarded.empty() ||
                !plan.binding.empty())
                return false;
    }
    return true;
}

// Bind only normal exits. The enclosing expression is outside the protected
// region, including its own exceptional exit and any pending finalizers.
void Emitter::bindScope(const RuntimeNode& node, const Env& env, OnSuccess next, bool discarded) {
    const auto depth = afterScopes.size();
    AfterScope scope;
    scope.context = specialization;
    scope.next = next;
    scope.source = node;
    scope.discarded = discarded;
    scope.bindings = env;
    afterScopes.push_back(std::move(scope));
    Env local{env.names};
    sequence({node}, local);
    finishBinds(depth);
}

void Emitter::joinNormal(AfterScope& scope, const Value& result) {
    if (scope.discarded)
        discard(scope.source, result);
    if (!scope.join)
        scope.join.emplace(block(scope.cleanup ? "after.join" : "try.join"), owners);
    auto& join = *scope.join;
    if (!scope.discarded && !join.results.empty() &&
        (result.kind == Value::Callback) != (join.results.front().kind == Value::Callback))
        reject(scope.source->loc, "try paths have incompatible callback representations");
    if (!scope.discarded && result.kind == Value::Callback)
        join.closurePaths.push_back(owners);
    else if (join.owners != owners)
        reject(scope.source->loc, "try paths have different outstanding resource cleanups");
    if (!scope.discarded)
        join.results.push_back(result);
    join.exits.push_back(b.GetInsertBlock());
    b.CreateBr(join.block);
}

// All normal predecessors in this segment are now known. Emit each
// continuation once, from the innermost binding out. A resumed function
// finishes its own joins before returning to its caller's emission.
void Emitter::finishBinds(size_t depth) {
    while (afterScopes.size() > depth) {
        auto scope = std::move(afterScopes.back());
        afterScopes.pop_back();
        if (!scope.join)
            continue;
        llvm::SaveAndRestore activeExpansion(specialization, scope.context);
        auto& join = *scope.join;
        if (join.exits.size() == 1) {
            auto* predecessor = join.exits.front();
            predecessor->getTerminator()->eraseFromParent();
            b.SetInsertPoint(predecessor);
            join.block->eraseFromParent();
        } else
            b.SetInsertPoint(join.block);
        owners = std::move(join.owners);
        Value value{Value::Aggregate}; // Unit for a discarded result.
        if (!scope.discarded) {
            value = join.results.size() == 1
                        ? std::move(join.results.front())
                        : mergeValues(join.results, join.exits, scope.source->type,
                                      scope.source->loc, true);
            if (!value.logical)
                value.logical = scope.source->type;
            if (join.closurePaths.size() > 1) {
                // A handler can supply a different closure with different
                // owners. Only names present on every exit are available
                // independently of the returned environment's PHIs.
                auto common = owners;
                std::erase_if(common, [&](const Owner& held) {
                    return std::ranges::any_of(join.closurePaths, [&](const auto& path) {
                        return !std::ranges::contains(path, held);
                    });
                });
                joinOwners(common, join.closurePaths, join.exits, value, scope.source->loc);
            }
        }
        if (scope.cleanup)
            runAfter(scope, &value, nullptr);
        else
            scope.next(value, scope.bindings);
    }
}

Normal Emitter::protectedValue(const RuntimeNode& node, Env& env, bool resultUsed) {
    auto* segment = current->function;
    Normal result;
    bindScope(
        node, env,
        [&](const Value& value, Env&) {
            if (current->function != segment)
                reject(node->loc, "a suspended try requires a resumable continuation");
            result = value;
        },
        !resultUsed);
    return result;
}

void Emitter::protectedSequence(const RuntimeNode& node, Env& env) {
    const auto& parts = node->args;
    const auto& loc = node->loc;
    if (parts.size() < 2 || parts.size() > 3 || parts[0]->op != Op::Block ||
        parts[1]->op != Op::Catch || !parts[1]->args.empty() ||
        (parts.size() == 3 && (parts[2]->op != Op::Block || parts[2]->args.empty())))
        reject(loc, "expected a try with a protected block");
    const auto& handlers = parts[1]->clauses;
    const bool finalizer = parts.size() == 3;
    if (finalizer) {
        const auto& close = parts[2]->args.front();
        if (close->op == Op::Call && close->module == "ebi_mem" && close->text == "__close_arena") {
            // The synthetic finalizer is already an owner on every exit.
            if (!handlers.empty() || !node->clauses.empty() || parts[2]->args.size() != 1 ||
                close->args.size() != 1 || close->args.front()->op != Op::Var || owners.empty())
                reject(loc, "malformed arena finalizer");
            auto it = env.names.find(close->args.front()->binding);
            if (it == env.names.end() || it->second.kind != Value::Arena ||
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
        afterScopes.back().source = node;
        afterScopes.back().context = specialization;
    }
    if (!handlers.empty()) {
        AfterScope scope;
        scope.context = specialization;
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
        bindBlock(parts[0]->args, local, [&](const Value& value, Env& bindings) {
            if (handlers.empty())
                return clauses(node->clauses, {value}, bindings, TryClause);
            auto scope = std::move(afterScopes.back());
            afterScopes.pop_back();
            clauses(node->clauses, {value}, bindings, TryClause);
            afterScopes.push_back(std::move(scope));
        });
        if (!handlers.empty())
            afterScopes.pop_back();
    }
    if (finalizer)
        finishBinds(afterScopes.size() - 1);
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
        llvm::SwitchInst* dispatch{};
        for (const auto& [code, choices] : scope.handlers) {
            if (!possibleReason(error, code))
                continue;
            if (!dispatch)
                dispatch = b.CreateSwitch(error, block("catch.unhandled"), scope.handlers.size());
            dispatch->addCase(b.getInt32(code), handler(code, choices));
        }
        if (dispatch)
            b.SetInsertPoint(dispatch->getDefaultDest());
    }
    stop(error);
}

void Emitter::runAfter(const AfterScope& scope, const Value* result, V* error) {
    AfterScope pending;
    pending.context = specialization;
    if (result)
        pending.result = *result;
    pending.error = error;
    afterScopes.push_back(std::move(pending));
    auto locals = scope.bindings;
    sequence(scope.cleanup->args, locals);
    afterScopes.pop_back();
}

void Emitter::completeScope(const Value* result, V* error, const Loc& loc) {
    auto scope = std::move(afterScopes.back());
    afterScopes.pop_back();
    llvm::SaveAndRestore activeExpansion(specialization, scope.context);
    auto incoming = owners;
    if (scope.handlers.empty()) {
        // The body relinquishes its locals before entering after. On the
        // way out of after, discard its own locals and cancel a pending
        // delivery if cleanup failed. An outer owner can have moved in the
        // meantime, so the original number of owners is not a boundary.
        const Value* keep = result;
        if (!scope.cleanup && !scope.next)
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
    if (scope.next) {
        if (error)
            stop(error);
        else
            joinNormal(scope, *result);
    } else if (!scope.handlers.empty()) {
        if (error)
            handleError(scope, error);
        else
            finish(*result, loc);
    } else if (scope.cleanup) {
        // Compatible scalar exits can share the same finalizer, including
        // its suspension site. Distinct owner states and pending errors
        // keep independent cleanup paths.
        if (result && canShareAfter(scope, owners, *result))
            joinNormal(scope, *result);
        else
            runAfter(scope, result, error);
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
