#include "../projections.hpp"
#include "ebi/callbacks.hpp"
#include "ebi/contracts.hpp"
#include "ebi/variants.hpp"
#include "emitter.hpp"
#include "resource_specialization.hpp"
#include "runtime_visit.hpp"

#include <llvm/Support/SaveAndRestore.h>

#include <algorithm>

namespace ebi::aot {
namespace {
bool functionValue(const Ty& type) {
    return type && base(type)->kind == K::Fun;
}

bool resourceBoundary(const Ty& type) {
    if (functionValue(type))
        return std::ranges::any_of(base(type)->args, resourceBoundary);
    return resourceType(type) || modeType(type);
}

bool hasResourceBoundary(const RuntimeFunction& fn) {
    return resourceBoundary(fn.output) || std::ranges::any_of(fn.inputs, resourceBoundary);
}

// Only self-contained arguments can survive the caller's tail cleanup.
// A local closure has already been checked field by field at construction.
bool independentArgument(const Value& value) {
    switch (value.kind) {
    case Value::Int:
    case Value::Float:
    case Value::Bool:
    case Value::Atom:
    case Value::Command:
        return true;
    case Value::Bytes:
        return value.literalBytes;
    case Value::Callback:
        return value.callback ||
               ((value.callbackChoice() || value.closure) && !value.resourceCallback());
    case Value::Aggregate:
    case Value::Result:
    case Value::Variant:
        return (!value.data || !value.data->getType()->isPointerTy()) &&
               std::ranges::all_of(value.fields, independentArgument);
    default:
        return false;
    }
}

bool localCapture(const Value& value) {
    if (independentArgument(value) || value.kind == Value::Cell || value.kind == Value::Buffer ||
        value.closure || value.callbackChoice())
        return true;
    return (value.kind == Value::Aggregate || value.kind == Value::Result ||
            value.kind == Value::Variant) &&
           std::ranges::all_of(value.fields, localCapture);
}

bool sameVariable(const RuntimeNode& pattern, const RuntimeNode& use) {
    return pattern->op == Op::Var && pattern->binding && use->op == Op::Var &&
           pattern->binding == use->binding;
}

bool forwardsArguments(const RuntimeFunction& fn) {
    if (!inlineCallbackBody(fn) || fn.clauses.size() != 1)
        return false;
    const auto& clause = fn.clauses.front();
    if (!clause.guards.empty() || clause.body.size() != 1)
        return false;
    const auto& call = clause.body.front();
    return call->op == Op::Call && call->target &&
           std::ranges::is_permutation(clause.patterns, call->args, sameVariable);
}

bool taggedPair(const RuntimeNode& node) {
    return node->op == Op::Tuple && node->args.size() == 2 && node->args[0]->op == Op::Atom &&
           !node->stack && !node->gc;
}

// A callback count is only an upper bound. Check the actual selected
// implementation, including the argument and the entire failure value.
std::optional<std::string> standardBind(const RuntimeFunction& fn) {
    if (fn.inputs.size() != 2 || !functionValue(fn.inputs[1]) || fn.clauses.size() != 2 ||
        !fn.contract || !fn.contract->callbacks)
        return {};
    const auto& counts = fn.contract->callbacks->maximumCalls;
    auto count = counts.find(1);
    if (count == counts.end() || count->second != 1)
        return {};
    const RuntimeClause* success{};
    const RuntimeClause* failure{};
    for (const auto& clause : fn.clauses) {
        if (clause.patterns.size() != 2 || !clause.guards.empty() || clause.body.size() != 1 ||
            clause.patterns[1]->op != Op::Var)
            return {};
        const auto& input = clause.patterns[0];
        const auto& fun = clause.patterns[1];
        const auto& result = clause.body[0];
        if (result->op == Op::Apply) {
            if (!taggedPair(input) || result->args.size() != 2 ||
                !sameVariable(fun, result->args[0]) ||
                !sameVariable(input->args[1], result->args[1]) ||
                fun->binding == input->args[1]->binding)
                return {};
            success = &clause;
        } else {
            bool bare =
                input->op == Op::Atom && result->op == Op::Atom && input->text == result->text;
            bool pair = taggedPair(input) && taggedPair(result) &&
                        input->args[0]->text == result->args[0]->text &&
                        sameVariable(input->args[1], result->args[1]) &&
                        fun->binding != input->args[1]->binding;
            if (!bare && !pair)
                return {};
            failure = &clause;
        }
    }
    if (!success || !failure)
        return {};

    const auto& tag = success->patterns[0]->args[0]->text;
    const auto& other = failure->patterns[0];
    const bool tuple = other->op == Op::Tuple;
    const auto& failedTag = tuple ? other->args[0]->text : other->text;
    auto input = variantShape(fn.inputs[0]);
    auto output = variantShape(fn.output);
    auto fun = base(fn.inputs[1]);
    if (!input || !output || fun->args.size() != 2 || !equal(fun->args[1], fn.output))
        return {};
    // Structural equality deliberately ignores alias origins. The selected
    // unary constructor must still be the same before and after this bind.
    const auto& a = input->origins.selected;
    const auto& b = output->origins.selected;
    if (!a || !b || a->kind != K::Hkt || b->kind != K::Hkt || a->args.size() != 1 ||
        b->args.size() != 1 || a->module != b->module || a->name != b->name ||
        !equal(fun->args[1]->origins.selected, b))
        return {};
    auto alternative = [&](const VariantShape& shape, bool ok) -> const VariantAlternative* {
        if (shape.alternatives.size() != 2)
            return nullptr;
        const bool wantedTuple = ok || tuple;
        for (const auto& item : shape.alternatives) {
            if (item.tag == (ok ? tag : failedTag) && item.tuple == wantedTuple &&
                item.fields.size() == (wantedTuple ? 1u : 0u))
                return &item;
        }
        return nullptr;
    };
    auto* in = alternative(*input, true);
    auto* out = alternative(*output, true);
    auto* from = alternative(*input, false);
    auto* to = alternative(*output, false);
    if (!in || !out || !from || !to || in == from || out == to ||
        !equal(in->fields[0], a->args[0]) || !equal(out->fields[0], b->args[0]) ||
        !subtype(in->fields[0], fun->args[0]) ||
        (tuple && !subtype(from->fields[0], to->fields[0])))
        return {};
    return tag;
}
} // namespace

bool inlineCallbackBody(const RuntimeFunction& fn) {
    // ap passes a function *inside* the selected constructor. That function
    // and its environment cannot be materialized by the private value ABI.
    auto callable = [](const Ty& t) { return contains(t, K::Fun); };
    return callable(fn.output) || std::ranges::any_of(fn.inputs, callable);
}

// A row requiring a particular kind of payload cannot match if every
// supplied path of that kind belongs to a disjoint constructor. An
// alternative without that payload (such as failure) gives no such proof.
static bool requiresField(const Ty& type, bool (*field)(const Ty&)) {
    if (!type)
        return false;
    if (modeType(type))
        return requiresField(type->args.front(), field);
    auto required = [&](const Ty& child) {
        return requiresField(child, field);
    };
    if (type->kind == K::Product)
        return std::ranges::any_of(type->args, required);
    if (type->kind == K::Union)
        return !type->args.empty() && std::ranges::all_of(type->args, required);
    return field(type);
}

std::optional<RuntimeClauses> specializedRows(const RuntimeNode& call, const RuntimeClauses& rows,
                                              const SpecializedInputs& inputs, bool literalState) {
    auto impossible = [&](const RuntimeClause& row) {
        if (row.patterns.size() != inputs.size())
            return false;
        for (size_t i = 0; i < row.patterns.size(); ++i) {
            const auto& pat = row.patterns[i];
            // A recursive forwarder can pass a literal state directly.
            if (literalState && call->op == Op::Call && i < call->args.size()) {
                const auto& arg = call->args[i];
                if (arg->op == Op::Atom && pat->op == Op::Atom && arg->text != pat->text)
                    return true;
            }
            auto excluded = [&](const std::vector<Path>& paths, bool (*field)(const Ty&)) {
                return !paths.empty() && requiresField(pat->type, field) &&
                       std::ranges::none_of(
                           paths, [&](const Path& path) { return mayProject(pat->type, path); });
            };
            if (excluded(inputs[i].callbacks, functionValue) ||
                excluded(inputs[i].handles, resourceHandle))
                return true;
        }
        return false;
    };
    if (std::ranges::none_of(rows, impossible))
        return {};
    RuntimeClauses result;
    std::ranges::remove_copy_if(rows, std::back_inserter(result), impossible);
    return result;
}

// A literal failure has no success payload. The checked expansion still
// visits its success clause during emission. Give that inactive edge the
// same shape as a dynamic value, without evaluating a missing constructor.
Value Emitter::tupleArgument(Value value, const Ty& type, const Loc& loc) {
    if (!type || contains(type, K::Var))
        return value;
    if (type->kind == K::Product && !type->layout && type->name.empty() &&
        value.kind == Value::Aggregate && value.fields.size() == type->args.size()) {
        for (size_t i = 0; i < value.fields.size(); ++i)
            value.fields[i] = tupleArgument(std::move(value.fields[i]), type->args[i], loc);
        value.logical = type;
    }
    if (type->kind != K::Union || booleanType(type))
        return value;
    auto shape = variantShape(type);
    if (!shape || !std::ranges::any_of(shape->alternatives, &VariantAlternative::tuple))
        return value;
    if (value.kind != Value::Result)
        return asVariant(value, type, loc);
    for (size_t i = 0; i < shape->alternatives.size(); ++i) {
        const auto& alt = shape->alternatives[i];
        if (alt.tag != "ok" || !alt.tuple || alt.fields.size() != 1)
            continue;
        if (value.fields.empty())
            value.fields.push_back(asVariant(value, type, loc).fields.at(i).fields.at(1));
        else
            value.fields[0] = tupleArgument(std::move(value.fields[0]), alt.fields[0], loc);
        value.logical = type;
        break;
    }
    return value;
}

void Emitter::prepareCallback(const Values& inputs, bool tail, const Loc& loc) {
    if (!tail || owners.empty())
        return;
    if (std::ranges::find(owners, Value::Arena, &Owner::kind) != owners.end())
        reject(loc, "a tail call cannot bypass arena cleanup");
    if (!std::ranges::all_of(inputs, independentArgument))
        reject(loc, "tail callback retains a borrowed native owner");
    unwind();
    owners.clear();
}

Normal Emitter::applyClosure(const Value& receiver, const RuntimeNode& node, const Values& inputs,
                             bool tail, bool terminal) {
    const auto& closure = *receiver.closure;
    const auto& fn = closure.source;
    const auto& loc = node->loc;
    auto type = base(fn->type);
    if (type->args.size() != node->args.size())
        reject(loc, "local callback arity mismatch");
    auto first = acquisitions.size();
    if (closure.consuming)
        specializeHandoff(receiver, node->args.front(), "closure call", 1);
    SpecializedInputs supplied(inputs.size());
    for (size_t i = 0; i < inputs.size(); ++i)
        specializeArgument(inputs[i], type->args[i], node, "lambda", i, nullptr, supplied[i]);
    tail &= !closure.resources;
    prepareCallback(inputs, tail, loc);
    if (!specialization.applying.insert(fn.get()).second)
        reject(loc, "recursive local callback requires a callable ABI");
    ++specializedCalls;
    llvm::SaveAndRestore saved(specialization.returns,
                               specialization.through(node, closure.resources));
    llvm::SaveAndRestore activeFn(specialization.contract, closure.contract);
    llvm::SaveAndRestore site(specialization.site, RuntimeNode{});
    llvm::SaveAndRestore path(specialization.path);
    specialization.path.push_back(node->valueId);
    auto incoming = owners;
    Env local{closure.captures};
    Normal value;
    auto reduced = specializedRows(node, fn->clauses, supplied, false);
    const auto& rows = reduced ? *reduced : fn->clauses;
    if (reduced && rows.empty())
        stop(b.getInt32(FunctionClause));
    else if (tail && terminal && owners.empty())
        clauses(rows, inputs, local, FunctionClause);
    else
        value = selectClauses(rows, inputs, local, {}, node->type, fn->loc, FunctionClause, first);
    specialization.applying.erase(fn.get());
    if (!closure.resources && owners != incoming)
        reject(loc, "local callback changed the caller's cleanup obligations");
    return value;
}

std::optional<Value> Emitter::emitCallback(const RuntimeNode& node, Env& env, bool terminal) {
    const auto& loc = node->loc;
    if (node->op == Op::Lambda) {
        if (!functionValue(node->type) || node->stack || node->gc)
            reject(loc, "local callback requires a checked function type");
        bool resources = resourceBoundary(node->type);
        visitTerms(node->clauses, [&](const RuntimeNode& item) {
            if (item->op == Op::Receive || item->yields() || mayWait(item))
                reject(item->loc, "cannot preserve a local callback across suspension");
            if (item->stack || item->gc)
                reject(item->loc, "local callback requires a resource or placement contract");
            resources |= resourceBoundary(item->type);
        });
        // A generated fun(X) -> next(X) end can share both the checked
        // callee and the same normalized switch as a named continuation.
        if (!resources && node->text == "maybe" && node->captures.empty() &&
            node->clauses.size() == 1) {
            auto& row = node->clauses.front();
            auto& pat = row.patterns.front();
            auto& call = row.body.front();
            if (row.body.size() == 1 && pat->op == Op::Var && pat->binding &&
                call->op == Op::Call && call->target && !call->target->external &&
                call->args.size() == 1 && call->args[0]->op == Op::Var &&
                call->args[0]->binding == pat->binding) {
                Value ref{Value::Callback};
                ref.type = node->type;
                ref.callback = &*call->target;
                return ref;
            }
        }
        auto closure = std::make_shared<LocalClosure>();
        closure->source = node;
        closure->contract = activeContract();
        closure->resources = resources;
        for (auto binding : node->captures) {
            auto found = env.names.find(binding);
            if (found == env.names.end() || !localCapture(found->second))
                reject(loc, "local callback requires a checked captured value");
            closure->captures.emplace(binding, found->second);
        }
        Value ref{Value::Callback};
        ref.type = node->type;
        captureFields(*closure);
        ref.closure = std::move(closure);
        closureFields(ref);
        if (!ref.fields.empty())
            specializeHandoff(ref, node, "closure", 1);
        return ref;
    }
    if (node->op == Op::Ref) {
        if (!node->target || node->target->external || !node->captures.empty())
            reject(loc, "requires a known, capture-free callback target");
        KeyedFunction key{node->target->module, node->target->key};
        if (!definitions.contains(key) && !inlineBodies.contains(key))
            reject(loc, "missing checked callback target");
        // The checked runtime tree outlives emission. A reference carries
        // only the selected identity, with no LLVM value or closure.
        Value ref{Value::Callback};
        ref.type = node->type;
        ref.callback = &*node->target;
        return ref;
    }

    const bool tailCall = specialization.through(node) == ReturnPath::Direct;
    if (tailCall && !afterScopes.empty())
        reject(loc, "a tail callback cannot bypass pending cleanup");
    RuntimeNode callSite = node;
    if (node->op == Op::Apply) {
        if (node->args.empty())
            reject(loc, "missing callback operand");
        auto operand = expression(node->args.front(), env);
        if (!operand)
            return {};
        auto& ref = *operand;
        if (ref.kind == Value::Callback && (ref.closure || ref.callbackChoice())) {
            // The operand and arguments run once, before dispatch.
            auto inputs = operands(llvm::ArrayRef(node->args).drop_front(), env);
            if (!inputs)
                return {};
            return ref.callbackChoice() ? applyChoice(ref, node, *inputs, tailCall, terminal)
                                        : applyClosure(ref, node, *inputs, tailCall, terminal);
        }
        if (ref.kind != Value::Callback || !ref.callback || ref.callback->external)
            reject(loc, "requires a known, capture-free callback target");
        // This call descriptor is local to emission. The callee expression
        // has run once, so the ordinary argument path receives only its operands.
        auto direct = std::make_shared<RuntimeExpr>(*node);
        direct->op = Op::Call;
        direct->target = *ref.callback;
        direct->module = ref.callback->module;
        direct->text = ref.callback->key.first;
        direct->args.erase(direct->args.begin());
        // Only the resumable call planner can place live owners in a
        // checked frame. Expansion alone provides no such storage.
        if (specialized() && mayWait(direct) && activeContract() &&
            !activeContract()->events.empty())
            reject(loc, "cannot preserve a specialized resource callback across suspension");
        callSite = std::move(direct);
    }
    if (callSite->op != Op::Call || !callSite->target || callSite->target->external ||
        callSite->target->key.second != static_cast<int>(callSite->args.size()))
        reject(loc, "invalid direct callback target or arity");
    KeyedFunction key{callSite->target->module, callSite->target->key};
    auto body = inlineBodies.find(key);
    // Preserve the source tail flag on the resolved call. A specialized
    // caller with pending owners still needs a return for cleanup.
    const bool direct =
        terminal && tailCall && body == inlineBodies.end() && (!specialized() || owners.empty());
    if (node->op == Op::Apply && !direct)
        reportOperation(callSite, tailCall);
    if (body == inlineBodies.end()) {
        const auto& callee = target(callSite);
        if (callee.callerSlot())
            reject(loc, "callback requires a caller-slot handoff");
        // A resolved top-level reference can use the named call path. An
        // expanded callback still has to return to the specialization.
        return directCall(callSite, callee, env, direct);
    }

    const auto& fn = *body->second;
    const auto& contract = fn.contract;
    bool resources = contract && (hasResourceBoundary(fn) || !contract->events.empty());
    if (!contract || fn.requirements.contains("stack") || !supportsPublishedOwners(fn) ||
        !supportsPendingOwners(fn) ||
        (!resources && (!contract->cleanups.empty() || !contract->argumentCleanups.empty())))
        reject(loc, "cannot specialize a callback with local resource obligations");
    if (mayParkHere(fn))
        reject(loc, "cannot specialize a callback that may wait");

    llvm::SaveAndRestore tuple(specialization.tupleScope,
                               specialization.tupleScope || tupleBodies.contains(key));
    // Evaluate every actual before matching even the first clause. This
    // includes an effectful callback producer when the input is a failure.
    auto evaluated = operands(callSite->args, env);
    if (!evaluated)
        return {};
    auto& inputs = *evaluated;
    if (specialization.tupleScope) {
        if (inputs.size() != fn.inputs.size())
            reject(loc, "inconsistent structural argument count");
        for (size_t i = 0; i < inputs.size(); ++i) {
            const auto& formal = fn.inputs[i];
            const auto& type = contains(formal, K::Var) ? callSite->args[i]->type : formal;
            inputs[i] = tupleArgument(std::move(inputs[i]), type, loc);
            if (!independentArgument(inputs[i]))
                reject(loc, "tuple specialization requires independent values");
        }
    }
    if (inputs.size() != fn.inputs.size())
        reject(loc, "inconsistent specialized argument count");
    if (activeContract() && activeContract()->initializedCalls.contains(callSite->valueId)) {
        for (const auto& input : inputs)
            if (input.kind == Value::Buffer)
                resourceStatus(runtimeCall("require_initialized", {runtimeContext, input.data}),
                               false, false);
    }
    auto first = acquisitions.size();
    auto name = key.first + ":" + label(fn.sourceKey);
    SpecializedInputs supplied(inputs.size());
    for (size_t i = 0; i < inputs.size(); ++i) {
        const auto& formal = fn.inputs[i];
        auto raw = base(formal);
        if (raw->kind == K::Union && resourceType(raw) && variantShape(raw)) {
            if (!statusUnion(raw))
                inputs[i] = asVariant(inputs[i], raw, loc);
            else if (inputs[i].kind == Value::Result && inputs[i].fields.empty())
                inputs[i] = tupleArgument(std::move(inputs[i]), raw, loc);
        }
        resources |=
            specializeArgument(inputs[i], formal, callSite, name, i, contract.get(), supplied[i]);
    }
    prepareCallback(inputs, tailCall && !resources, loc);
    auto expansion = std::pair{key, node->valueId};
    if (!specialization.expanding.insert(expansion).second)
        reject(loc, "recursive callback specialization requires a callable ABI");
    ++specializedCalls;
    llvm::SaveAndRestore tail(specialization.returns, specialization.through(node, resources));
    llvm::SaveAndRestore activeFn(specialization.contract, contract.get());
    llvm::SaveAndRestore path(specialization.path);
    if (specializeResource(fn) || inlineCallbackBody(fn) ||
        specializeOperation(fn, variantLayouts && normalizeMonads, allowInline))
        specialization.path.push_back(callSite->valueId);
    auto reduced = specializedRows(node, fn.clauses, supplied, inlineCallbackBody(fn));
    const auto& rows = reduced ? *reduced : fn.clauses;
    std::optional<BindVariant> bind;
    if (!reduced && normalizeMonads && inputs.size() == 2 && inputs[1].kind == Value::Callback &&
        inputs[1].callback) {
        if (auto tag = standardBind(fn))
            bind = bindPlan(callSite, fn.clauses, fn.inputs[0], fn.output, *tag,
                            *inputs[1].callback,
                            callSite->args[1]->op == Op::Lambda &&
                                    callSite->args[1]->text == "maybe" ? "maybe" : "hkt");
    }

    // Carry the client site through simple forwarding wrappers only. A bind
    // inside the callback itself has a separate source location.
    llvm::SaveAndRestore savedSite(specialization.site);
    if (!forwardsArguments(fn))
        specialization.site.reset();
    else if (!specialization.site)
        specialization.site = callSite;

    // Each invocation has fresh lexical bindings. Custom implementations
    // use the same checked clauses, including repeated calls and changed errors.
    auto incoming = owners;
    const auto& outputType =
        specialization.tupleScope && contains(fn.output, K::Var) ? callSite->type : fn.output;
    Env fresh;
    // Preserve the actual return edge through every static forwarding
    // layer. Otherwise a final call in the callback gets an unnecessary
    // result slot, load, tag test and store back to the caller's slot.
    // A terminal, specialized Monad may have captured owners but return
    // only a status and an independent payload. Finish each checked row
    // directly. finish() and stop() unwind its own remaining owners before
    // the caller's. Do not enable a tail jump past that cleanup.
    bool finishStatus =
        normalizeMonads && resources &&
        (fn.monadBody == MonadBody::Operation || fn.monadBody == MonadBody::DirectIntroduction) &&
        !bind && node->tail && afterScopes.empty() && current->tagged && statusUnion(outputType) &&
        !resourceType(outputType);
    bool finishHere = terminal && !specialization.tupleScope &&
                      afterScopes.empty() &&
                      ((tailCall && !resources && owners.empty() &&
                        sameNativeType(outputType, current->source.output)) ||
                       finishStatus);
    Normal result;
    if (reduced && rows.empty())
        stop(b.getInt32(FunctionClause));
    else if (bind)
        result = lowerBind(*bind, inputs, {}, finishHere);
    else if (finishHere)
        clauses(rows, inputs, fresh, FunctionClause);
    else
        result = selectClauses(rows, inputs, fresh, {}, outputType, fn.loc, FunctionClause, first);
    specialization.expanding.erase(expansion);
    if (!resources && owners != incoming)
        reject(loc, "callback specialization changed the caller's cleanup obligations");
    // A callable argument can be substituted at the use site without
    // creating a new Core instance. Carry the checked instantiated result
    // across that boundary instead of a template's free type parameter.
    if (!result)
        return {};
    if (resources && resourceType(callSite->type))
        specializeHandoff(*result, callSite, name, 0, first);
    if (contains(result->logical, K::Var) && callSite->type && !contains(callSite->type, K::Var))
        result->logical = callSite->type;
    if (specialization.tupleScope)
        return tupleArgument(std::move(*result), outputType, loc);
    return result;
}
} // namespace ebi::aot
