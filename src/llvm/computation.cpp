#include "emitter.hpp"

namespace ebi::aot {

// Only split a strict operation when one of its operands can suspend inside
// a try. Earlier operands must already have run when that try begins. Keep
// their logical values with the success continuation, so the original
// operation can consume them after resumption without replaying effects.
void Emitter::bindOperands(llvm::ArrayRef<RuntimeNode> args, Env& env,
                           llvm::function_ref<void(Env&)> ready) {
    if (resumableTries.empty())
        return ready(env);
    while (!args.empty() && !resumableTries.contains(args.back().get()))
        args = args.drop_back();
    while (!args.empty()) {
        const auto& arg = args.front();
        if (resumableTries.contains(arg.get())) {
            return bindExpression(arg, env, [&](const Value& value, Env& local) {
                local.evaluated.emplace(arg.get(), value);
                bindOperands(args.drop_front(), local, ready);
            });
        }
        // A literal atom may name a conversion or a tuple constructor.
        // It carries no effects or bindings to save across a wait.
        if (arg->op != Op::Atom) {
            auto value = expression(arg, env);
            if (!value)
                return;
            env.evaluated.emplace(arg.get(), std::move(*value));
        }
        args = args.drop_front();
    }
    ready(env);
}

// A synchronous bind simply falls through on the normal SSA edge. For a
// suspending expression, emit the consumer in each segment that returns a
// value. No LLVM operand from the old segment is captured by the consumer.
void Emitter::bindExpression(const RuntimeNode& node, Env& env, OnSuccess next, bool discarded) {
    if (!resumableTries.contains(node.get())) {
        if (auto value = expression(node, env, !discarded))
            next(*value, env);
        return;
    }

    const auto& args = node->args;
    if (node->op == Op::Try)
        return bindScope(node, env, next, discarded);
    if (node->op == Op::Block)
        return bindBlock(args, env, next);
    if (node->op == Op::Match) {
        return bindExpression(args[1], env, [&](const Value& value, Env& local) {
            pattern(args[0], value, local, nullptr);
            if (!discarded && value.kind == Value::Command && args[0]->op == Op::Atom &&
                args[0]->text == "ok")
                return next(atomValue("ok"), local);
            next(value, local);
        });
    }
    if (node->op == Op::Case || node->op == Op::If) {
        auto select = [&](const Values& inputs, Env& outer) {
            const auto miss = node->op == Op::If ? IfClause : CaseClause;
            dispatchClauses(node->clauses, inputs, outer, miss, [&](size_t arm, Env& local) {
                bindBlock(node->clauses[arm].body, local, [&](const Value& value, Env& bindings) {
                    for (const auto& merge : node->merges) {
                        auto source = merge.inputs.find(arm);
                        if (source == merge.inputs.end())
                            continue;
                        auto it = bindings.names.find(source->second);
                        if (it == bindings.names.end())
                            reject(node->loc, "missing binding on a resumed selection path");
                        bindings.names.insert_or_assign(merge.binding, it->second);
                    }
                    next(value, bindings);
                });
            });
        };
        if (node->op == Op::If)
            return select({}, env);
        return bindExpression(args.front(), env,
                              [&](const Value& value, Env& local) { select({value}, local); });
    }
    if (node->op == Op::BinaryOp && (node->text == "andalso" || node->text == "orelse")) {
        reportOperation(node, false);
        return bindExpression(args[0], env, [&](const Value& value, Env& local) {
            if (value.kind != Value::Bool)
                reject(args[0]->loc, "expected a boolean condition");
            auto* rhs = block("rhs");
            auto* skip = block("short.skip");
            bool conjunction = node->text == "andalso";
            b.CreateCondBr(value.data, conjunction ? rhs : skip, conjunction ? skip : rhs);
            auto incoming = owners;
            b.SetInsertPoint(skip);
            auto skipped = local;
            next({Value::Bool, b.getInt1(!conjunction)}, skipped);
            owners = std::move(incoming);
            b.SetInsertPoint(rhs);
            bindExpression(args[1], local, next);
        });
    }
    bindOperands(args, env, [&](Env& local) {
        if (auto value = expression(node, local))
            next(*value, local);
    });
}

// Unlike a function return, the protected scrutinee of try/of also passes
// the body's lexical bindings to the of clauses.
void Emitter::bindBlock(llvm::ArrayRef<RuntimeNode> body, Env& env, OnSuccess next) {
    if (body.empty())
        reject(current->source.loc, "empty expression block");
    for (; !body.empty(); body = body.drop_front()) {
        const auto& term = body.front();
        const bool match = term->op == Op::Match;
        const auto& rhs = match ? term->args.at(1) : term;
        auto resume = [&](const Value& result, Env& local) {
            if (body.size() == 1)
                return next(result, local);
            if (term->op != Op::Try)
                discard(term, result);
            bindBlock(body.drop_front(), local, next);
        };
        if (rhs->yields() || mayWait(rhs) || (term->op == Op::Receive && body.size() == 1)) {
            return bindScope(rhs, env, [&](const Value& result, Env& local) {
                if (match)
                    pattern(term->args.front(), result, local, nullptr);
                resume(result, local);
            });
        }
        if (body.size() == 1 || resumableTries.contains(term.get()))
            return bindExpression(term, env, resume, body.size() > 1);
        if (!emitStatement(term, env))
            return;
    }
}
} // namespace ebi::aot
