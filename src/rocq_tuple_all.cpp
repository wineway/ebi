#include "rocq_tuple_all.hpp"

#include "ebi/rocq.hpp"
#include "ebi/tuple_expansion.hpp"

#include <algorithm>

namespace ebi::rocq {
std::string tupleLawPrefix(const Function& f) {
    return "et_" + functionName(f).substr(3) + "__";
}

namespace {
[[noreturn]] void invalid(const Loc& loc, const std::string& reason) {
    fail(loc, "E_LAW_INSTANCE: " + reason);
}
[[noreturn]] void mismatch(const Loc& loc, const std::string& reason) {
    fail(loc, "E_LAW_EXPANSION: " + reason);
}

bool unary(const Clause& clause) {
    return clause.patterns.size() == 1 && clause.guards.empty() && clause.body.size() == 1;
}

bool term(const Node& node, Op op, size_t arity) {
    return node && node->op == op && node->args.size() == arity && !node->target && !node->erased &&
           !node->stack && !node->gc && !node->explicitAllocation && !node->arenaIntrinsic &&
           (op == Op::Case ? node->clauses.size() == 2 : node->clauses.empty());
}

bool success(const Node& node) {
    return term(node, Op::Tuple, 2) && term(node->args[0], Op::Atom, 0) &&
           node->args[0]->text == "ok";
}

const Function& selected(const Module& m, const Key& key, const Loc& request) {
    auto it = m.functions.find(key);
    if (m.header || it == m.functions.end())
        invalid(request, "missing local tuple function " + label(key));
    const Function& f = it->second;
    if (!f.checkedExport || f.external || f.instanceOf || f.mode != Mode::Runtime ||
        !isTupleTemplate(f) || f.clauses.size() != 1 || !unary(f.clauses.front()) ||
        !f.sig->interfaces.empty() || !f.sig->constraints.empty())
        invalid(request, "expected an exported generic tuple_all function " + label(key));
    validateTupleDeclaration(f);
    const auto& input = f.sig->inputs.front();
    const auto& result = f.sig->output;
    const auto& binder = f.clauses.front().patterns[0];
    const auto& body = f.clauses.front().body[0];
    if (input != base(input) || input->args.size() != 1 || !result->origins.selected ||
        result->origins.selected->module.empty() || result->origins.selected->args.size() != 1 ||
        result->origins.selected->args[0]->kind != K::Var || !term(body, Op::Call, 1) ||
        body->module != "ebi" || body->text != "tuple_all" || !term(binder, Op::Var, 0) ||
        !binder->binding || !term(body->args[0], Op::Var, 0) ||
        body->args[0]->binding != binder->binding)
        invalid(request, "expected a direct non-owning ebi:tuple_all/1 on its input binding");
    return f;
}

// Check each concrete case chain independently of the expression builder.
// The branch variables, including equal-typed fields, must be fresh. The
// fallback returns the whole input alternative, never a replacement reason.
void checkExpansion(const Function& source, const Function& f) {
    const auto& loc = source.clauses.front().body.front()->loc;
    if (f.clauses.size() != 1 || !unary(f.clauses.front()) || !f.sig || f.sig->inputs.size() != 1)
        mismatch(loc, "expected one expanded tuple clause");
    const auto& output = f.sig->output;
    const auto& input = f.sig->inputs.front();
    const auto& head = source.sig->output->origins.selected;
    auto sameHead = [&](const Ty& type) {
        const auto& app = type->origins.selected;
        return app && app->args.size() == 1 && app->name == head->name &&
               app->module == head->module;
    };
    if (!sameHead(output) || output->origins.selected->args[0]->kind != K::Product ||
        input->kind != K::Product)
        mismatch(loc, "changed tuple or result constructor");
    const auto& shape = output->origins.selected->args[0]->args;
    const auto& tuple = f.clauses.front().patterns[0];
    if (!term(tuple, Op::Tuple, shape.size()) || input->args.size() != shape.size())
        mismatch(loc, "wrong input tuple arity");
    std::set<unsigned> bound;
    auto introduce = [&](const Node& value) {
        if (!term(value, Op::Var, 0) || !value->binding || !bound.insert(value->binding).second)
            mismatch(loc, "missing or repeated binding");
    };
    auto use = [&](const Node& binder, const Node& value) {
        if (!term(value, Op::Var, 0) || binder->binding != value->binding ||
            binder->text != value->text || !equal(binder->type, value->type))
            mismatch(loc, "wrong field binding or type");
    };
    auto current = f.clauses.front().body[0];
    Nodes payloads;
    for (size_t i = 0; i < shape.size(); ++i) {
        const auto& field = tuple->args[i];
        introduce(field);
        if (!sameHead(input->args[i]) ||
            !equal(input->args[i]->origins.selected->args[0], shape[i]) ||
            !equal(field->type, input->args[i]) || !term(current, Op::Case, 1))
            mismatch(loc, "missing or mistyped field " + std::to_string(i + 1));
        use(field, current->args[0]);
        const auto& ok = current->clauses[0];
        const auto& error = current->clauses[1];
        if (!unary(ok) || !unary(error) || !success(ok.patterns[0]))
            mismatch(loc, "changed success or failure path");
        const auto& value = ok.patterns[0]->args[1];
        introduce(value);
        if (!equal(value->type, shape[i]))
            mismatch(loc, "changed success payload type");
        payloads.push_back(value);
        introduce(error.patterns[0]);
        use(error.patterns[0], error.body[0]);
        current = ok.body[0];
    }
    if (!success(current) || !term(current->args[1], Op::Tuple, shape.size()))
        mismatch(loc, "wrong success tuple");
    for (size_t i = 0; i < shape.size(); ++i)
        use(payloads[i], current->args[1]->args[i]);
}

// Interpret the two open rules of the intrinsic. "rest" is the recursive
// computation for any remaining type sequence, not a sample of length one.
std::string collectionRule(const Loc& loc) {
    auto field = node(Op::Var, loc, "head");
    auto value = node(Op::Var, loc, "value");
    auto error = node(Op::Var, loc, "reason");
    auto next = node(Op::Var, loc, "rest");
    auto empty = tupleAllSuccess(loc, node(Op::Tuple, loc));
    auto step = tupleAllCase(loc, field, value, error, next);
    if (!success(empty) || !term(empty->args[1], Op::Tuple, 0) || !term(step, Op::Case, 1) ||
        step->args[0] != field)
        mismatch(loc, "unexpected empty or head rule");
    const auto& ok = step->clauses[0];
    const auto& fallback = step->clauses[1];
    if (!unary(ok) || !success(ok.patterns[0]) || ok.patterns[0]->args[1] != value ||
        ok.body[0] != next || !unary(fallback) || fallback.patterns[0] != error ||
        !term(fallback.body[0], Op::Var, 0) || fallback.body[0]->text != error->text)
        mismatch(loc, "unrepresentable continuation or failure rule");
    return R"(fix go (ts : list Type@{u}) : Fields ($mapped ts) -> positive + Fields ts :=
    match ts as us return Fields ($mapped us) -> positive + Fields us with
    | [] => fun _ => inr tt
    | A::rest => fun xs =>
        match fst xs with
        | inr value =>
            match go rest (snd xs) with
            | inr values => inr (value, values)
            | inl err => inl err
            end
        | inl reason => inl reason
        end
    end)";
}

LawPlan equations(const Function& f, const Loc& request) {
    LawPlan plan{f.name(), {}, true};
    const auto prefix = tupleLawPrefix(f);
    auto instantiate = [&](std::string text) {
        for (size_t pos = 0; (pos = text.find('$', pos)) != std::string::npos;)
            text.replace(pos, 1, prefix);
        return text;
    };
    const auto& loc = f.clauses.front().body.front()->loc;
    auto add = [&](const Loc& at, const std::string& name, const std::string& type,
                   const std::string& term, bool law = false) {
        plan.declarations.push_back({prefix + name, "@{u +}", instantiate(type), instantiate(term),
                                     at, law ? "TupleAll." + name : ""});
    };

    add(f.sig->loc, "mapped", R"(list Type@{u} -> list Type@{u})",
        R"(List.map (fun A => (positive + A)%type))");
    add(loc, "promote", R"(forall ts : list Type@{u}, Fields ts -> Fields ($mapped ts))",
        R"(fix make (ts : list Type@{u}) : Fields ts -> Fields ($mapped ts) :=
    match ts as us return Fields us -> Fields ($mapped us) with
    | [] => fun _ => tt
    | A::rest => fun xs => (inr (fst xs), make rest (snd xs))
    end)");
    add(loc, "first", R"(forall ts : list Type@{u}, Fields ($mapped ts) -> positive -> Prop)",
        R"(fix before (ts : list Type@{u}) : Fields ($mapped ts) -> positive -> Prop :=
    match ts as us return Fields ($mapped us) -> positive -> Prop with
    | [] => fun _ _ => False
    | A::rest => fun xs reason =>
        match fst xs with
        | inl e => reason = e
        | inr _ => before rest (snd xs) reason
        end
    end)");
    add(loc, "collect", R"(forall ts : list Type@{u}, Fields ($mapped ts) -> positive + Fields ts)",
        collectionRule(loc));
    add(loc, "all", R"(forall ts : list Type@{u}, ETuple ($mapped ts) -> positive + ETuple ts)",
        R"(fun ts input =>
    match $collect ts (fields _ input) with
    | inl err => inl err
    | inr output => inr (tuple ts output)
    end)");
    add(request, "length", R"(forall ts : list Type@{u}, length ($mapped ts) = length ts)",
        R"(fun ts => length_map _ ts)", true);
    add(request, "cases", R"(forall (ts : list Type@{u}) (xs : Fields ($mapped ts)),
    (forall v, $collect ts xs = inr v <-> xs = $promote ts v) /\
    (forall r, $collect ts xs = inl r <-> $first ts xs r))",
        R"(ltac:(
    induction ts as [|A rest IH];
    [ intros []; split; [intros []|intros reason]; cbn; intuition congruence
    | intros [[e|a] tail];
      [ split; [intros [x xs]|intros reason]; cbn; intuition congruence
      | destruct (IH tail) as [Good Bad]; split;
        [ intros [x xs]; specialize (Good xs); cbn;
          destruct ($collect rest tail) as [err|ys]; split;
          [ discriminate
          | intros H; injection H as _ H; apply Good in H; discriminate
          | intros H; injection H as Ha Hys; subst x xs;
            rewrite (proj1 Good eq_refl); reflexivity
          | intros H; injection H as Ha Ht; apply Good in Ht;
            injection Ht as Hys; subst x xs; reflexivity ]
        | intros reason; specialize (Bad reason); cbn;
          rewrite <- Bad; destruct ($collect rest tail); split; intros H;
          try discriminate; injection H as H; subst; reflexivity ] ] ]))");
    add(request, "round_trip", R"(forall (ts : list Type@{u}) (v : ETuple ts),
    $all ts (tuple _ ($promote ts (fields _ v))) = inr v)",
        R"(ltac:(intros ts [[] vs]; unfold $all; cbn [tuple fields projT2];
        rewrite (proj2 (proj1 ($cases ts _) vs) eq_refl); reflexivity))",
        true);
    add(request, "success_iff",
        R"(forall (ts : list Type@{u}) (x : ETuple ($mapped ts)) (v : ETuple ts),
    $all ts x = inr v <-> x = tuple _ ($promote ts (fields _ v)))",
        R"(ltac:(intros ts x v; split;
         [ destruct x as [[] xs]; unfold $all; cbn [fields projT2];
           destruct ($collect ts xs) as [e|ys] eqn:E; [discriminate|];
           intros H; injection H as H; subst v; cbn [tuple fields projT2];
           rewrite (proj1 (proj1 ($cases ts xs) ys) E); reflexivity
         | intros H; rewrite H; apply $round_trip ]))",
        true);
    add(request, "first_error",
        R"(forall (ts : list Type@{u}) (x : ETuple ($mapped ts)) (r : positive),
    $all ts x = inl r <-> $first ts (fields _ x) r)",
        R"(ltac:(intros ts x r; rewrite <- (proj2 ($cases ts (fields _ x)) r);
        unfold $all; destruct ($collect ts (fields _ x)); split; intros H;
        try discriminate; injection H as H; subst; reflexivity))",
        true);
    return plan;
}

void checkLoweredTerms(const Nodes& source, const RuntimeNodes& target, const Loc& loc);

void checkLoweredClauses(const Clauses& source, const RuntimeClauses& target, const Loc& loc) {
    if (source.size() != target.size())
        mismatch(loc, "changed number of branches after erasure");
    for (size_t i = 0; i < source.size(); ++i) {
        if (!target[i].guards.empty() || target[i].loc != source[i].loc)
            mismatch(loc, "changed clause after erasure");
        checkLoweredTerms(source[i].patterns, target[i].patterns, loc);
        checkLoweredTerms(source[i].body, target[i].body, loc);
    }
}

void checkLoweredTerms(const Nodes& source, const RuntimeNodes& target, const Loc& loc) {
    if (source.size() != target.size())
        mismatch(loc, "changed tuple arity or computation after erasure");
    for (size_t i = 0; i < source.size(); ++i) {
        const auto& s = source[i];
        const auto& t = target[i];
        if (!t || s->op != t->op || s->text != t->text || s->module != t->module ||
            s->valueId != t->valueId || s->binding != t->binding || s->loc != t->loc ||
            !equal(s->type, t->type) || t->target || t->stack || t->gc || t->maySuspend)
            mismatch(loc, "changed tuple field, binding or operation after erasure");
        checkLoweredTerms(s->args, t->args, loc);
        checkLoweredClauses(s->clauses, t->clauses, loc);
    }
}
} // namespace

LawPlan tupleAllPlan(const Program& p, const Module& m, const Key& key, const Loc& request) {
    const auto& f = selected(m, key, request);
    for (auto* instance : p.order)
        if (instance->instanceOf == &f)
            checkExpansion(f, *instance);
    return equations(f, request);
}

void checkTupleAllLowering(const Program& p, const RuntimeProgram& runtime) {
    for (const auto& [name, m] : p.modules) {
        for (const auto& [group, loc] : m.laws) {
            if (group.first != "tuple_all")
                continue;
            const auto& f = selected(m, group.second, loc);
            auto module = std::ranges::find(runtime.modules, name, &RuntimeModule::name);
            if (module == runtime.modules.end())
                mismatch(loc, "missing module after erasure");
            for (const auto& [_, instance] : m.functions) {
                if (instance.instanceOf != &f)
                    continue;
                auto key = instance.runtimeKey();
                const auto& functions = module->functions;
                auto it = std::ranges::find(functions, key, &RuntimeFunction::key);
                if (it == functions.end() || !it->instance ||
                    it->tupleExpansion != TupleExpansion::All || it->sourceKey != instance.key ||
                    it->inputs.size() != 1 || !equal(it->inputs[0], instance.sig->inputs[0]) ||
                    !equal(it->output, instance.sig->output) ||
                    std::ranges::count(functions, key, &RuntimeFunction::key) != 1)
                    mismatch(loc, "missing or mismatched instance after erasure");
                checkLoweredClauses(instance.clauses, it->clauses, loc);
            }
        }
    }
}
} // namespace ebi::rocq
