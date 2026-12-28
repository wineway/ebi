#include "ebi/checker.hpp"
#include "ebi/generics.hpp"
#include "ebi/records.hpp"

#include <algorithm>

namespace ebi {
namespace {
bool monadInterface(const std::string& name) {
    return name == "monad" || name == "monad_fail";
}
std::string receiver(const Ty& head) {
    return head->module.empty() ? head->name : head->module + ":" + head->name + "/1";
}
Node generated(Program& program, Op op, const Loc& loc, std::string text = {}, Nodes args = {}) {
    auto x = node(op, loc, std::move(text), std::move(args));
    x->valueId = ++program.nextValueId;
    return x;
}
// Field bindings select on the source of the saved result, never on the
// reconstructed record or its inherited projections.
Node stepInput(const Node& edge) {
    auto& subject = edge->args.front();
    if (edge->maybeStep != MaybeStep::Field)
        return subject;
    auto& body = subject->args[1]->args;
    return body[body.size() - 2]->args[1];
}

} // namespace

// This pass collects named type evidence, not values. In particular a
// statically impossible prefix may erase a later step before the ordered
// checker sees it. Never create obligations, consume owners or instantiate
// functions on that edge. Unknown results are left to ordinary inference.
struct Checker::StepDeclarations {
    Checker& checker;
    Env env;

    void remember(const Node& pattern, const Ty& type, bool shadow = false) {
        if (shadow)
            walk(pattern, [&](const Node& p) {
                if (p->op == Op::Var)
                    env.bindings.erase(p->text);
            });
        if (pattern->op == Op::Var && pattern->text != "_" && type)
            env.bindings.try_emplace(pattern->text, Binding{type, 0});
        if (pattern->op == Op::Match)
            for (auto& p : pattern->args)
                remember(p, type);
        if (type && (pattern->op == Op::Tuple || pattern->op == Op::Cons))
            for (size_t i = 0; i < pattern->args.size(); ++i)
                remember(pattern->args[i], patternField(type, i));
    }

    Ty sequence(const Nodes& body, bool producer) {
        for (auto& x : body)
            if (x != body.back() && x->op == Op::Match)
                expression(x);
        return expression(body.back(), producer);
    }

    Ty expression(const Node& x, bool producer = false) {
        switch (x->op) {
        case Op::Var:
            if (auto it = env.bindings.find(x->text); it != env.bindings.end())
                return it->second.type;
            return {};
        case Op::Call:
            if (x->recordField) {
                auto t = expression(x->args.back());
                if (!t)
                    t = x->args.back()->sourceConstraint;
                return t ? patternField(t, x->recordField->slot) : Ty{};
            }
            if (producer && x->target && x->target->sig && x->target->sig->output->kind == K::Hkt) {
                checker.maybe->producers.insert(x);
                if (auto t = declaredCallType(x, env))
                    return t;
                return checker.maybeStepHint(x);
            }
            [[fallthrough]];
        case Op::Ref:
            return declaredCallType(x, env);
        case Op::Apply:
            if (auto t = expression(x->args.front());
                t && base(t)->kind == K::Fun && !base(t)->args.empty())
                return base(t)->args.back();
            return {};
        case Op::Tuple: {
            if (x->sourceConstraint)
                return x->sourceConstraint;
            Types fields;
            for (auto& arg : x->args) {
                auto field = expression(arg);
                fields.push_back(field ? field : ty(K::Any));
            }
            return ty(K::Product, {}, std::move(fields));
        }
        case Op::Match: {
            auto t = expression(x->args.at(1), producer);
            remember(x->args.front(), t, x->text == ":=");
            return t;
        }
        case Op::Block:
            return sequence(x->args, producer);
        case Op::Case:
            if (scopedMatch(x)) {
                auto inner = *this;
                return inner.layer(x, nullptr);
            }
            [[fallthrough]];
        case Op::If:
        case Op::Try:
        case Op::Receive: {
            Types results;
            auto branches = [&](const Clauses& clauses, const Ty& input = {}) {
                for (auto& c : clauses) {
                    auto arm = *this;
                    if (input && !c.patterns.empty())
                        arm.remember(c.patterns.front(), input);
                    results.push_back(arm.sequence(c.body, producer));
                }
            };
            if (x->op == Op::Try) {
                auto body = *this;
                auto result = body.expression(x->args.front(), producer && x->clauses.empty());
                if (x->clauses.empty())
                    results.push_back(result);
                else
                    branches(x->clauses, result);
                branches(x->args.at(1)->clauses);
            } else {
                branches(x->clauses, x->op == Op::Case ? expression(x->args.front()) : Ty{});
                if (x->op == Op::Receive && !x->args.empty()) {
                    auto timeout = *this;
                    results.push_back(timeout.expression(x->args.back(), producer));
                }
            }
            if (std::ranges::contains(results, Ty{}))
                return {};
            return unionOf(std::move(results));
        }
        default:
            return {};
        }
    }

    // Nested layers have their own receiver. Only their result type can
    // contribute to the enclosing layer. They receive no hints from it.
    Ty layer(Node edge, MaybeContext* context) {
        Ty nested;
        bool conditional = false;
        for (;;) {
            auto step = edge->maybeStep;
            if (step == MaybeStep::Match || step == MaybeStep::Bind || step == MaybeStep::Field) {
                conditional = true;
                auto rhs = stepInput(edge);
                auto t = expression(rhs, context != nullptr);
                auto app = checker.monadApplication(t, rhs->loc);
                if (context) {
                    if (step != MaybeStep::Match && !context->arrow)
                        context->arrow = edge->loc;
                    checker.selectMonad(app, rhs->loc);
                    if (edge->finalStep && context->head)
                        fail(edge->loc,
                             "E_MONAD_TAIL: a Monad match requires a following result expression");
                } else if (app)
                    nested = app;
                if (step != MaybeStep::Field)
                    remember(edge->clauses.front().patterns.front(), app ? app->args.front() : t,
                             step == MaybeStep::Bind);
            }
            auto& body = edge->clauses.front().body;
            auto& last = body.back();
            for (auto& item : body)
                if (item != last && item->op == Op::Match)
                    expression(item);
            if (last->op == Op::Case && last->text == "?=") {
                edge = last;
                continue;
            }
            if (context) {
                context->tail = last;
                return {};
            }
            if (conditional && !nested)
                return {};
            auto result = expression(last);
            if (nested && !checker.monadApplication(result, last->loc))
                return withArgs(nested, {ty(K::Any)});
            return result;
        }
    }
};

Ty Checker::monadApplication(const Ty& type, const Loc& at) const {
    if (!type)
        return {};
    auto t = type->application ? type : base(type);
    auto app = t->application ? t->application : t->kind == K::Hkt ? t : Ty{};
    if (!app)
        return {};
    auto registered = [&](const Ty& a) {
        if (a->kind != K::Hkt || a->args.size() != 1)
            return false;
        if (a->module.empty())
            return current->sig && current->sig->interfaces.contains(a->name) &&
                   monadInterface(current->sig->interfaces.at(a->name));
        auto& owner = program.modules.at(a->module);
        return std::ranges::any_of(owner.behaviours, [&](const Behaviour& b) {
            return monadInterface(b.name) && b.constructor == Key{a->name, 1};
        });
    };
    if (app->kind == K::Union && std::ranges::any_of(app->args, registered))
        fail(at, "E_HKT_MISMATCH: ambiguous Monad alternatives " + receiver(app->args[0]) +
                     " and " + receiver(app->args[1]) + ", supply a named signature");
    return registered(app) ? app : Ty{};
}

void Checker::selectMonad(const Ty& app, const Loc& at) {
    if (!app)
        return;
    auto& chosen = maybe->head;
    if (!chosen) {
        chosen = withArgs(app, {});
        maybe->selected = at;
        auto expected = monadApplication(maybe->expected, at);
        if (expected && (expected->name != app->name || expected->module != app->module))
            fail(at,
                 "E_HKT_MISMATCH: maybe expected " + receiver(expected) + ", got " + receiver(app));
    } else if (chosen->module != app->module || chosen->name != app->name) {
        fail(at, "E_HKT_MISMATCH: maybe selected " + receiver(chosen) + " at " +
                     maybe->selected.str() + ", got " + receiver(app));
    }
}

void Checker::checkMaybeResult(const Node& e, const Ty& result) {
    if (result->kind == K::Bottom)
        return;
    if (auto app = monadApplication(result, e->loc))
        return selectMonad(app, e->loc);
    // Explicit constructors may use the selected result context. Never add
    // an implicit call to pure, including when no result hint is available.
    auto& head = maybe->head;
    if (!head->module.empty() && subtype(base(result), applyConstructor(program, head, ty(K::Any))))
        return;
    fail(e->loc,
         "E_MONAD_RESULT: expected a result of " + receiver(head) + ", got " + show(result));
}

Ty Checker::maybeStepHint(const Node& input) const {
    // Supply only the missing constructor of a polymorphic operation. A
    // literal subject cannot acquire a Monad from the result type.
    if (!input->target || !input->target->sig || input->op != Op::Call)
        return {};
    auto& sig = *input->target->sig;
    if (sig.output->kind != K::Hkt || !sig.interfaces.contains(sig.output->name) ||
        !monadInterface(sig.interfaces.at(sig.output->name)))
        return {};
    auto head = maybe->head ? maybe->head : monadApplication(maybe->expected, input->loc);
    if (!head)
        return {};
    return head->module.empty() ? withArgs(head, {ty(K::Bottom)})
                                : applyConstructor(program, head, ty(K::Bottom));
}

void Checker::maybeOperation(const Node& call, const std::string& missing) {
    auto& head = maybe->head;
    if (head->module.empty()) {
        call->module = head->name;
        call->moduleVariable = true;
        if (call->text == "fail") {
            current->failureRequirements.try_emplace(head->name, call->loc, missing);
            call->abstractCall = std::make_shared<Signature>(
                call->loc, Types{ty(K::Atom)}, withArgs(head, {ty(K::Var, "$Failure")}));
        } else {
            resolveOperation(program, *current, call);
        }
        return;
    }
    call->module = head->module;
    if (call->text == "fail")
        requireMonadFail(program, head, call->loc, missing);
    auto f = program.lookup(head->module, {call->text, static_cast<int>(call->args.size())});
    if (!f || !f->sig || f->external || f->erased() || (!f->exported && !f->checkedExport))
        fail(call->loc,
             "E_BEHAVIOUR_CALLBACK: no checked target " + call->module + ":" + call->text);
    if (current->pure() && !f->pure())
        fail(call->loc, "verified function cannot call ordinary " + f->name());
    call->target = f;
    current->calls.insert(f);
}

void Checker::maybeFailure(const Node& e, const std::string& missing) {
    auto& miss = e->clauses.back().body.front();
    if (miss->op != Op::Var)
        return;
    const auto loc = e->clauses.front().patterns.front()->loc;
    auto reason = generated(program, Op::Atom, loc, "pattern_mismatch");
    miss = generated(program, Op::Call, loc, "fail", {reason});
    maybeOperation(miss, missing);
}

Ty Checker::maybeBlock(const Node& e, Env& outer, const Ty& hint) {
    auto env = outer;
    if (e->text != "maybe")
        return maybeStatement(e, env, hint);
    auto before = fresh;
    MaybeContext context{{}, hint};
    auto parent = std::exchange(maybe, &context);
    // Inspect just this lexical layer. Declared operations can select a
    // receiver even past a statically failing prefix or before the generic
    // operation that needs it. Other inputs contribute their actual types
    // as the ordered pattern environments become available.
    StepDeclarations{*this, {env.bindings}}.layer(e, &context);
    auto result = maybeStatement(e, env, hint);
    if (context.arrow && !context.head)
        fail(*context.arrow, "E_MONAD_CONTEXT: <- requires a named Monad step in this maybe");
    maybe = parent;
    // The complete block is one private scope even after bind/2 replaces
    // the root case. Resolve old versions before changing source spellings.
    walk(e, [&](const Node& x) {
        if (x->binding > before)
            privateBindings.insert(x->binding);
        for (auto& merge : x->merges)
            if (merge.binding > before)
                privateBindings.insert(merge.binding);
    });
    return result;
}

Ty Checker::maybeStatement(const Node& e, Env& env, const Ty& hint) {
    auto step = e->maybeStep;
    bool pending = step == MaybeStep::Match || step == MaybeStep::Bind || step == MaybeStep::Field;
    auto subject = stepInput(e);
    Nodes prefix;
    Node version, block;
    if (step == MaybeStep::Field) {
        version = e->args.front();
        block = version->args[1];
        prefix.assign(block->args.begin(), block->args.end() - 2);
        for (auto& save : prefix) {
            infer(save, env);
            maybe->checked.insert(save);
        }
    }
    auto input = infer(subject, env);
    auto app = pending ? monadApplication(input, subject->loc) : Ty{};
    if (pending) {
        selectMonad(app, subject->loc);
        if (e->finalStep && maybe->head)
            fail(e->loc, "E_MONAD_TAIL: a Monad match requires a following result expression");
        e->maybeStep = step == MaybeStep::Bind ? MaybeStep::Shadow : MaybeStep::Local;
    }
    if (!app && !version) {
        if (e->maybeStep == MaybeStep::Shadow) {
            // The RHS used the old bindings. Repeated names within the
            // pattern are comparisons against its own first occurrence.
            walk(e->clauses.front().patterns.front(), [&](const Node& p) {
                if (p->op == Op::Var)
                    if (auto old = env.bindings.extract(p->text))
                        env.priorVersions.emplace(old.mapped().id, std::move(old.mapped()));
            });
        }
        return conditionalMatch(e, env, hint);
    }
    maybe->checked.insert(subject);
    if (!app) {
        // Plain field updates retain the ordinary checked reconstruction.
        auto body = std::move(e->clauses.front().body);
        body.insert(body.begin(), version);
        e->op = Op::Block;
        e->text.clear();
        e->args = std::move(body);
        e->clauses.clear();
        return sequence(e->args, env, hint);
    }
    auto callback = generated(program, Op::Lambda, e->loc, "maybe");
    callback->continuation = true;
    Node parameter;
    Nodes body;
    if (version) {
        // Save siblings before E. Only the delivered payload and these
        // projections cross the callback boundary, never a reread of R0.
        parameter = block->args[block->args.size() - 2]->args.front();
        version->args[1] = block->args.back();
        version->recordField = block->recordField;
        body = std::move(e->clauses.front().body);
        body.insert(body.begin(), version);
    } else {
        auto& pattern = e->clauses.front().patterns.front();
        if (pattern->op == Op::Var &&
            (step == MaybeStep::Bind || !env.bindings.contains(pattern->text))) {
            parameter = pattern;
            body = std::move(e->clauses.front().body);
        } else {
            auto name = "_EbiPayload$" + std::to_string(e->valueId);
            parameter = generated(program, Op::Var, e->loc, name);
            auto value = generated(program, Op::Var, e->loc, name);
            auto match = generated(program, Op::Case, e->loc, "?=", {value});
            match->maybeStep = e->maybeStep;
            match->clauses = std::move(e->clauses);
            body.push_back(match);
        }
    }
    callback->clauses.push_back({e->loc, {parameter}, {}, std::move(body)});
    e->clauses.clear();
    e->maybeStep = MaybeStep::None;
    Node bind = e;
    if (version) {
        bind = generated(program, Op::Call, e->loc);
        bind->recordField = block->recordField;
        prefix.push_back(bind);
        e->op = Op::Block;
        e->text.clear();
        e->args = std::move(prefix);
    }
    bind->op = Op::Call;
    bind->text = "bind";
    bind->args = {subject, callback};
    maybeOperation(bind);
    return version ? sequence(e->args, env, hint) : inferNode(e, env, hint);
}
} // namespace ebi
