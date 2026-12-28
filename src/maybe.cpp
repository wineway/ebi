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
    std::map<std::string, Ty> known;
    for (auto& [name, binding] : env.bindings)
        known.emplace(name, binding.type);
    auto declared = [&](const Node& x) -> Ty {
        auto variable = [&](const Node& v) -> Ty {
            if (v->op == Op::Var && known.contains(v->text))
                return known.at(v->text);
            return {};
        };
        if (x->op == Op::Call && x->abstractCall)
            return x->abstractCall->output;
        if (x->op == Op::Call && x->target && x->target->sig) {
            auto& output = x->target->sig->output;
            // A free receiver in the callee's declaration is not the
            // caller's constructor of the same spelling.
            if (output->kind != K::Hkt)
                return output;
        }
        if (x->op == Op::Apply)
            if (auto f = variable(x->args.front());
                f && base(f)->kind == K::Fun && !base(f)->args.empty())
                return base(f)->args.back();
        return variable(x);
    };
    auto remember = [&](const Node& pattern, Ty t, bool shadow) {
        if (shadow)
            walk(pattern, [&](const Node& p) {
                if (p->op == Op::Var)
                    known.erase(p->text);
            });
        if (pattern->op == Op::Var && pattern->text != "_" && t)
            known.try_emplace(pattern->text, t);
    };
    for (auto edge = e;;) {
        auto step = edge->maybeStep;
        if (step == MaybeStep::Match || step == MaybeStep::Bind || step == MaybeStep::Field) {
            auto rhs = stepInput(edge);
            if (step != MaybeStep::Match && !context.arrow)
                context.arrow = edge->loc;
            auto t = declared(rhs);
            auto app = monadApplication(t, rhs->loc);
            selectMonad(app, rhs->loc);
            if (edge->finalStep && context.head)
                fail(edge->loc,
                     "E_MONAD_TAIL: a Monad match requires a following result expression");
            if (step != MaybeStep::Field)
                remember(edge->clauses.front().patterns.front(), app ? app->args.front() : t,
                         step == MaybeStep::Bind);
        }
        auto& body = edge->clauses.front().body;
        for (auto& item : body)
            if (item->op == Op::Match)
                remember(item->args[0], declared(item->args[1]), item->text == ":=");
        auto last = body.back();
        if (last->op != Op::Case || last->text != "?=") {
            context.tail = last;
            break;
        }
        edge = last;
    }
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
    auto input = infer(subject, env, pending ? maybeStepHint(subject) : Ty{});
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
