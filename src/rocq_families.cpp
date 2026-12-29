#include "rocq_families.hpp"
#include "ebi/contracts.hpp"
#include "ebi/layout.hpp"
#include "ebi/variants.hpp"
#include "rocq_domains.hpp"

#include <algorithm>

namespace ebi::rocq {
namespace {
[[noreturn]] void unsupported(const Loc& loc, const std::string& reason) {
    fail(loc, "E_ROCQ_UNSUPPORTED: " + reason);
}

bool familyArgument(const Function& f) {
    return f.sig && f.sig->inputs.size() == 1 && f.sig->inputs[0]->kind == K::Adt;
}

// Nonrecursive declarations are ordered sums of tagged products. Generate
// the carrier from all constructors, independently of their use by a client.
class FiniteFamilies {
    const VerificationUnit& unit;
    Document& doc;
    std::set<const Alias*> visiting;
    using Parameters = std::map<std::string, std::string>;

    static std::string tagged(const std::string& label, const std::string& value) {
        return "(prod " + atomSingleton(label) + " " + value + ")";
    }

    std::string product(const Types& fields, const Parameters& params) {
        std::string result = "unit";
        for (const auto& item : std::views::reverse(fields))
            result = "(prod " + field(item, params) + " " + result + ")";
        return result;
    }

    std::string application(const Ty& t, const Parameters& params) {
        for (const auto* alias : unit.inductives) {
            if (alias->module != t->module || alias->key.first != t->name ||
                alias->params.size() != t->args.size())
                continue;
            emit(*alias);
            auto name = familyName(*alias);
            for (const auto& arg : t->args)
                name += " " + field(arg, params);
            return "(" + name + ")";
        }
        unsupported(t->loc, "unresolved finite family " + show(t));
    }

    std::string field(const Ty& t, const Parameters& params) {
        if (t->usageLimit != UsageLimit::None || modeType(t))
            unsupported(t->loc, "resource field in a finite family");
        if (t->kind == K::Var && params.contains(t->name))
            return params.at(t->name);
        if (t->kind == K::Literal)
            return atomSingleton(t->name);
        if (t->kind == K::Adt)
            return application(t, params);
        if (t->kind == K::Product && t->name.empty())
            return product(t->args, params);
        if (t->kind == K::Product && t->name.starts_with('#') && t->layout &&
            t->layout->fieldNames.size() + 1 == t->args.size()) {
            std::string label = "record";
            auto append = [&](const std::string& name) {
                label += std::to_string(name.size()) + ":" + name;
            };
            append(t->module);
            append(t->name.substr(1));
            for (const auto& name : t->layout->fieldNames)
                append(name);
            return tagged(label, product(t->args, params));
        }
        if (t->kind == K::Union && !t->args.empty()) {
            std::set<std::string> tags;
            std::vector<std::string> alternatives;
            for (const auto& item : t->args) {
                auto arm = taggedAlternative(item);
                if (!arm || !tags.insert(arm->tag).second)
                    unsupported(t->loc, "expected disjoint tagged fields in a finite family");
                alternatives.push_back(field(item, params));
            }
            return sumCarrier(alternatives);
        }
        if (t->kind == K::Name && t->module == "ebi" && t->name == "array" && t->args.size() == 2) {
            auto length = layoutLength(t->args.front());
            if (length->kind != K::Integer || *lower(length) < 0)
                unsupported(t->loc, "expected a fixed array length in a finite family");
            return "{items : list " + field(t->args.back(), params) +
                   " | Z.of_nat (List.length items) = " + lower(length)->get_str() + "%Z}";
        }
        if (simpleInt(t) && lower(t) && upper(t)) {
            auto domain =
                "{z : Z | (" + lower(t)->get_str() + " <= z <= " + upper(t)->get_str() + ")%Z}";
            return t->module == "ebi" ? tagged(t->name, domain) : domain;
        }
        if (t->kind == K::Float && t->module == "ebi" && (t->name == "f32" || t->name == "f64")) {
            // The all-ones exponent is excluded on both sides of the
            // sign bit. In particular the two zero encodings remain distinct.
            const bool single = t->name == "f32";
            mpz_class sign = mpz_class(1) << (single ? 31 : 63);
            mpz_class limit = sign - (mpz_class(1) << (single ? 23 : 52));
            mpz_class negativeLimit = sign + limit;
            return tagged(t->name, "{bits : Z | ((0 <= bits < " + limit.get_str() + ") \\/ (" +
                                       sign.get_str() + " <= bits < " + negativeLimit.get_str() +
                                       "))%Z}");
        }
        unsupported(t->loc, "unsupported finite constructor field " + show(t));
    }

public:
    FiniteFamilies(const VerificationUnit& u, Document& d) : unit(u), doc(d) {}

    void emit(const Alias& alias) {
        auto name = familyName(alias);
        if (!alias.inductive || alias.key.second != int(alias.params.size()) ||
            alias.indices.size() != alias.params.size() || alias.constructors.empty() ||
            std::ranges::any_of(alias.indices, [](bool indexed) { return indexed; }))
            unsupported(alias.loc, "expected a finite non-indexed family " + label(alias.key));
        if (doc.claims.contains(name))
            return;
        if (!visiting.insert(&alias).second)
            unsupported(alias.loc, "recursive finite family " + label(alias.key));
        Parameters params;
        std::string binders;
        for (const auto& formal : alias.params) {
            auto binder = "T" + std::to_string(params.size());
            if (formal->kind != K::Var || formal->name == "_" ||
                !params.emplace(formal->name, binder).second)
                unsupported(alias.loc, "expected distinct family type parameters");
            binders += " (" + binder + " : Type)";
        }
        std::set<std::string> tags;
        std::vector<std::string> alternatives;
        for (const auto& ctor : alias.constructors) {
            if (!tags.insert(ctor.tag).second || (!ctor.tuple && !ctor.fields.empty()) ||
                !std::ranges::equal(ctor.result, alias.params,
                                    [](const Ty& a, const Ty& b) { return equal(a, b); }))
                unsupported(ctor.loc, "invalid finite family constructor " + ctor.tag);
            auto tag = name + '\0' + (ctor.tuple ? 't' : 'a') + ctor.tag;
            alternatives.push_back(tagged(tag, product(ctor.fields, params)));
        }
        doc.claim(name, binders.empty() ? "Type" : "forall" + binders + ", Type", alias.loc,
                  "E_PROOF");
        doc.add("Definition " + name + binders + " : Type := " + sumCarrier(alternatives) + ".",
                alias.loc, "E_PROOF");
        visiting.erase(&alias);
    }
};

// The source decides which parameter is the index. The element parameter
// must remain unchanged at zero, in the tail and in the successor result.
struct Family {
    const Alias& alias;
    const Constructor *empty{}, *step{};
    size_t index{}, element{};

    bool owns(const Ty& type) const {
        return type && type->kind == K::Adt && type->module == alias.module &&
               type->name == alias.key.first && type->args.size() == 2 && !type->layout;
    }

    explicit Family(const Alias& a) : alias(a) {
        if (!a.inductive || a.key.second != 2 || a.params.size() != 2 ||
            a.params[0]->kind != K::Var || a.params[1]->kind != K::Var ||
            equal(a.params[0], a.params[1]) || a.indices.size() != 2 ||
            a.indices[0] == a.indices[1] || a.constructors.size() != 2)
            unsupported(a.loc, "expected a linear indexed family " + label(a.key));
        index = a.indices[0] ? 0 : 1;
        element = 1 - index;
        const auto& parameter = a.params[element];
        for (const auto& c : a.constructors) {
            if (c.result.size() != 2 || !equal(c.result[element], parameter))
                unsupported(c.loc, "family constructor changes its element parameter");
            if (!c.tuple && c.fields.empty() && equal(c.result[index], integer(0))) {
                empty = &c;
                continue;
            }
            if (!c.tuple || c.fields.size() != 2 || !equal(c.fields[0], parameter) ||
                !owns(c.fields[1]) || !equal(c.fields[1]->args[element], parameter))
                unsupported(c.loc, "expected an element followed by a recursive family tail");
            const auto& prior = c.fields[1]->args[index];
            const auto& result = c.result[index];
            if (prior->kind != K::Value || prior->name == parameter->name ||
                result->kind != K::Calc || result->module != "ebi" ||
                !((result->name == "succ" && result->args.size() == 1) ||
                  (result->name == "add" && result->args.size() == 2 &&
                   equal(result->args[1], integer(1)))) ||
                !equal(result->args[0], prior))
                unsupported(c.loc, "family successor must advance the tail index by one");
            step = &c;
        }
        if (!empty || !step || empty->tag == step->tag)
            unsupported(a.loc, "expected distinct empty and successor constructors");
    }

    std::string type(const std::string& n, const std::string& t) const {
        return "(" + familyName(alias) + " " + (index ? t + " " + n : n + " " + t) + ")";
    }

    std::string code(const Constructor& c) const {
        // The encoded family name cannot contain a zero byte. Qualifying
        // the tag keeps even identical constructors in distinct families apart.
        return atomCode(familyName(alias) + '\0' + c.tag);
    }
};

Family lookup(const VerificationUnit& unit, const Ty& input, const Loc& loc) {
    for (const auto* a : unit.inductives)
        if (a->module == input->module && a->key.first == input->name &&
            size_t(a->key.second) == input->args.size()) {
            Family family(*a);
            if (family.owns(input))
                return family;
        }
    unsupported(loc, "unknown or explicitly laid out family " + show(input));
}

// The application in an indexed result refers to the evaluated argument
// by valueId. Replace it by the projection of this exact recursive call
// only after checking the declaration, the operand and the expression tree.
Ty bindResult(const Node& e, const Ty& term, const Node& call) {
    if (e->op == Op::Int && equal(term, integer(mpz_class(e->text))))
        return term;
    if (e == call && term->kind == K::App && term->module == call->target->module &&
        term->name == call->target->key.first && term->args.size() == 1 &&
        term->args[0]->kind == K::Meta &&
        term->args[0]->name == "value#" + std::to_string(call->args[0]->valueId))
        return value("$answer");
    if (e->op == Op::BinaryOp && e->text == "+" && e->args.size() == 2 && term->kind == K::Calc &&
        term->module == "ebi" && term->name == "add" && term->args.size() == 2)
        return withArgs(term, {bindResult(e->args[0], term->args[0], call),
                               bindResult(e->args[1], term->args[1], call)});
    unsupported(e->loc, "family result differs from its indexed source obligation");
}

struct Emitter {
    const VerificationUnit& unit;
    const Function& f;
    Document& doc;
    const VectorRenderer& render;

    void line(const std::string& text, const Loc& loc,
              const std::string& code = "E_INDEX_EVIDENCE") {
        doc.add("  " + text, loc, code);
    }

    void result(const Node& body, const Ty& index, const Node& call, VectorLocals env) {
        const Obligation* goal{};
        for (const auto& o : unit.obligations) {
            if (o.definition != &f || o.use.valueId != body->valueId)
                continue;
            if (goal || !o.use.valueId || o.use != evidenceSite(body) || o.loc != body->loc ||
                o.context != f.name() || o.kind != GoalKind::Index || o.goal.op != "=" ||
                !equal(index, o.goal.lhs) || !o.goal.rhs || !o.assumptions.empty() ||
                !o.dependencies.empty())
                unsupported(o.loc, "unexpected family result obligation");
            goal = &o;
        }
        if (!goal || !doc.goals.emplace(goal->id, functionName(f)).second)
            unsupported(body->loc, "missing or duplicate family result obligation");
        auto actual = bindResult(body, goal->goal.rhs, call);
        if (call)
            env.emplace("$answer", "(proj1_sig answer)");
        auto formula = render.relation({"=", index, actual}, env, body->loc);
        auto proof = "evidence_" + std::to_string(goal->id);
        line("let " + proof + " : " + formula + " := ltac:(ebi_auto) in", body->loc);
        line("exist (fun r : nat => r = " + render.index(index, env, body->loc) + ") " +
                 render.index(actual, env, body->loc) + " (eq_sym " + proof + ")",
             body->loc);
    }

    void count() {
        const auto& input = f.sig->inputs[0];
        auto family = lookup(unit, input, f.loc);
        const auto& index = input->args[family.index];
        const auto& element = input->args[family.element];
        const auto& output = f.sig->output;
        if (index->kind != K::Value || element->kind != K::Var || index->name == element->name ||
            output->kind != K::Nat || output->args.size() != 1 || !equal(output->args[0], index) ||
            f.clauses.size() != 2 || f.measure > 0)
            unsupported(f.loc, "expected a generic family fold returning its input length");

        const Clause *base{}, *step{};
        for (const auto& c : f.clauses) {
            if (c.patterns.size() != 1 || !c.guards.empty() || c.body.size() != 1 ||
                !equal(c.patterns[0]->type, input))
                unsupported(c.loc, "unsupported family clause");
            const auto& p = c.patterns[0];
            if (p->op == Op::Atom && p->text == family.empty->tag)
                base = &c;
            else if (p->op == Op::Tuple && p->args.size() == 3 && p->args[0]->op == Op::Atom &&
                     p->args[0]->text == family.step->tag && p->args[1]->op == Op::Var &&
                     equal(p->args[1]->type, element) && p->args[2]->op == Op::Var &&
                     p->args[2]->binding && p->args[1]->binding != p->args[2]->binding)
                step = &c;
        }
        if (!base || !step)
            unsupported(f.loc, "expected one empty and one successor family pattern");
        const auto& tail = step->patterns[0]->args[2];
        auto prior = calc("sub", {index, integer(1)});
        if (!family.owns(tail->type) || !equal(tail->type->args[family.element], element) ||
            !equal(tail->type->args[family.index], prior))
            unsupported(tail->loc, "family tail has an incompatible index or element type");
        Node recursive;
        walk(step->body[0], [&](const Node& e) {
            if (e->op != Op::Call)
                return;
            if (recursive || e->target != &f || e->args.size() != 1 || e->args[0]->op != Op::Var ||
                e->args[0]->binding != tail->binding || !equal(tail->type, e->args[0]->type) ||
                e->type->kind != K::Nat || e->type->args.size() != 1 ||
                !equal(e->type->args[0], prior))
                unsupported(e->loc, "recursive family call requires the matched tail");
            recursive = e;
        });
        if (!recursive)
            unsupported(step->loc, "expected a direct recursive call on the family tail");

        const auto name = functionName(f);
        auto args = "(T : Type) (n : nat) (input : " + family.type("n", "T") + ")";
        std::string outputType = "{r : nat | r = n}";
        doc.claim(name, "forall " + args + ", " + outputType, f.loc, "E_PROOF");
        doc.add("Definition " + name + " " + args + " : " + outputType + " :=", f.loc, "E_PROOF");
        line("let fix visit (items : list T) (k : nat) (shape : List.length items = k)", f.loc);
        line("    {struct items} : {r : nat | r = k} :=", f.loc);
        line("match items as xs return List.length xs = k -> {r : nat | r = k} with", f.loc);
        VectorLocals env{{index->name, "k"}};
        line("| nil => fun at_zero =>", base->loc);
        line("let empty_index : 0 = k := at_zero in", base->loc);
        result(base->body[0], index, {}, env);
        line("| cons head tail => fun at_step =>", step->loc);
        line("let step_index : S (List.length tail) = k := at_step in", step->loc);
        auto size = render.index(prior, env, tail->loc);
        line("let tail_index : List.length tail = " + size + " := ltac:(ebi_auto) in", tail->loc);
        line("let answer := visit tail " + size + " tail_index in", recursive->loc, "E_PROOF");
        result(step->body[0], index, recursive, env);
        line("end shape in", f.loc, "E_COVERAGE");
        line("visit (snd (proj1_sig input)) n (proj2 (proj2_sig input)).", f.loc, "E_PROOF");
    }

    // A recursive constructor argument generates a separate, closed index
    // theorem. The pure emitter checks that theorem after the definitions.
    // Here we also tie it to the exact tail that supplied the index.
    void tailSite(const Node& tail, const Ty& size) const {
        unsigned found = 0;
        for (const auto& o : unit.obligations) {
            if (o.definition || o.context != f.name() || o.use.valueId != tail->valueId)
                continue;
            if (!o.use.valueId || o.use != evidenceSite(tail) || o.loc != tail->loc ||
                o.kind != GoalKind::Index || o.goal.op != "=" || !equal(o.goal.lhs, size) ||
                !equal(o.goal.rhs, size) || !o.assumptions.empty() || !o.dependencies.empty())
                unsupported(o.loc, "family constructor index differs from its actual tail");
            ++found;
        }
        if (found != 1)
            unsupported(tail->loc, "missing or duplicate family tail index");
    }

    void client() {
        if (f.clauses.size() != 1 || !f.clauses[0].patterns.empty() ||
            !f.clauses[0].guards.empty() || f.clauses[0].body.size() != 1)
            unsupported(f.loc, "expected a closed family application");
        const auto& call = f.clauses[0].body[0];
        if (call->op != Op::Call || !call->target || !familyArgument(*call->target) ||
            !doc.definitions.contains(call->target) || call->args.size() != 1 ||
            call->type->kind != K::Nat || call->type->args.size() != 1)
            unsupported(call->loc, "expected a checked family fold");
        auto family = lookup(unit, call->target->sig->inputs[0], call->loc);

        // Read all constructor shapes and actual payloads before selecting
        // their common carrier. No inhabitants are needed for the empty list.
        Nodes nodes;
        bool atoms = false, integers = false, negative = false;
        for (Node current = call->args[0];; current = current->args[2]) {
            if (!family.owns(current->type) || current->stack || current->gc)
                unsupported(current->loc, "incompatible family constructor");
            nodes.push_back(current);
            if (current->op == Op::Atom && current->text == family.empty->tag)
                break;
            if (current->op != Op::Tuple || current->args.size() != 3 ||
                current->args[0]->op != Op::Atom || current->args[0]->text != family.step->tag)
                unsupported(current->loc, "expected the declared family constructor");
            const auto& item = current->args[1];
            const auto& tail = current->args[2];
            const auto& element = current->type->args[family.element];
            if (item->op == Op::Int && equal(item->type, integer(mpz_class(item->text)))) {
                integers = true;
                negative |= mpz_class(item->text) < 0;
            } else if (item->op == Op::Atom && equal(item->type, atom(item->text)))
                atoms = true;
            else
                unsupported(item->loc, "expected a literal integer or atom family element");
            if ((atoms && integers) || !subtype(item->type, element) || !family.owns(tail->type) ||
                !subtype(tail->type->args[family.element], element))
                unsupported(item->loc, "expected a common family element type");
            tailSite(tail, tail->type->args[family.index]);
        }
        std::string carrier = atoms ? "positive" : !integers ? "Empty_set" : negative ? "Z" : "nat";
        auto expected = f.sig->output;
        bool indexed = expected->kind == K::Nat && expected->args.size() == 1;
        if (!indexed && !equal(expected, natural()))
            unsupported(f.loc, "expected a natural family result");
        auto type =
            indexed ? "{r : nat | r = " + render.index(expected->args[0], {}, f.loc) + "}" : "nat";
        auto name = functionName(f);
        doc.claim(name, type, f.loc, "E_PROOF");
        doc.add("Definition " + name + " : " + type + " :=", f.loc, "E_PROOF");

        std::string previous, size;
        for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
            const auto& e = *it;
            size = render.index(e->type->args[family.index], {}, e->loc);
            auto cell = "cell_" + std::to_string(e->valueId);
            auto list = "(@nil " + carrier + ")";
            std::string proof = "eq_refl";
            auto code = family.code(previous.empty() ? *family.empty : *family.step);
            if (!previous.empty()) {
                auto& literal = e->args[1]->text;
                auto item = atoms ? atomCode(literal) : mpz_class(literal).get_str();
                if (negative)
                    item = "(" + item + ")%Z";
                list = "(cons " + item + " (snd (proj1_sig " + previous + ")))";
                proof = "(f_equal S (proj2 (proj2_sig " + previous + ")))";
            }
            line("let " + cell + " : " + family.type(size, carrier) + " :=", e->loc);
            line("  exist _ (" + code + ", " + list + ") (conj eq_refl " + proof + ") in", e->loc);
            previous = cell;
        }
        auto length = render.index(call->type->args[0], {}, call->loc);
        line("let answer : {r : nat | r = " + length + "} := " + functionName(*call->target) + " " +
                 carrier + " " + size + " " + previous + " in",
             call->loc);
        if (indexed) {
            result(call, expected->args[0], call, {});
            line(".", f.loc);
        } else
            line("proj1_sig answer.", call->loc);
    }
};
} // namespace

bool familyDefinition(const Function& f) {
    if (familyArgument(f))
        return true;
    if (!f.sig || !f.sig->inputs.empty())
        return false;
    bool found = false;
    walk(f.clauses, [&](const Node& e) {
        found |= e->op == Op::Call && e->target && familyArgument(*e->target);
    });
    return found;
}

void emitFamilies(const VerificationUnit& unit, Document& doc) {
    FiniteFamilies finite(unit, doc);
    for (const auto* alias : unit.inductives) {
        if (std::ranges::none_of(alias->indices, [](bool indexed) { return indexed; })) {
            finite.emit(*alias);
            continue;
        }
        // In this two-constructor family the list spine determines every tag.
        // Store the actual outer tag and prove that it agrees with the spine.
        // The other conjunct relates the stored elements to the declared index.
        Family family(*alias);
        auto name = familyName(*alias);
        std::string params = family.index ? "(T : Type) (n : nat)" : "(n : nat) (T : Type)";
        doc.claim(name, "forall " + params + ", Type", alias->loc, "E_PROOF");
        doc.add("Definition " + name + " " + params + " : Type :=", alias->loc, "E_PROOF");
        doc.add("  {p : (positive * list T)%type |", alias->loc, "E_PROOF");
        doc.add("   fst p = (match snd p with", alias->loc, "E_PROOF");
        doc.add("     | nil => " + family.code(*family.empty), family.empty->loc, "E_PROOF");
        doc.add("     | cons _ _ => " + family.code(*family.step), family.step->loc, "E_PROOF");
        doc.add("     end) /\\ List.length (snd p) = n}.", alias->loc, "E_PROOF");
    }
}

void emitFamilyDefinition(const VerificationUnit& unit, const Function& f, Document& doc,
                          const VectorRenderer& renderer) {
    if (f.mode != Mode::Total || !f.sig || f.external || !f.sig->constraints.empty() ||
        !f.sig->interfaces.empty())
        unsupported(f.loc, "expected an unconstrained total family definition");
    Emitter emit{unit, f, doc, renderer};
    if (familyArgument(f))
        emit.count();
    else
        emit.client();
    doc.definitions.emplace(&f, functionName(f));
}
} // namespace ebi::rocq
