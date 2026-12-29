#include "ebi/checker.hpp"
#include "ebi/generics.hpp"
#include "ebi/heap.hpp"
#include "ebi/numbers.hpp"
#include "ebi/records.hpp"
#include "map_types.hpp"

#include <algorithm>

namespace ebi {
namespace {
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

// Map keys and bit sizes are expressions. Save any outer reference
// before the corresponding value position can shadow the same name.
// A size read after a new binder instead resolves in the pattern.
void shadowPattern(const Node& pattern, Env& env) {
    auto& args = pattern->args;
    if (pattern->op == Op::Var) {
        if (auto old = env.bindings.extract(pattern->text))
            env.priorVersions.emplace(old.mapped().id, std::move(old.mapped()));
    } else if (pattern->op == Op::Field || pattern->op == Op::Segment) {
        auto value = pattern->op == Op::Field ? 1 : 0;
        if (args.size() == 2)
            walk(args[1 - value], [&](const Node& read) {
                if (read->op == Op::Var)
                    if (auto it = env.bindings.find(read->text); it != env.bindings.end())
                        read->binding = it->second.id;
            });
        shadowPattern(args[value], env);
    } else
        for (auto& part : args)
            shadowPattern(part, env);
}

} // namespace

// This pass collects named type evidence, not values. In particular a
// statically impossible prefix may erase a later step before the ordered
// checker sees it. Never create obligations, consume owners or instantiate
// functions on that edge. Unknown results are left to ordinary inference.
struct Checker::StepDeclarations {
    struct Producer {
        Node call;
        std::string name;
        Types inputs;
        bool selected{};
    };
    using Results = std::map<Ty, Producer>;
    Checker& checker;
    Env env;
    Results& pending;
    std::map<Ty, const Signature*> references;

    // A nested ordinary maybe can contribute its final result if no
    // earlier match can instead return a different, complete subject.
    bool remember(const Node& pattern, const Ty& type, bool shadow = false) {
        std::set<std::string> seen;
        return remember(pattern, type, shadow ? &seen : nullptr);
    }

    bool remember(const Node& pattern, const Ty& type, std::set<std::string>* seen) {
        if (pattern->op == Op::Var) {
            if (seen && seen->insert(pattern->text).second)
                env.bindings.erase(pattern->text);
            return pattern->text == "_" ||
                   env.bindings.try_emplace(pattern->text, Binding{type ? type : ty(K::Any), 0})
                       .second;
        }
        bool total = pattern->op == Op::Match;
        if (total) {
            for (auto& p : pattern->args)
                total &= remember(p, type, seen);
        } else if (pattern->op == Op::Map) {
            total = type && subtype(type, ty(K::Map));
            for (auto& item : pattern->args) {
                if (item->op != Op::Field)
                    return false;
                auto key = expression(item->args[0]);
                auto value = type && key ? requiredMapField(type, key) : Ty{};
                total &= !!value;
                if (type && key && !value)
                    value = lookup(type, key);
                total &= remember(item->args[1], value, seen);
            }
        } else if (pattern->op == Op::Tuple || pattern->op == Op::Cons) {
            auto shape = type ? base(type) : ty(K::Any);
            total = shape->kind == (pattern->op == Op::Tuple ? K::Product : K::Cons) &&
                    shape->args.size() == pattern->args.size();
            // A tagged pattern can project its payload only from
            // matching alternatives. The tag cannot supply a receiver.
            if (shape->kind == K::Union)
                shape = meet(shape, checker.shape(pattern, env, false));
            for (size_t i = 0; i < pattern->args.size(); ++i)
                total &= remember(pattern->args[i], field(shape, i), seen);
        } else if (pattern->op == Op::Binary) {
            for (auto& part : pattern->args)
                remember(part->args.front(), {}, seen);
        }
        return total;
    }

    void prefix(const Nodes& body) {
        for (auto& x : body)
            if (x != body.back() && (x->op == Op::Match || x->op == Op::Block || x->op == Op::If ||
                                     (x->op == Op::Case && !scopedMatch(x))))
                expression(x);
    }

    Ty sequence(const Nodes& body, bool producer) {
        prefix(body);
        return expression(body.back(), producer);
    }

    // Merge declared types only. Checker::merge also creates real binding
    // identities and proof facts, neither of which belongs to this pass.
    void publish(const std::vector<Env>& arms) {
        if (arms.empty())
            return;
        for (auto& [name, _] : arms.front().bindings) {
            auto prior = env.bindings.find(name);
            bool changed = prior == env.bindings.end();
            Types types;
            for (auto& arm : arms) {
                auto it = arm.bindings.find(name);
                if (it == arm.bindings.end())
                    break;
                types.push_back(it->second.type);
                changed = changed || it->second.type != prior->second.type;
            }
            if (changed && types.size() == arms.size())
                env.bindings.insert_or_assign(name, Binding{choice(std::move(types)), 0});
        }
    }

    Ty lambda(const Node& x, bool producer = false, const Ty& expected = {}) {
        Types results;
        for (auto& clause : x->clauses) {
            auto inner = *this;
            for (size_t i = 0; i < clause.patterns.size(); ++i) {
                auto t = expected && i + 1 < expected->args.size() ? expected->args[i] : ty(K::Any);
                inner.remember(clause.patterns[i], t, true);
            }
            auto t = inner.sequence(clause.body, producer);
            if (!t)
                return {};
            results.push_back(t);
        }
        return function(Types(x->clauses.front().patterns.size(), ty(K::Any)),
                        choice(std::move(results)));
    }

    // A data variable can be returned unchanged, including through a
    // tuple or a callback result. Only positions contributing the entire
    // step result can pass the layer's receiver to a generic producer.
    Ty returned(const Node& call, const Signature& sig, const Ty& output, bool producer,
                size_t first = 0, const Types& known = {}) {
        if (pending.contains(output) || !contains(output, K::Var) ||
            sig.inputs.size() + first != call->args.size())
            return output;
        Subst actual;
        auto selected = [&](const Ty& formal) {
            return producer && !output->origins.selected && output->kind == K::Var &&
                   formal->kind == K::Var && formal->name == output->name;
        };
        auto collect = [&](auto&& self, const Ty& formal, const Ty& value) -> void {
            if (!value)
                return;
            if (formal->kind == K::Hkt) {
                auto head = constructorApplication(value);
                if (head && head->args.size() == 1)
                    self(self, formal->args.at(0), head->args.front());
                return;
            }
            auto input = base(formal), arg = base(value);
            if (input->kind == arg->kind && input->args.size() == arg->args.size()) {
                if (input->kind == K::Fun && !input->args.empty())
                    return self(self, input->args.back(), arg->args.back());
                if (input->kind == K::Product) {
                    for (size_t i = 0; i < input->args.size(); ++i)
                        self(self, input->args[i], arg->args[i]);
                    return;
                }
            }
            // Reuse argument inference for data, including lists and
            // tagged unions. Index proofs and open receiver constraints
            // belong to the ordered checker, even on an unreachable edge.
            if (!dependent(formal) && !contains(formal, K::Value) && !contains(formal, K::Hkt))
                checker.unify(formal, value, call, actual, env);
        };
        std::vector<std::pair<Ty, Node>> callbacks;
        auto argument = [&](auto&& self, const Ty& formal, const Node& arg) -> void {
            if (!contains(formal, K::Var))
                return;
            auto input = base(formal);
            if (input->kind == K::Product && arg->op == Op::Tuple && !arg->sourceConstraint &&
                input->args.size() == arg->args.size()) {
                for (size_t i = 0; i < arg->args.size(); ++i)
                    self(self, input->args[i], arg->args[i]);
            } else if (input->kind == K::Fun && !input->args.empty() && arg->op == Op::Lambda)
                callbacks.emplace_back(input, arg);
            else
                collect(collect, input, expression(arg, selected(input)));
        };
        for (size_t i = 0; i < sig.inputs.size(); ++i)
            if (i < known.size() && known[i])
                collect(collect, sig.inputs[i], known[i]);
            else
                argument(argument, sig.inputs[i], call->args[i + first]);
        // A callback can return an input unchanged. Its parameter types
        // can be fixed by data arguments on either side of the callback.
        for (auto& [input, arg] : callbacks)
            collect(collect, input,
                    lambda(arg, selected(input->args.back()), substitute(input, actual)));
        return actual.empty() ? output : substitute(output, actual);
    }

    // An index or map key can itself be a projection, a calculation, or
    // an earlier binding. Use the ordinary mathematical result domain.
    // Checking an erased continuation must never evaluate an operand or
    // request a division, subtraction or termination proof.
    Ty arithmetic(const Node& x) {
        auto left = expression(x->args.front());
        if (!left || !subtype(left, range({}, {})))
            return {};
        if (x->args.size() == 1)
            return x->text == "not" ? Ty{} : integerResult(x->text, left);
        auto right = expression(x->args.back());
        if (!right || !subtype(right, range({}, {})))
            return {};
        return integerResult(x->text, left, right);
    }

    Ty primitive(const Node& x, bool producer) {
        auto arity = x->args.size();
        if ((arity == 1 && (x->text == "error" || x->text == "throw" || x->text == "exit")) ||
            (arity == 2 && x->text == "error"))
            return ty(K::Bottom);
        if ((x->text == "abs" && arity == 1) ||
            ((x->text == "min" || x->text == "max") && arity == 2))
            return arithmetic(x);
        if (arity == 1 && (x->text == "tuple_size" || x->text == "size" || x->text == "length")) {
            auto t = expression(x->args.front());
            if (x->text == "length") {
                if (auto n = checker.sizeOf(x->args.front(), env))
                    return n;
                return t ? lengthOf(t) : Ty{};
            }
            return t ? tupleSizeType(t) : Ty{};
        }
        if (x->text == "map_get" && arity == 2) {
            auto key = expression(x->args[0]);
            auto map = expression(x->args[1]);
            return key && map ? lookup(map, key) : Ty{};
        }
        if (x->text == "element" && arity == 2) {
            auto i = expression(x->args[0]);
            if (!i || i->kind != K::Integer || *lower(i) <= 0 || !lower(i)->fits_ulong_p())
                return {};
            auto slot = lower(i)->get_ui() - 1;
            auto& tuple = x->args[1];
            if (tuple->op == Op::Tuple && !tuple->sourceConstraint && slot < tuple->args.size())
                return expression(tuple->args[slot], producer);
            auto t = expression(tuple);
            return t && (base(t)->kind == K::Product || base(t)->kind == K::Union) ? field(t, slot)
                                                                                   : Ty{};
        }
        if ((x->text == "hd" || x->text == "tl") && arity == 1) {
            auto& subject = x->args.front();
            auto slot = x->text == "hd" ? 0 : 1;
            if (subject->op == Op::Cons)
                return expression(subject->args[slot], producer);
            auto t = expression(subject);
            return t && subtype(t, list(ty(K::Any))) ? field(t, slot) : Ty{};
        }
        return {};
    }

    // A constructor can be hidden behind a projection or returned through
    // an inferred data parameter. Only an application that reaches the
    // entire step result receives this layer's constructor. Never constrain
    // an unrelated argument, a field overwritten by a later write, or a
    // payload nested inside a different application.
    bool open(const Ty& t) const {
        if (!t || pending.empty())
            return false;
        if (pending.contains(t))
            return true;
        return !t->origins && t->kind == K::Union &&
               std::ranges::all_of(t->args, [&](const Ty& v) { return pending.contains(v); });
    }

    // Ordinary union normalization flattens a named result in the
    // presence of an unnamed arm. Keep the constructor and the open
    // alternatives together until we know which field is selected.
    Ty choice(Types arms) {
        if (pending.empty())
            return unionOf(std::move(arms));
        Types known, inputs;
        for (auto& arm : arms) {
            if (arm->kind == K::Bottom)
                continue;
            bool deferred = open(arm);
            if (deferred)
                inputs.push_back(arm);
            if (constructorApplication(arm))
                known.push_back(arm);
            else if (!deferred)
                return unionOf(std::move(arms));
        }
        if (inputs.empty() || known.empty())
            return unionOf(std::move(arms));
        // Give the join its own identity. Using the only named arm
        // twice must not attach the other arm's obligations to it.
        auto joined = std::make_shared<const Type>(*unionOf(std::move(known)));
        pending.emplace(joined, Producer{{}, {}, std::move(inputs)});
        return joined;
    }

    Ty project(const Ty& input, auto extract) {
        if (input->kind != K::Union || pending.empty())
            return extract(input);
        Types alternatives;
        for (auto& arm : input->args)
            alternatives.push_back(extract(arm));
        return choice(std::move(alternatives));
    }

    Ty field(const Ty& input, size_t index) {
        return project(input, [&](const Ty& arm) { return patternField(arm, index); });
    }

    Ty lookup(const Ty& input, const Ty& key) {
        return project(input, [&](const Ty& arm) { return mapValueType(arm, key); });
    }

    // Project only the declared return type. An abstract parameter can
    // leave a union of callback types even when every input agrees.
    Ty callResult(const Ty& type, size_t arity) {
        if (!type)
            return {};
        auto t = base(type);
        if (t->kind != K::Union)
            return t->kind == K::Fun && t->args.size() == arity + 1 ? t->args.back() : Ty{};
        Types results;
        for (const auto& arm : t->args) {
            auto result = callResult(arm, arity);
            if (!result)
                return {};
            results.push_back(result);
        }
        return choice(std::move(results));
    }

    void select(const Ty& t) {
        auto it = pending.find(t);
        if (it == pending.end()) {
            for (auto& v : t->args)
                select(v);
            return;
        }
        auto& [call, name, inputs, selected] = it->second;
        if (std::exchange(selected, true))
            return;
        if (call)
            checker.maybe->producers[call].insert(name);
        for (auto& input : inputs)
            select(input);
    }

    Ty expression(const Node& x, bool producer = false) {
        auto t = declared(x, producer);
        if (!producer || !open(t))
            return t;
        select(t);
        if (constructorApplication(t))
            return t;
        if (auto hint = checker.maybeStepHint(x))
            return hint;
        // A sibling branch may select the head before ordered checking.
        return ty(K::Bottom);
    }

    Ty declared(const Node& x, bool producer) {
        switch (x->op) {
        case Op::Atom:
            return atom(x->text);
        case Op::Int:
            return integer(mpz_class(x->text));
        case Op::Unary:
            return arithmetic(x);
        case Op::BinaryOp: {
            const auto& op = x->text;
            if (op == "+" || op == "-" || op == "*" || op == "div" || op == "rem" || op == "band" ||
                op == "bor" || op == "bxor" || op == "bsl" || op == "bsr")
                return arithmetic(x);
            return {};
        }
        case Op::Nil:
            return ty(K::Nil);
        case Op::Var:
            if (auto it = env.bindings.find(x->text); it != env.bindings.end())
                return it->second.type;
            return {};
        case Op::Call:
            if (x->recordField) {
                auto t = expression(x->args.back());
                if (!t)
                    t = x->args.back()->sourceConstraint;
                return t ? field(t, x->recordField->slot) : Ty{};
            }
            if (!x->target && !x->abstractCall) {
                if (x->module.empty() || x->module == "erlang")
                    return primitive(x, producer);
                if (x->module == "ebi_heap" && x->args.size() == 1 &&
                    (x->text == "load" || x->text == "take")) {
                    auto input = expression(x->args.front());
                    return input ? heapPayload({}, input, false) : Ty{};
                }
            }
            if (x->target && x->target->sig && !x->target->sig->constructors.empty() &&
                contains(x->target->sig->output, K::Hkt)) {
                const auto& sig = *x->target->sig;
                Types arguments(x->args.size());
                for (size_t i = 0; i < arguments.size(); ++i)
                    if (contains(sig.inputs.at(i), K::Hkt))
                        arguments[i] = expression(x->args[i]);
                checker.maybe->declaredInputs[x] = arguments;
                Subst holes;
                for (auto& [name, iface] : sig.interfaces) {
                    if (!monadInterface(iface))
                        continue;
                    auto slot = ty(K::Var, "$Step" + std::to_string(x->valueId) + "$" + name);
                    Producer origin{x, name};
                    // M(A) -> M(B) ties only the two constructors. Trace
                    // that equality through an intervening data function.
                    for (size_t i = 0; i < arguments.size(); ++i) {
                        const auto& input = base(sig.inputs[i]);
                        if (input->kind == K::Hkt && input->name == name && open(arguments[i]))
                            origin.inputs.push_back(arguments[i]);
                    }
                    pending.emplace(slot, std::move(origin));
                    holes.emplace(name, slot);
                }
                auto t = declaredCallType(x, env, arguments, &checker.program, holes);
                if (producer && sig.output->kind == K::Hkt && holes.contains(sig.output->name))
                    select(holes.at(sig.output->name));
                return returned(x, sig, t, producer, 0, arguments);
            }
            if (x->target && x->target->sig)
                return returned(x, *x->target->sig, declaredCallType(x, env), producer);
            return declaredCallType(x, env);
        case Op::Ref: {
            auto t = declaredCallType(x, env);
            if (t && x->target && x->target->sig) {
                if (!x->target->sig->constructors.empty())
                    return {};
                references.emplace(t, &*x->target->sig);
            }
            return t;
        }
        case Op::Lambda:
            return lambda(x);
        case Op::Apply: {
            const auto& target = x->args.front();
            auto t = target->op == Op::Lambda ? lambda(target, producer) : expression(target);
            if (auto ref = references.find(t); ref != references.end())
                return returned(x, *ref->second, ref->second->output, producer, 1);
            return callResult(t, x->args.size() - 1);
        }
        case Op::Map: {
            Ty source;
            Types writes;
            for (auto& part : x->args) {
                if (part->op != Op::Field) {
                    source = expression(part);
                    if (!source)
                        source = ty(K::Map);
                    continue;
                }
                auto key = expression(part->args[0]);
                auto value = expression(part->args[1]);
                writes.push_back(
                    ty(K::Product, ":=", {key ? key : ty(K::Any), value ? value : ty(K::Any)}));
            }
            return mapWithFields(source, writes);
        }
        case Op::Cons:
        case Op::Tuple: {
            if (x->sourceConstraint)
                return x->sourceConstraint;
            Types fields;
            for (auto& arg : x->args) {
                auto field = expression(arg);
                fields.push_back(field ? field : ty(K::Any));
            }
            return ty(x->op == Op::Tuple ? K::Product : K::Cons, {}, std::move(fields));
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
                Results local;
                StepDeclarations inner{checker, env, local, references};
                return inner.layer(x, nullptr);
            }
            [[fallthrough]];
        case Op::If:
        case Op::Try:
        case Op::Receive: {
            Types results;
            std::vector<Env> arms;
            bool exportNames = x->op == Op::Case || x->op == Op::If;
            auto branches = [&](const StepDeclarations& scope, const Clauses& clauses,
                                const Ty& input = {}) {
                for (auto& c : clauses) {
                    auto arm = scope;
                    if (input && !c.patterns.empty())
                        arm.remember(c.patterns.front(), input);
                    results.push_back(arm.sequence(c.body, producer));
                    if (exportNames && (!results.back() || results.back()->kind != K::Bottom))
                        arms.push_back(std::move(arm.env));
                }
            };
            if (x->op == Op::Try) {
                auto body = *this;
                auto result = body.expression(x->args.front(), producer && x->clauses.empty());
                if (x->clauses.empty())
                    results.push_back(result);
                else
                    branches(body, x->clauses, result);
                branches(*this, x->args.at(1)->clauses);
            } else {
                branches(*this, x->clauses, x->op == Op::Case ? expression(x->args.front()) : Ty{});
                publish(arms);
                if (x->op == Op::Receive && !x->args.empty()) {
                    auto timeout = *this;
                    results.push_back(timeout.expression(x->args.back(), producer));
                }
            }
            if (std::ranges::contains(results, Ty{}))
                return {};
            return choice(std::move(results));
        }
        default:
            return {};
        }
    }

    // Nested layers have their own receiver. Only their result type can
    // contribute to the enclosing layer. They receive no hints from it.
    Ty layer(Node edge, MaybeContext* context) {
        Ty nested;
        bool mayMiss = false;
        for (;;) {
            auto step = edge->maybeStep;
            if (step == MaybeStep::Match || step == MaybeStep::Bind || step == MaybeStep::Field) {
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
                    mayMiss |= !remember(edge->clauses.front().patterns.front(),
                                         app ? app->args.front() : t, step == MaybeStep::Bind);
            }
            auto& body = edge->clauses.front().body;
            auto& last = body.back();
            prefix(body);
            if (last->op == Op::Case && last->text == "?=") {
                edge = last;
                continue;
            }
            if (context) {
                context->tail = last;
                return {};
            }
            if (mayMiss && !nested)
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
    auto t = type->origins ? type : base(type);
    auto app = constructorApplication(t);
    auto registered = [&](const Ty& a) {
        if (a->kind != K::Hkt || a->args.size() != 1)
            return false;
        if (a->module.empty())
            return current->sig && current->sig->interfaces.contains(a->name) &&
                   monadInterface(current->sig->interfaces.at(a->name));
        return registeredMonad(program, a);
    };
    const auto& possible = t->origins.possible;
    if (possible.size() > 1) {
        auto selected = std::ranges::find_if(possible, registered);
        if (selected != possible.end()) {
            auto& other = possible[selected == possible.begin() ? 1 : 0];
            fail(at, "E_HKT_MISMATCH: ambiguous Monad alternatives " + receiver(*selected) +
                         " and " + receiver(other) + ", supply a named signature");
        }
    }
    return app && registered(app) ? app : Ty{};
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
    {
        StepDeclarations::Results pending;
        StepDeclarations{*this, {env.bindings}, pending}.layer(e, &context);
    }
    auto result = maybeStatement(e, env, hint);
    // A discarded step never reaches genericCall. Its declared Monad
    // obligation still rules out falling back to ordinary matching.
    if (!context.head && !context.producers.empty()) {
        auto& [first, names] = *std::ranges::min_element(
            context.producers, {}, [](auto& item) { return item.first->valueId; });
        fail(first->loc, "E_HKT_AMBIGUOUS: expected a named Monad constructor for " +
                             *names.begin() + ", supply a named signature");
    }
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
            shadowPattern(e->clauses.front().patterns.front(), env);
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
