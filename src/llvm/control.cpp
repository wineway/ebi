#include "ebi/contracts.hpp"
#include "ebi/heap.hpp"
#include "emitter.hpp"

#include <llvm/IR/CFG.h>

#include <cstdlib>

namespace ebi::aot {
void Emitter::pattern(const RuntimeNode& pat, const Value& value, Env& env, Block* failure) {
    auto check = [&](V* matched) {
        if (failure)
            branch(matched, failure);
        else
            require(matched, NoMatch);
    };
    if (pat->op == Op::Var) {
        if (pat->text == "_")
            return;
        // A matched error tuple carries no success payload. In particular,
        // forwarding an allocation error as a binary error needs no buffer.
        bool error = (value.kind == Value::Result || value.kind == Value::Command) && pat->type &&
                     pat->type->kind == K::Product && pat->type->args.size() == 2 &&
                     pat->type->args[0]->kind == K::Literal && pat->type->args[0]->name == "error";
        auto [it, fresh] =
            env.emplace(pat->binding, error ? Value{Value::Result, value.data} : value);
        if (!fresh)
            check(compare("=:=", it->second, value, pat->loc));
        return;
    }
    if (pat->op == Op::Match) {
        for (const auto& p : pat->args)
            pattern(p, value, env, failure);
        return;
    }
    if (pat->op == Op::Atom && value.kind == Value::Command && pat->text == "ok") {
        check(b.CreateIsNull(value.data));
        return;
    }
    if (pat->op == Op::Tuple && (value.kind == Value::Result || value.kind == Value::Command)) {
        if (pat->args.size() != 2 || pat->args[0]->op != Op::Atom)
            reject(pat->loc, "requires an explicit Result tag pattern");
        auto& tag = pat->args[0]->text;
        if (tag == "ok" && !value.fields.empty()) {
            check(b.CreateIsNull(value.data));
            pattern(pat->args[1], value.fields.front(), env, failure);
        } else if (tag == "error") {
            check(b.CreateIsNotNull(value.data));
            pattern(pat->args[1], {Value::Atom, value.data}, env, failure);
        } else
            reject(pat->loc, "cannot match this Result pattern");
        return;
    }
    if (pat->op == Op::Tuple && value.kind == Value::Aggregate) {
        if (pat->args.size() != value.fields.size())
            reject(pat->loc, "tuple arity mismatch");
        for (size_t i = 0; i < value.fields.size(); ++i)
            pattern(pat->args[i], value.fields[i], env, failure);
        return;
    }
    if (pat->op == Op::Atom || pat->op == Op::Int || pat->op == Op::Float) {
        auto literal = expression(pat, env);
        check(compare("=:=", literal, value, pat->loc));
        return;
    }
    reject(pat->loc, "unsupported pattern");
}

void Emitter::guards(const RuntimeClause& clause, Env& env, Block* failure) {
    if (clause.guards.empty())
        return;
    auto* matched = block("guard.match");
    for (const auto& conjunction : clause.guards) {
        auto* next = &conjunction == &clause.guards.back() ? failure : block("guard.next");
        failedGuard = next;
        for (const auto& test : conjunction) {
            auto result = expression(test, env);
            if (result.kind != Value::Bool)
                reject(test->loc, "expected a boolean guard");
            branch(result.data, next);
        }
        failedGuard = nullptr;
        b.CreateBr(matched);
        if (next != failure)
            b.SetInsertPoint(next);
    }
    b.SetInsertPoint(matched);
}

Env Emitter::enterClause(const RuntimeClause& clause, const Values& inputs, const Env& outer,
                         Block* failure) {
    if (clause.patterns.size() != inputs.size())
        reject(clause.loc, "inconsistent clause arity");
    auto local = outer;
    for (size_t i = 0; i < inputs.size(); ++i)
        pattern(clause.patterns[i], inputs[i], local, failure);
    guards(clause, local, failure);
    return local;
}

void Emitter::clauses(const RuntimeClauses& choices, const Values& inputs, const Env& outer) {
    auto incoming = owners;
    for (const auto& clause : choices) {
        auto* failure = block("clause.next");
        auto local = enterClause(clause, inputs, outer, failure);
        sequence(clause.body, local);
        owners = incoming;
        b.SetInsertPoint(failure);
        if (llvm::pred_empty(failure)) {
            b.CreateUnreachable();
            return;
        }
    }
    stop(b.getInt32(NoMatch));
}

const Definition& Emitter::target(const RuntimeNode& node, bool resumable) const {
    if (!node->target || node->target->external)
        reject(node->loc, "cannot call an unverified external function");
    auto it = definitions.find({node->target->module, node->target->key});
    if (it == definitions.end())
        reject(node->loc, "missing direct target");
    if (!resumable && mayWait(node))
        reject(node->loc, "a call that may wait requires a complete statement or a result binding");
    return it->second;
}

std::vector<V*> Emitter::arguments(const RuntimeNode& node, const Definition& callee, Env& env,
                                   V** resultSlot) {
    std::vector<V*> values;
    Values consumed;
    std::vector<V*> complete;
    const bool legacy = current->source.contract &&
                        current->source.contract->initializedCalls.contains(node->valueId);
    bool borrowed = false;
    for (size_t i = 0; i < node->args.size(); ++i) {
        const auto& x = node->args[i];
        auto value = expression(x, env);
        auto type = scalarDomain(callee.source.inputs.at(i));
        if (value.data && (value.kind == Value::Aggregate || value.kind == Value::View))
            borrowed |= std::ranges::find(owners, value.data, &Owner::identity) != owners.end();
        if (type->kind == K::Binary && value.kind == Value::Bytes) {
            values.push_back(value.data);
            values.push_back(value.length);
            borrowed |= std::ranges::find(owners, value.data, &Owner::identity) != owners.end();
        } else if ((buffer(type) && value.kind == Value::Buffer) ||
                   (heapCell(type) && value.kind == Value::Cell && equal(type, value.type))) {
            values.push_back(value.data);
            if (legacy && value.kind == Value::Buffer)
                complete.push_back(value.data);
            if (takes(callee.source.inputs[i]))
                consumed.push_back(value);
            else
                borrowed |= std::ranges::find(owners, value.data, &Owner::identity) != owners.end();
        } else if (view(type) && value.kind == Value::View) {
            if (!equal(value.type->args.back(), type->args.back()))
                reject(x->loc, "view format differs from the callee");
            values.push_back(value.data);
            values.push_back(value.length);
        } else if (type->kind == K::Product && value.kind == Value::Aggregate && value.data &&
                   value.type &&
                   (equal(value.type, type) ||
                    (subtype(value.type, type) &&
                     storage(value.type, x->loc) == storage(type, x->loc)))) {
            values.push_back(value.data);
        } else if (type->kind == K::Product && value.kind == Value::Aggregate) {
            auto* slot = temporary(storage(type, x->loc));
            storeFields(value, type, slot, x->loc);
            values.push_back(slot);
        } else {
            values.push_back(pack(value, type, x->loc));
        }
    }
    // An older callee can assume its complete buffer arguments are readable.
    // Evaluate all arguments first. On failure unwind the caller's owners.
    for (auto* handle : complete)
        resourceStatus(runtimeCall("require_initialized", {runtimeContext, handle}), false, false);
    // Reservation can fail. No owned argument is committed until all entry
    // preparations, including the caller's output space, have succeeded.
    if (callee.callerSlot()) {
        if (resultSlot)
            *resultSlot = stackDestination(node, callee.payload);
        else if (!current->callerSlot() || !current->slots->forwarded.contains(node.get()))
            reject(node->loc, "a recursive stack result must reuse the incoming slot");
    }
    for (const auto& value : consumed)
        transfer(value, node->loc);
    if (node->tail && !owners.empty()) {
        if (std::ranges::find(owners, Value::Arena, &Owner::kind) != owners.end())
            reject(node->loc, "a tail call cannot bypass arena cleanup");
        if (borrowed)
            reject(node->loc, "tail call retains a borrowed native owner");
        unwind();
        owners.clear();
    }
    return values;
}

Value Emitter::call(const RuntimeNode& node, Env& env) {
    auto& name = node->text;
    const auto& loc = node->loc;
    if (node->yields())
        reject(loc, "erlang:yield/0 requires a complete statement or a result binding");
    if (node->target) {
        auto& callee = target(node);
        V* dest{};
        auto args = arguments(node, callee, env, &dest);
        auto* type = callee.callerSlot() ? nullptr : storage(callee.payload, loc);
        if (!dest)
            dest = temporary(type);
        if (callee.tagged)
            b.CreateStore(llvm::Constant::getNullValue(type), dest);
        if (runtimeContext)
            args.insert(args.begin(), runtimeContext);
        args.insert(args.begin(), dest);
        auto* status = b.CreateCall(callee.function, args);
        propagate(status, callee.tagged);
        if (callee.callerSlot())
            return stackValue(callee.payload, dest, loc);
        V* scalar = callee.payload->kind == K::Product ? dest : b.CreateLoad(type, dest);
        auto result = unpack(callee.payload, scalar, nullptr, loc);
        acquire(result, b.CreateIsNull(status), dest);
        if (callee.command)
            return {Value::Command, status};
        return callee.tagged ? Value::ok(status, result) : result;
    }
    if (node->module == "ebi_num" && name == "checked") {
        if (node->args.size() != 2 || node->args.front()->op != Op::Atom)
            reject(loc, "requires a literal conversion format");
        return cast(node, expression(node->args.at(1), env));
    }
    Values args;
    for (const auto& x : node->args)
        args.push_back(expression(x, env));
    if (node->stack)
        return stackArray(node, args);
    if (node->module == "ebi_array" || node->module == "ebi_slice")
        return collection(node, args);
    if (node->module == "ebi_heap")
        return cell(node, args);
    if (node->module == "ebi_mem")
        return memory(node, args);
    if (node->module.empty() || node->module == "erlang") {
        if (name == "byte_size" && args.size() == 1 && args[0].kind == Value::Bytes)
            return {Value::Int, args[0].length};
        if (name == "byte_size" && args.size() == 1 && args[0].kind == Value::ByteRoot)
            return byteRootSize(args[0]);
        if (name == "min" && args.size() == 2 && args[0].kind == Value::Int &&
            args[1].kind == Value::Int && !args[0].negative && !args[1].negative) {
            auto width = std::max(args[0].width(), args[1].width());
            return {Value::Int, b.CreateSelect(compare("<", args[0], args[1], loc),
                                               extend(args[0], width), extend(args[1], width))};
        }
        if (name == "element" && node->args.size() == 2 && node->args[0]->op == Op::Int &&
            args[1].kind == Value::Aggregate) {
            mpz_class i(node->args[0]->text);
            if (i > 0 && i <= args[1].fields.size())
                return args[1].fields.at(i.get_ui() - 1);
            reject(loc, "invalid projection");
        }
        if (args.size() == 1) {
            auto kind = args[0].kind;
            if (name == "is_integer")
                return {Value::Bool, b.getInt1(kind == Value::Int)};
            if (name == "is_float")
                return {Value::Bool, b.getInt1(kind == Value::Float)};
            if (name == "is_boolean")
                return {Value::Bool, b.getInt1(kind == Value::Bool)};
            if (name == "is_atom")
                return {Value::Bool, b.getInt1(kind == Value::Atom || kind == Value::Bool)};
            if (name == "is_number")
                return {Value::Bool, b.getInt1(kind == Value::Int || kind == Value::Float)};
            if (name == "tuple_size" && kind == Value::Aggregate)
                return constant(std::to_string(args[0].fields.size()), loc);
        }
    }
    reject(loc, "cannot lower " + node->module + ":" + name + "/" + std::to_string(args.size()));
}

Value Emitter::blockValue(const RuntimeNodes& body, Env& env) {
    if (body.empty())
        reject(current->source.loc, "empty expression block");
    for (size_t i = 0; i + 1 < body.size(); ++i)
        discard(body[i], expression(body[i], env, false));
    return expression(body.back(), env);
}

Value Emitter::expression(const RuntimeNode& node, Env& env, bool resultUsed) {
    const auto& loc = node->loc;
    auto& args = node->args;
    if (node->op == Op::Call || node->op == Op::BinaryOp || node->op == Op::Unary) {
        auto name = node->module.empty() ? node->text : node->module + ":" + node->text;
        operations.push_back(
            llvm::json::Object{{"function", current->function->getName().str()},
                               {"source", loc.str()},
                               {"value_id", node->valueId},
                               {"operation", name},
                               {"tail", node->tail},
                               {"loop", active ? "bounded" : "checked"},
                               {"type", node->type ? show(node->type) : "unknown"}});
    }
    switch (node->op) {
    case Op::Binary:
        return bytes(node);
    case Op::Var: {
        auto it = env.find(node->binding);
        if (it == env.end())
            reject(loc, "missing runtime binding for " + node->text);
        return it->second;
    }
    case Op::Int:
        return constant(node->text, loc);
    case Op::Float: {
        auto* type = storage(node->type, loc);
        return {Value::Float,
                llvm::ConstantFP::get(type, std::strtod(node->text.c_str(), nullptr))};
    }
    case Op::Atom:
        return atomValue(node->text);
    case Op::Match: {
        auto rhs = expression(args[1], env);
        pattern(args[0], rhs, env, nullptr);
        // The failure path has already exited. The value of "ok = write(...)"
        // is now the atom, including when it feeds a selection or return.
        // A discarded match checks the status without interning an unused
        // atom, which would otherwise renumber later ABI error tags.
        if (resultUsed && rhs.kind == Value::Command && args[0]->op == Op::Atom &&
            args[0]->text == "ok")
            return atomValue("ok");
        return rhs;
    }
    case Op::BinaryOp:
    case Op::Unary:
        return operation(node, env);
    case Op::Call:
        return call(node, env);
    case Op::Tuple: {
        // A one-field record named ok or error has a declared layout,
        // even though its logical tuple has the shape of a tagged result.
        bool declaredRecord = node->type && record(node->type);
        if (!node->stack && !declaredRecord && args.size() == 2 && args[0]->op == Op::Atom) {
            if (args[0]->text == "ok")
                return Value::ok(b.getInt32(Success), expression(args[1], env));
            if (args[0]->text == "error") {
                auto error = expression(args[1], env);
                if (error.kind != Value::Atom)
                    reject(loc, "error reasons must be atoms");
                return {Value::Result, error.data};
            }
        }
        Value tuple{Value::Aggregate};
        if (declaredRecord)
            tuple.type = node->type;
        for (const auto& arg : args)
            tuple.fields.push_back(expression(arg, env));
        if (node->stack)
            return stackTuple(node, tuple.fields);
        return tuple;
    }
    case Op::Block:
        return blockValue(args, env);
    case Op::Case:
    case Op::If:
        return selection(node, env);
    case Op::Receive:
        reject(loc, "receive requires a terminal position");
    default:
        reject(loc, "unsupported expression in " + label(current->source.sourceKey));
    }
}

void Emitter::finish(const Value& value, const Loc& loc) {
    if (!afterScopes.empty())
        return completeScope(&value, nullptr, loc);
    if (current->callerSlot()) {
        if (value.data != current->function->getArg(0) || !value.type ||
            !equal(value.type, current->payload))
            reject(loc, "local result was not constructed directly in its caller's slot");
        unwind();
        b.CreateRet(b.getInt32(Success));
        return;
    }
    if (value.kind == Value::Command && current->command)
        return finish(Value::ok(value.data, atomValue("ok")), loc);
    if (value.kind == Value::Atom && current->command)
        return finish(Value::ok(b.getInt32(Success), value), loc);
    auto* result = &value;
    if (value.kind == Value::Result) {
        if (!current->tagged)
            reject(loc, "unexpected tagged result");
        if (value.fields.empty()) {
            stop(value.data);
            return;
        }
        auto* failed = block("error.result");
        branch(b.CreateIsNull(value.data), failed);
        failBlock(failed, value.data);
        result = &value.fields.front();
    } else if (current->tagged)
        reject(loc, "missing Result tag");
    if (current->payload->kind == K::Product) {
        storeFields(*result, current->payload, current->function->getArg(0), loc);
        unwind();
        b.CreateRet(b.getInt32(Success));
        return;
    }
    auto* physical = pack(*result, current->payload, loc);
    transfer(*result, loc);
    unwind();
    b.CreateAlignedStore(physical, current->function->getArg(0), llvm::Align(1));
    b.CreateRet(b.getInt32(Success));
}

void Emitter::sequence(const RuntimeNodes& body, Env& env) {
    if (body.empty())
        reject(current->source.loc, "empty body");
    for (size_t i = 0; i < body.size(); ++i) {
        const auto& statement = body[i];
        const bool match = statement->op == Op::Match;
        const auto& call = match ? statement->args.at(1) : statement;
        if (call->yields() || mayWait(call)) {
            RuntimeNodes rest(body.begin() + i + 1, body.end());
            if (call->yields())
                return yield(call, match ? statement->args.at(0) : RuntimeNode{}, rest, env);
            return invoke(call, match ? statement->args.at(0) : RuntimeNode{}, rest, env);
        }
        if (i + 1 < body.size())
            discard(statement, expression(statement, env, false));
    }
    const auto& tail = body.back();
    if (tail->op == Op::Block)
        return sequence(tail->args, env);
    if (tail->op == Op::Receive)
        return receive(tail, env);
    if (tail->op == Op::Try)
        return protectedSequence(tail, env);
    if (tail->op == Op::Case) {
        auto scrutinee = expression(tail->args.at(0), env);
        return clauses(tail->clauses, {scrutinee}, env);
    }
    if (tail->op == Op::If)
        return clauses(tail->clauses, {}, env);
    if (tail->op == Op::Call && tail->target && tail->tail && &target(tail) == current) {
        auto args = arguments(tail, *current, env);
        if (args.size() != loopArgs.size())
            reject(tail->loc, "tail-call ABI mismatch");
        for (size_t i = 0; i < args.size(); ++i)
            loopArgs[i]->addIncoming(args[i], b.GetInsertBlock());
        b.CreateBr(head);
        operations.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                                {"source", tail->loc.str()},
                                                {"loop", active ? "bounded" : "checked"},
                                                {"value_id", tail->valueId},
                                                {"operation", "tail loop"},
                                                {"tail", true}});
        return;
    }
    if (tail->op == Op::Call && tail->target && tail->tail && !stackPlans.empty()) {
        auto& callee = target(tail);
        bool forward = current->callerSlot() && callee.callerSlot();
        bool scalar = !current->callerSlot() && !callee.callerSlot() && !current->tagged &&
                      !callee.tagged &&
                      (simpleInt(current->payload) || current->payload->kind == K::Float) &&
                      equal(current->payload, callee.payload);
        bool direct = (forward || scalar) &&
                      callee.function->getFunctionType() == current->function->getFunctionType();
        stackTails[current->function].push_back({callee.function, tail->loc, direct});
        if (direct) {
            // Neither a caller-owned object nor an unchanged scalar ABI
            // needs a return continuation. A tail hint is insufficient at -O0.
            V* dest = current->function->getArg(0);
            auto args = arguments(tail, callee, env, &dest);
            if (!owners.empty() || !afterScopes.empty() || dest != current->function->getArg(0))
                reject(tail->loc, "cannot transfer the result destination before cleanup");
            args.insert(args.begin(), {dest, runtimeContext});
            auto* status = b.CreateCall(callee.function, args);
            status->setTailCallKind(llvm::CallInst::TCK_MustTail);
            b.CreateRet(status);
            operations.push_back(llvm::json::Object{
                {"function", current->function->getName().str()},
                {"source", tail->loc.str()},
                {"value_id", tail->valueId},
                {"operation", forward ? "forward caller slot" : "forward scalar result"},
                {"tail", true}});
            return;
        }
    }
    finish(expression(tail, env), tail->loc);
}

// Acyclic calls may adapt the output representation after return. A cycle
// containing such an adapter would grow the worker stack at every turn.
void Emitter::checkTailCycles() const {
    for (const auto& [caller, calls] : stackTails) {
        for (const auto& edge : calls) {
            if (edge.direct)
                continue;
            std::set<llvm::Function*> visited;
            std::vector<llvm::Function*> pending{edge.callee};
            while (!pending.empty()) {
                auto* fn = pending.back();
                pending.pop_back();
                if (fn == caller)
                    reject(edge.loc, "recursive tail transfer requires a compatible ABI");
                if (!visited.insert(fn).second)
                    continue;
                if (auto it = stackTails.find(fn); it != stackTails.end())
                    for (const auto& next : it->second)
                        pending.push_back(next.callee);
            }
        }
    }
}
} // namespace ebi::aot
