#include "ebi/tuple_expansion.hpp"
#include "ebi/checker.hpp"
#include "ebi/contracts.hpp"
#include "ebi/generics.hpp"
#include "ebi/variants.hpp"

#include <algorithm>

namespace ebi {
Node tupleAllSuccess(const Loc& loc, Node values) {
    return node(Op::Tuple, loc, {}, {node(Op::Atom, loc, "ok"), std::move(values)});
}

Node tupleAllCase(const Loc& loc, Node field, Node value, Node error, Node continuation) {
    auto test = node(Op::Case, loc, {}, {std::move(field)});
    auto forward = node(Op::Var, loc, error->text);
    test->clauses = {{loc, {tupleAllSuccess(loc, std::move(value))}, {}, {std::move(continuation)}},
                     {loc, {std::move(error)}, {}, {std::move(forward)}}};
    return test;
}

namespace {
bool mapped(const Ty& t) {
    return t && t->kind == K::Name && t->module == "ebi" && t->name == "tuple_map";
}

bool containsMapping(const Ty& t) {
    return t && (mapped(t) || std::ranges::any_of(t->args, containsMapping));
}

bool sameHead(const Ty& a, const Ty& b) {
    return a && b && a->module == b->module && a->name == b->name;
}

Ty product(Types fields) {
    return ty(K::Product, {}, std::move(fields));
}

void requireResult(const Ty& t, const Loc& loc) {
    auto head = constructorApplication(t);
    if (head && head->args.size() == 1) {
        auto contract =
            unionOf({product({atom("ok"), head->args[0]}), product({atom("error"), ty(K::Atom)})});
        if (subtype(t, contract) && subtype(contract, t))
            return;
    }
    fail(loc, "E_TUPLE_RESULT: tuple_all requires a unary {ok, A} | {error, atom()} constructor");
}

void requireApplicative(const Program& p, const Ty& head, const Loc& loc) {
    auto it = p.modules.find(head->module);
    if (it == p.modules.end() || it->second.header ||
        !std::ranges::any_of(it->second.behaviours, [&](const Behaviour& impl) {
            return impl.name == "applicative" && impl.constructor == Key{head->name, 1};
        }))
        fail(loc, "E_TUPLE_APPLICATIVE: " + head->module + ":" + head->name +
                      "/1 has no registered Applicative implementation");
}

Ty owned(const Ty& t) {
    return ty(K::Name, "unique", {t}, "ebi", t->loc);
}

// An owned curried constructor would capture live handles in a closure.
// Represent its environment by the ordered prefix of arguments instead.
// This is valid only for a transparent lift and an ap that cannot observe
// the closure except by calling it. Derive the payload tag from the actual
// alias, independently of names such as option and result.
std::string payloadTag(Program& program, const Ty& head) {
    auto field = ty(K::Var, "$tupleElement");
    auto shape = applyConstructor(program, head, field);
    std::set<std::string> tags;
    std::string payload;
    for (auto& alt : shape->kind == K::Union ? shape->args : Types{shape}) {
        auto alternative = variantAlternative(alt);
        if (alternative && !alternative->tuple)
            continue;
        // This transfer recognizes tuple payloads by tag alone. It needs
        // unique tuple tags even when arities would disambiguate a case.
        if (!alternative || !tags.insert(alternative->tag).second)
            fail(head->loc, "E_TUPLE_APPLICATIVE: expected disjoint tagged alternatives");
        if (!contains(alt, K::Var))
            continue;
        if (!payload.empty() || alternative->fields.size() != 1 ||
            !equal(alternative->fields.front(), field))
            fail(head->loc, "E_TUPLE_APPLICATIVE: expected one tagged payload field");
        payload = alternative->tag;
    }
    if (payload.empty())
        fail(head->loc, "E_TUPLE_APPLICATIVE: cannot identify a transferable payload");
    return payload;
}

bool tagged(const Node& e, const std::string& tag) {
    return e->op == Op::Tuple && e->args.size() == 2 && e->args.front()->op == Op::Atom &&
           e->args.front()->text == tag;
}

// The next step must receive either this particular constructor environment
// or a non-payload alternative. An arbitrary call returning M(B) cannot
// establish the provenance of the closure even if its type is compatible.
void checkAlternative(const Node& e, const std::string& tag) {
    if (e->op == Op::Atom || (e->op == Op::Tuple && !e->args.empty() &&
                              e->args.front()->op == Op::Atom && e->args.front()->text != tag))
        return;
    if (e->op == Op::Call && !e->target && (e->module.empty() || e->module == "erlang") &&
        (e->text == "error" || e->text == "throw" || e->text == "exit"))
        return;
    fail(e->loc, "E_TUPLE_CALLBACK: expected a direct payload, failure alternative or exception");
}

// All references to the lifted value have to be accounted for, including
// guards, repeated pattern variables, aliases, and nested callbacks.
void onlyUse(const Clause& c, const Node& binder, const Node& allowed) {
    if (binder->op != Op::Var)
        fail(binder->loc, "E_TUPLE_CALLBACK: the lifted constructor must be a variable");
    if (binder->text == "_")
        return;
    walk(Clauses{c}, [&](const Node& e) {
        if (e->op == Op::Var && e->text == binder->text && e != binder && e != allowed)
            fail(e->loc, "E_TUPLE_CALLBACK: cannot inspect, retain or reuse the owned constructor"
                         "\n" +
                             binder->loc.str() + ": constructor bound here");
    });
}

void checkLift(const Function& pure, const std::string& tag) {
    for (auto& c : pure.clauses) {
        auto& x = c.patterns.front();
        auto& result = c.body.back();
        auto payload = tagged(result, tag) ? result->args.back() : Node{};
        onlyUse(c, x, payload);
        if (!payload)
            checkAlternative(result, tag);
        if (payload && (payload->op != Op::Var || payload->text != x->text))
            fail(payload->loc, "E_TUPLE_CALLBACK: pure must forward the constructor unchanged");
    }
}

Node appendLambda(Program& program, const Loc& loc, const Ty& state, const Ty& element,
                  const Ty& next) {
    auto fn = node(Op::Lambda, loc);
    auto prefix = "$ebi$prefix$" + std::to_string(++program.nextValueId) + "$";
    auto var = [&](size_t i) {
        return node(Op::Var, loc, prefix + std::to_string(i));
    };
    Nodes fields, values;
    for (size_t i = 0; i < state->args.size(); ++i) {
        fields.push_back(var(i));
        values.push_back(var(i));
    }
    values.push_back(var(state->args.size()));
    auto tuple = node(Op::Tuple, loc, {}, std::move(fields));
    auto result = node(Op::Tuple, loc, {}, std::move(values));
    fn->clauses.push_back({loc, {tuple, var(state->args.size())}, {}, {result}});
    fn->sourceConstraint = function({owned(state), owned(element)}, next);
    walk(fn, [&](const Node& e) { e->valueId = ++program.nextValueId; });
    return fn;
}

void expandOwnedStep(Program& program, Function& f, const Ty& state) {
    auto output = constructorApplication(f.sig->output);
    auto tag = payloadTag(program, output);
    auto element = constructorApplication(base(f.sig->inputs.at(1)))->args.front();
    for (auto& c : f.clauses) {
        auto& pat = c.patterns.front();
        auto& result = c.body.back();
        bool returned = tagged(result, tag);
        if (!returned)
            checkAlternative(result, tag);
        if (returned && !tagged(pat, tag))
            fail(result->loc, "E_TUPLE_CALLBACK: missing the constructor for this result");
        if (pat->op == Op::Var) {
            onlyUse(c, pat, {});
            continue;
        }
        if (pat->op == Op::Atom)
            continue;
        if (pat->op != Op::Tuple || pat->args.empty() || pat->args.front()->op != Op::Atom)
            fail(pat->loc, "E_TUPLE_CALLBACK: expected a tagged constructor or a discard");
        if (!tagged(pat, tag))
            continue;
        auto& binder = pat->args.back();
        Node invoke;
        for (auto& body : c.body) {
            auto candidate = tagged(body, tag) ? body->args.back() : body;
            if (candidate->op == Op::Apply && candidate->args.size() == 2 &&
                candidate->args.front()->op == Op::Var &&
                candidate->args.front()->text == binder->text)
                invoke = candidate;
        }
        onlyUse(c, binder, invoke ? invoke->args.front() : Node{});
        if (returned && invoke != result->args.back())
            fail(result->loc, "E_TUPLE_CALLBACK: ap must return the direct constructor result");
        if (invoke) {
            auto lambda = appendLambda(program, invoke->loc, state, element, output->args.front());
            invoke->args.insert(invoke->args.begin(), std::move(lambda));
        }
    }
}

class Expansion {
    Program& program;
    Function& function;
    Loc loc;
    Ty head;
    Ty shape;
    std::string prefix;
    std::vector<TupleStep> steps;

    Node var(std::string_view role, size_t i) const {
        return node(Op::Var, loc, prefix + std::string(role) + std::to_string(i));
    }
    Node fields(std::string_view role) const {
        Nodes xs;
        for (size_t i = 0; i < shape->args.size(); ++i)
            xs.push_back(var(role, i));
        return node(Op::Tuple, loc, {}, std::move(xs));
    }
    Node operation(const std::string& name, Nodes args, const Ty& payload) {
        auto target = program.lookup(head->module, {name, static_cast<int>(args.size())});
        if (!target || target->external || target->erased() ||
            (function.pure() && !target->pure()) || (!target->checkedExport && !target->exported))
            fail(loc,
                 "E_TUPLE_APPLICATIVE: missing checked operation " + head->module + ":" + name);
        auto call = node(Op::Call, loc, name, std::move(args));
        call->module = head->module;
        call->target = target;
        call->sourceConstraint = applyConstructor(program, head, payload);
        function.calls.insert(target);
        return call;
    }
    Node all() const {
        // Every operand has already been evaluated before the first test.
        auto result = tupleAllSuccess(loc, fields("Value"));
        for (size_t i = shape->args.size(); i-- > 0;)
            result = tupleAllCase(loc, var("Field", i), var("Value", i), var("Error", i),
                                  std::move(result));
        return result;
    }
    Node owningSequence() {
        if (!owningApplicative(program))
            fail(loc, "E_TUPLE_OWNERSHIP: pure, both ap inputs and the callback input must "
                      "explicitly take ownership in the Applicative contract");
        auto state = product({});
        auto result = operation("pure", {node(Op::Tuple, loc)}, state);
        checkLift(*result->target, payloadTag(program, head));
        for (size_t i = 0; i < shape->args.size(); ++i) {
            auto element = shape->args[i];
            auto fields = state->args;
            fields.push_back(element);
            auto next = product(std::move(fields));
            result = operation("ap", {result, var("Field", i)}, next);
            auto& sig = *result->target->sig;
            auto input = constructorApplication(base(sig.inputs[1]));
            auto output = constructorApplication(sig.output);
            if (!sameHead(input, head) || !sameHead(output, head) ||
                input->args.at(0)->kind != K::Var || output->args.at(0)->kind != K::Var)
                fail(sig.loc, "E_TUPLE_APPLICATIVE: name the constructor in the ap signature");
            Subst args{{"$tupleState", state},
                       {input->args.at(0)->name, element},
                       {output->args.at(0)->name, next}};
            Signature step{sig.loc,
                           {owned(applyConstructor(program, head, state)),
                            owned(applyConstructor(program, head, element))},
                           result->sourceConstraint};
            steps.push_back({result, std::move(step), std::move(args)});
            state = std::move(next);
        }
        return result;
    }
    Node sequence() {
        requireApplicative(program, head, loc);
        if (!shape->args.empty() &&
            (owningApplicative(program) || resourceType(applyConstructor(program, head, shape))))
            return owningSequence();
        auto ctor = fields("Value");
        auto next = shape;
        for (size_t i = shape->args.size(); i-- > 0;) {
            auto lambda = node(Op::Lambda, loc);
            lambda->clauses.push_back({loc, {var("Value", i)}, {}, {ctor}});
            next = ebi::function({shape->args[i]}, next);
            lambda->sourceConstraint = next;
            ctor = std::move(lambda);
        }
        auto result = operation("pure", {ctor}, next);
        for (size_t i = 0; i < shape->args.size(); ++i) {
            next = next->args.back();
            result = operation("ap", {result, var("Field", i)}, next);
        }
        return result;
    }

public:
    Expansion(Program& p, Function& f, const Node& use, const Ty& output)
        : program(p), function(f), loc(use->loc), head(constructorApplication(output)),
          shape(head->args.at(0)), prefix("$ebi$tuple$" + std::to_string(use->valueId) + "$") {}

    std::vector<TupleStep> expand() {
        auto& c = function.clauses.front();
        auto body = c.body.front()->text == "tuple_all" ? all() : sequence();
        c.patterns = {fields("Field")};
        c.body = {std::move(body)};
        walk(function.clauses, [&](const Node& e) { e->valueId = ++program.nextValueId; });
        return std::move(steps);
    }

    std::vector<TupleStep> inlineCall(const Node& e) {
        auto input = e->args.front();
        Types fieldsIn;
        for (auto& field : shape->args)
            fieldsIn.push_back(applyConstructor(program, head, field));
        auto domain = product(std::move(fieldsIn));
        if (resourceType(domain))
            fail(e->loc, "E_TUPLE_OWNERSHIP: use an explicitly owning tuple_map wrapper");
        if (!input->sourceConstraint)
            input->sourceConstraint = domain;
        auto body = e->text == "tuple_all" ? all() : sequence();
        auto generated = node(Op::Case, e->loc, {}, {input});
        generated->clauses.push_back({loc, {fields("Field")}, {}, {body}});
        walk(generated->clauses, [&](const Node& x) { x->valueId = ++program.nextValueId; });
        generated->valueId = e->valueId;
        generated->sourceConstraint = e->sourceConstraint;
        generated->unpredictable = e->unpredictable;
        *e = std::move(*generated);
        return std::move(steps);
    }
};
} // namespace

bool isTupleTemplate(const Function& f) {
    return f.sig && f.sig->inputs.size() == 1 && mapped(base(f.sig->inputs[0]));
}

std::vector<TupleStep> prepareTupleExpansion(Program& program, Function& f) {
    if (!f.instanceOf)
        return {};
    if (isTupleTemplate(*f.instanceOf))
        return Expansion(program, f, f.clauses.front().body.front(), f.sig->output).expand();
    if (auto it = f.specialization.arguments.find("$tupleState");
        it != f.specialization.arguments.end())
        expandOwnedStep(program, f, it->second);
    return {};
}

void validateTupleDeclaration(const Function& f) {
    if (!f.sig)
        return;
    bool templ = isTupleTemplate(f);
    if (containsMapping(f.sig->output) ||
        (!templ && std::ranges::any_of(f.sig->inputs, containsMapping)))
        fail(f.sig->loc, "E_TUPLE_MAP: expected a single mapped tuple argument");
    if (!templ)
        return;
    if (f.exported || f.external)
        fail(f.loc, "E_TUPLE_SHAPE: use -export_ebi or a concrete wrapper for " + f.name());
    auto& sig = *f.sig;
    auto& app = base(sig.inputs.front())->args.front();
    if (!sameHead(constructorApplication(app), constructorApplication(sig.output)) ||
        !equal(app, sig.output) ||
        !equal(constructorApplication(app), constructorApplication(sig.output)))
        fail(sig.loc,
             "E_TUPLE_MAP: tuple_map must return its constructor applied to the same fields");
    if (f.clauses.size() != 1 || f.clauses.front().patterns.size() != 1 ||
        f.clauses.front().patterns.front()->op != Op::Var || !f.clauses.front().guards.empty() ||
        f.clauses.front().body.size() != 1)
        fail(f.loc, "E_TUPLE_MAP: expected one fixed-arity tuple expansion");
    auto& clause = f.clauses.front();
    auto& e = clause.body.front();
    if (e->op != Op::Call || e->module != "ebi" || e->target ||
        (e->text != "tuple_all" && e->text != "tuple_sequence") || e->args.size() != 1 ||
        e->args.front()->op != Op::Var || e->args.front()->text != clause.patterns.front()->text)
        fail(e->loc, "E_TUPLE_MAP: expected an intrinsic ebi:tuple_all/1 or ebi:tuple_sequence/1");
    if (e->text == "tuple_all")
        requireResult(app, e->loc);
    else if (app->kind == K::Hkt &&
             (!sig.interfaces.contains(app->name) || sig.interfaces.at(app->name) != "applicative"))
        fail(e->loc, "E_TUPLE_APPLICATIVE: missing Applicative constraint on " + app->name);
}

Ty Checker::tupleBuiltin(const Node& e, Env& env, const Ty& hint) {
    if (inGuard || e->args.size() != 1)
        fail(e->loc, "E_TUPLE_SHAPE: expected a unary tuple operation outside a guard");
    if (!isTupleTemplate(*current)) {
        auto output = constructorApplication(hint);
        if (!output || output->module.empty() || output->args.size() != 1 ||
            output->args[0]->kind != K::Product)
            fail(e->loc, "E_TUPLE_SHAPE: provide a named constructor and a concrete result tuple");
        if (e->text == "tuple_all") {
            auto hole = ty(K::Var, "$tupleField");
            requireResult(applyConstructor(program, output, hole), e->loc);
        }
        for (auto& step : Expansion(program, *current, e, hint).inlineCall(e))
            bindInstance(step.call, step.signature, step.arguments, {});
        return inferNode(e, env, hint);
    }
    auto input = base(infer(e->args.front(), env));
    if (!mapped(input))
        fail(e->loc, "E_TUPLE_MAP: expected a mapped tuple");
    return input->args.front();
}

Ty Checker::tupleCall(const Node& e, Env& env, const Ty& hint) {
    auto& source = *e->target;
    auto& formal = source.sig->inputs.front();
    auto pattern = constructorApplication(base(formal)->args.front());
    auto& argument = e->args.front();
    Ty head, expected;
    auto choose = [&](const Ty& type, const Loc& use) {
        if (type && type->origins.possible.size() > 1) {
            auto& a = type->origins.possible[0];
            auto& b = type->origins.possible[1];
            fail(use, "E_TUPLE_HEAD: field may use " + a->module + ":" + a->name + "/1 or " +
                          b->module + ":" + b->name + "/1");
        }
        auto candidate = constructorApplication(type);
        if (!candidate || candidate->module.empty())
            return;
        if (head && !sameHead(head, candidate))
            fail(use, "E_TUPLE_HEAD: expected " + head->module + ":" + head->name + "/1, got " +
                          candidate->module + ":" + candidate->name + "/1");
        head = withArgs(candidate, {});
    };
    choose(pattern, pattern->loc);
    choose(hint, e->loc);
    if (auto output = constructorApplication(hint); output && output->args.size() == 1) {
        if (output->args[0]->kind == K::Product)
            expected = output->args.front();
    }
    Ty context;
    if (head && expected) {
        Types fields;
        for (auto& t : expected->args)
            fields.push_back(applyConstructor(program, head, t));
        context = product(std::move(fields));
    }
    auto input = base(infer(argument, env, context));
    if (input->kind != K::Product)
        fail(argument->loc,
             "E_TUPLE_SHAPE: " + source.name() + " requires a statically known tuple shape");
    if (expected && expected->args.size() != input->args.size())
        fail(argument->loc, "E_TUPLE_LENGTH: expected " + std::to_string(expected->args.size()) +
                                " fields, got " + std::to_string(input->args.size()));
    auto fieldAt = [&](size_t i) {
        return argument->op == Op::Tuple ? argument->args.at(i) : argument;
    };
    for (size_t i = 0; i < input->args.size(); ++i)
        choose(input->args[i], fieldAt(i)->loc);
    if (!head)
        fail(e->loc,
             "E_TUPLE_HEAD: provide a named constructor in an argument or expected result for " +
                 source.name());
    bool sequence = source.clauses.front().body.front()->text == "tuple_sequence";
    if (sequence)
        requireApplicative(program, head, e->loc);
    auto hole = ty(K::Var, "$tupleField");
    auto element = applyConstructor(program, head, hole);
    Types payloads, fields;
    for (size_t i = 0; i < input->args.size(); ++i) {
        auto& field = input->args[i];
        auto at = fieldAt(i);
        Ty value;
        if (expected)
            value = expected->args[i];
        else if (auto app = constructorApplication(field); app && app->args.size() == 1)
            value = app->args[0];
        else {
            Subst inferred;
            unify(element, field, at, inferred, env);
            if (inferred.contains(hole->name))
                value = inferred.at(hole->name);
            else if (!sequence)
                value = ty(K::Any); // An error carries no success payload.
            else
                fail(at->loc, "E_TUPLE_SHAPE: ambiguous field " + std::to_string(i + 1) +
                                  ", provide a concrete expected result");
        }
        auto mappedField = substitute(element, {{hole->name, value}});
        require(at, field, mappedField, env);
        payloads.push_back(value);
        fields.push_back(std::move(mappedField));
    }
    auto shape = product(std::move(payloads));
    auto domain = product(std::move(fields));
    if ((resourceType(input) || resourceType(domain)) &&
        (!modeType(formal) || formal->name != "unique"))
        fail(argument->loc, "E_TUPLE_OWNERSHIP: cannot move fields out of a borrowed tuple");
    if (modeType(formal))
        domain = withArgs(formal, {domain});
    auto output = applyConstructor(program, head, shape);
    Signature sig{source.sig->loc, {domain}, output};
    Subst heads;
    if (pattern->module.empty())
        heads.emplace(pattern->name, head);
    bindInstance(e, sig, {{"$tupleShape", shape}}, heads);
    return output;
}
} // namespace ebi
