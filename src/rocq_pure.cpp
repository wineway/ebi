#include "ebi/rocq.hpp"

#include "ebi/callbacks.hpp"
#include "rocq_families.hpp"
#include "rocq_payload.hpp"
#include "rocq_tuples.hpp"
#include "rocq_vectors.hpp"

#include <algorithm>

namespace ebi::rocq {
namespace {
// Gallina must only see compiler-created identifiers. Encode punctuation,
// including the escape character itself, so names cannot alias or add syntax.
std::string encode(std::string_view name) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (unsigned char c : name) {
        if (('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9'))
            result += c;
        else {
            result += '_';
            result += digits[c >> 4];
            result += digits[c & 15];
        }
    }
    return result;
}
} // namespace

std::string functionName(const Function& f) {
    return "ef_" + encode(f.module) + "__" + encode(f.key.first) + "__" +
           std::to_string(f.key.second);
}

std::string familyName(const Alias& family) {
    return "ei_" + encode(family.module) + "__" + encode(family.key.first) + "__" +
           std::to_string(family.key.second);
}

// Start with a one bit to distinguish even empty and zero-prefixed
// spellings. Atoms in both indexed families and finite domains use this
// representation in Gallina, independent of their native module IDs.
std::string atomCode(std::string_view text) {
    mpz_class code = 1;
    for (unsigned char byte : text)
        code = (code << 8) + byte;
    return code.get_str() + "%positive";
}

namespace {
[[noreturn]] void unsupported(const Loc& loc, const std::string& detail) {
    fail(loc, "E_ROCQ_UNSUPPORTED: " + detail);
}

std::string code(GoalKind kind) {
    switch (kind) {
    case GoalKind::Index:
        return "E_INDEX_EVIDENCE";
    case GoalKind::NatSub:
        return "E_NAT_SUB";
    case GoalKind::Proposition:
        return "E_PROOF";
    case GoalKind::Reflexivity:
        return "E_REFL";
    case GoalKind::Coverage:
        return "E_COVERAGE";
    }
    throw Error("invalid verification goal kind");
}

std::string paren(std::string text) {
    return "(" + text + ")";
}
std::string binder(const std::string& name) {
    return "k_" + encode(name);
}
std::string numeral(const std::string& text) {
    auto n = mpz_class(text, 10);
    return n < 0 ? "(" + n.get_str() + ")%Z" : n.get_str();
}

Ty domain(const Ty& t) {
    return t->kind == K::Val ? t->args[1] : t;
}
// Ebi allows a length or a proposition to mention a later value parameter.
// Gallina binders only see preceding parameters. Keep the same source order
// within each group at the declaration and at both kinds of application.
void orderBinders(const Function& f, std::vector<std::string>& args) {
    std::vector<std::string> values, vectors, proofs;
    for (size_t i = 0; i < args.size(); ++i) {
        auto kind = domain(f.sig->inputs[i])->kind;
        if (kind == K::Predicate)
            proofs.push_back(std::move(args[i]));
        else if (kind == K::Vector)
            vectors.push_back(std::move(args[i]));
        else
            values.push_back(std::move(args[i]));
    }
    args = std::move(values);
    for (auto& v : vectors)
        args.push_back(std::move(v));
    for (auto& proof : proofs)
        args.push_back(std::move(proof));
}
bool singleton(const Ty& t) {
    return t->kind == K::Nat || t->kind == K::Index;
}
bool bounded(const Ty& t) {
    return singleton(t) || t->kind == K::Fin || finUnion(t);
}
bool nat(const Ty& t) {
    return t && (bounded(t) || (simpleInt(t) && subtype(t, natural())));
}
// Subtracting an interior literal from a natural domain produces a
// union of ranges. They share one term representation. This does not
// broaden the accepted parameter or result contracts.
bool naturalTerm(const Ty& t) {
    return nat(t) || (t && t->kind == K::Union && !t->args.empty() &&
                      std::ranges::all_of(t->args, naturalTerm));
}
// A plain arrow cannot express a restricted domain or a dependent result.
// Keep such functions outside this model until they carry their own proofs.
bool naturalCallback(const Ty& t) {
    return t && t->kind == K::Fun && (t->args.size() == 1 || t->args.size() == 2) &&
           std::ranges::all_of(t->args, [](const Ty& part) { return equal(part, natural()); });
}
bool signedInteger(const Ty& t) {
    return t && simpleInt(t) && !nat(t);
}
// Instantiating val(I, integer()) with a natural or a literal can remove
// the only occurrence of I. Keep the original comparison's carrier.
bool signedPredicate(const Ty& predicate, const Function& f) {
    if (predicate->kind != K::Predicate)
        return false;
    for (const auto& input : f.sig->inputs)
        if (input->kind == K::Val && signedInteger(domain(input)))
            for (const auto& operand : predicate->args)
                if (equal(operand, input->args[0]))
                    return true;
    return false;
}
std::string embed(const std::string& term) {
    return paren("Z.of_nat " + term);
}
bool primitive(const Node& e, std::string_view name) {
    return e->op == Op::Call && !e->target && e->module == "ebi" && e->text == name;
}

std::string project(const Ty& result, std::string value) {
    return bounded(result) ? paren("proj1_sig " + value) : value;
}

struct Context {
    Loc loc;
    const Function* function{};
    std::optional<size_t> decreasing;
    std::map<std::string, std::string> symbols;
    std::set<std::string> integers;
    std::map<unsigned, std::string> variables;
    bool bind(const std::string& key, const std::string& name, const Ty& t) {
        if (!symbols.emplace(key, name).second)
            return false;
        if (signedInteger(domain(t)))
            integers.insert(key);
        return true;
    }
    std::string symbol(const std::string& key) const {
        if (auto found = symbols.find(key); found != symbols.end())
            return found->second;
        unsupported(loc, "unbound value index " + key);
    }
    void variable(const Node& pattern, const std::string& term) {
        if (pattern->op != Op::Var)
            unsupported(pattern->loc, "refutable binding");
        if (pattern->text == "_")
            return;
        if (!variables.emplace(pattern->binding, term).second)
            unsupported(pattern->loc, "repeated variable in verified pattern");
        bind("v" + std::to_string(pattern->binding), term, pattern->type);
    }
};

// The same formal constraints are checked at the declaration and at every
// call with its actual arguments. In particular fin(N) | fin(M) is one
// disjunction, not separate proof arguments or the first branch alone.
struct Constraint {
    size_t parameter;
    std::string formula;
};

class Emitter {
    const VerificationUnit& unit;
    Document& doc;
    std::map<const Type*, const Obligation*> subtractions;
    std::map<const Function*, std::multimap<unsigned, const Obligation*>> linked;
    std::map<std::pair<unsigned, std::string>, std::string> checkedIndices;
    std::map<std::string, std::string> operands;
    unsigned temporary{};
    bool conditionalResult{};

    // All runtime proof operands are emitted as typed expressions. Keep
    // them on their own lines even when their result is discarded.
    std::string local(std::string rhs, const Loc& site, std::string error,
                      const std::string& expected = {}) {
        auto name = "v_" + std::to_string(++temporary);
        auto annotation = expected.empty() ? std::string{} : " : " + expected;
        doc.add("  let " + name + annotation + " := " + rhs + " in", site, std::move(error));
        return name;
    }

    std::string checkIndex(const Node& e, const std::string& formula,
                           const std::string& diagnostic = "E_INDEX_EVIDENCE") {
        auto [it, added] = checkedIndices.try_emplace({e->valueId, formula});
        if (added) {
            // A closed atom application can hide the divisor or a subtraction
            // operand behind a dependent match. Reduce it only in the proof.
            auto tactic = e->op == Op::BinaryOp && payloadExpression(e)
                              ? "ltac:(try ebi_auto; cbn; lia)"
                              : "ltac:(ebi_auto)";
            it->second = local(tactic, e->loc, diagnostic, formula);
        }
        return it->second;
    }

    const Function& callee(const Ty& t) const {
        auto m = unit.program.modules.find(t->module);
        auto key = Key{t->name, static_cast<int>(t->args.size())};
        if (m == unit.program.modules.end() || !m->second.functions.contains(key))
            unsupported(t->loc, "unresolved type-level application " + show(t));
        auto& f = m->second.functions.at(key);
        if (!doc.definitions.contains(&f))
            unsupported(t->loc, "unchecked type-level application " + show(t));
        return f;
    }

    void begin(const std::string& name, const std::vector<std::string>& args,
               const std::string& result, const Loc& loc, const std::string& diagnostic,
               const std::string& decreasing = {}) {
        auto params = join(args, " ");
        auto fullType = args.empty() ? result : "forall " + params + ", " + result;
        doc.claim(name, fullType, loc, diagnostic);
        std::string keyword = decreasing.empty() ? "Definition " : "Fixpoint ";
        if (!decreasing.empty())
            params += " {struct " + decreasing + "}";
        doc.add(keyword + name + (params.empty() ? "" : " " + params) + " : " + result + " :=", loc,
                diagnostic);
    }

    // Render the original tree. Reducing either side in the compiler would
    // change which terms can be proved by conversion alone.
    std::string index(const Ty& t, const Context& ctx) {
        if (!t)
            unsupported(ctx.loc, "unknown operand of an index");
        const auto& xs = t->args;
        switch (t->kind) {
        case K::Integer:
            return numeral(t->name);
        case K::Value:
            return ctx.symbol(t->name);
        case K::Meta:
            if (ctx.function && operands.contains(t->name))
                return operands.at(t->name);
            break;
        case K::Val:
            return index(xs[0], ctx);
        case K::Calc: {
            if (t->name == "succ")
                return paren("S " + index(xs[0], ctx));
            if (t->name == "length")
                return paren("List.length (proj1_sig " + index(xs[0], ctx) + ")");
            if (xs.size() != 2)
                break;
            auto left = index(xs[0], ctx);
            auto args = left + " " + index(xs[1], ctx);
            if (t->name == "add")
                return paren("ebi_add " + args);
            if (t->name == "mul")
                return paren("ebi_mul " + args);
            if (t->name != "sub")
                break;
            // Check a registered source premise first. A predecessor
            // introduced by matching needs its own proof in the local scope.
            std::string bound = "ltac:(ebi_auto)";
            if (auto it = subtractions.find(t.get()); it != subtractions.end()) {
                const auto& premise = *it->second;
                bound = doc.goals.at(premise.id);
                for (auto& var : premise.parameters())
                    bound += " " + ctx.symbol(var);
                for (size_t i = 0; i < premise.assumptions.size(); ++i)
                    bound += " ltac:(ebi_auto)";
            }
            return paren("ebi_index_sub " + args + " " + paren(bound));
        }
        case K::App: {
            const auto& f = callee(t);
            std::vector<std::string> args;
            for (size_t i = 0; i < xs.size(); ++i) {
                const auto& x = xs[i];
                auto expected = domain(f.sig->inputs[i]);
                if (x->kind == K::Name && x->module == "ebi" && x->args.size() == 1 &&
                    (x->name == "auto" || x->name == "refl") && expected->kind == K::Predicate) {
                    std::string proof = x->name == "auto" ? "ltac:(ebi_auto)" : "eq_refl";
                    auto proposition = type(x->args[0], ctx, signedPredicate(expected, f));
                    args.push_back(paren(proof + " : " + proposition));
                } else {
                    auto term = index(x, ctx);
                    args.push_back(signedInteger(expected) && !isInteger(x, ctx) ? embed(term)
                                                                                 : term);
                }
            }
            return application(f, std::move(args), nullptr);
        }
        default:
            break;
        }
        unsupported(ctx.loc, "index " + show(t));
    }

    bool isInteger(const Ty& t, const Context& ctx) const {
        if (t->kind == K::Value)
            return ctx.integers.contains(t->name);
        if (t->kind == K::App)
            return signedInteger(callee(t).sig->output);
        return signedInteger(domain(t));
    }

    std::string membership(const Ty& t, const std::string& value, const Context& ctx) {
        if (singleton(t))
            return paren(value + " = " + index(t->args[0], ctx));
        if (t->kind == K::Fin)
            return paren(value + " < " + index(t->args[0], ctx));
        if (!finUnion(t))
            unsupported(ctx.loc, "membership in " + show(t));
        std::vector<std::string> branches;
        for (auto& arm : t->args)
            branches.push_back(value + " < " + index(arm->args[0], ctx));
        return paren(join(branches, " \\/ "));
    }

    std::string relation(const Relation& r, const Context& ctx, bool overZ = false) {
        if (r.op == "member")
            return membership(r.rhs, index(r.lhs, ctx), ctx);
        std::string op;
        if (r.op == "=" || r.op == "==" || r.op == "=:=")
            op = "=";
        else if (r.op == "=/=" || r.op == "/=")
            op = "<>";
        else if (r.op == "=<")
            op = "<=";
        else if (r.op == "<" || r.op == "<=" || r.op == ">" || r.op == ">=")
            op = r.op;
        else
            unsupported(ctx.loc, "relation " + r.op);
        auto lhs = index(r.lhs, ctx), rhs = index(r.rhs, ctx);
        bool leftZ = isInteger(r.lhs, ctx), rightZ = isInteger(r.rhs, ctx);
        if (overZ || leftZ || rightZ)
            return paren((leftZ ? lhs : embed(lhs)) + " " + op + " " +
                         (rightZ ? rhs : embed(rhs))) +
                   "%Z";
        return paren(lhs + " " + op + " " + rhs);
    }

    std::string type(const Ty& t, const Context& ctx, bool overZ = false) {
        if (t->kind == K::Val)
            return type(domain(t), ctx, overZ);
        if (t->kind == K::Predicate) {
            std::string op;
            if (t->name == "eq")
                op = "=";
            else if (t->name == "lt")
                op = "<";
            else if (t->name == "le")
                op = "<=";
            else if (t->name == "ne")
                op = "=/=";
            else
                unsupported(ctx.loc, "predicate " + t->name);
            return relation({op, t->args[0], t->args[1]}, ctx, overZ);
        }
        if (nat(t))
            return "nat";
        if (simpleInt(t))
            return "Z";
        if (ctx.function && naturalCallback(t))
            return t->args.size() == 1 ? "(unit -> nat)" : "(nat -> nat)";
        if (t->kind == K::Vector) {
            // Diagnose an unsupported element type before inspecting its extent,
            // regardless of the host compiler's operand evaluation order.
            auto element = type(t->args[1], ctx);
            auto extent = index(t->args[0], ctx);
            return "{xs : list " + paren(element) + " | List.length xs = " + extent + "}";
        }
        unsupported(ctx.loc, "value type " + show(t));
    }

    // A singleton introduced by the first nat(N) binds N. Subsequent
    // occurrences constrain their own operands to that same binder.
    std::vector<Constraint> constraints(const Function& f, const std::vector<std::string>& args,
                                        Context& ctx) {
        const auto& inputs = f.sig->inputs;
        std::vector<Constraint> result;
        std::set<size_t> equalities;
        for (size_t i = 0; i < inputs.size(); ++i) {
            auto& input = inputs[i];
            if (input->kind != K::Val && !singleton(input))
                continue;
            auto& key = input->args[0];
            if (key->kind != K::Value || !ctx.bind(key->name, args[i], input))
                equalities.insert(i);
        }
        // An inner singleton may introduce its own index. Explicit
        // parameters, including later ones, take precedence over it.
        for (size_t i = 0; i < inputs.size(); ++i) {
            auto t = domain(inputs[i]);
            if (inputs[i]->kind == K::Val && singleton(t) && t->args[0]->kind == K::Value)
                ctx.bind(t->args[0]->name, args[i], t);
        }
        for (size_t i = 0; i < inputs.size(); ++i) {
            auto& input = inputs[i];
            auto t = domain(input);
            if (equalities.contains(i))
                result.push_back({i, paren(args[i] + " = " + index(input->args[0], ctx))});
            if (t->kind == K::Fin || finUnion(t) || (input->kind == K::Val && singleton(t)))
                result.push_back({i, membership(t, args[i], ctx)});
            if (signedInteger(t)) {
                if (auto n = lower(t))
                    result.push_back({i, paren(n->get_str() + " <= " + args[i]) + "%Z"});
                if (auto n = upper(t))
                    result.push_back({i, paren(args[i] + " <= " + n->get_str()) + "%Z"});
            } else if (simpleInt(t)) {
                if (auto n = lower(t); n && *n > 0)
                    result.push_back({i, paren(n->get_str() + " <= " + args[i])});
                if (auto n = upper(t))
                    result.push_back({i, paren(args[i] + " <= " + numeral(n->get_str()))});
            }
        }
        return result;
    }

    // Ordinary functions do not enter Gallina. A missing nil/cons row of
    // two equally indexed integer vectors has a standalone theorem. Check
    // the original column order and both row facts before asking the kernel
    // to derive False. No specialization request supplies a premise.
    bool vectorCoverage(const Obligation& o) const {
        const auto& row = o.goal.lhs;
        if (o.goal.op != "empty" || !row || row->kind != K::Product || row->args.size() != 2 ||
            o.assumptions.size() != 2 || row->args[0]->kind == row->args[1]->kind)
            return false;
        auto it = std::ranges::find(unit.order, o.context, &Function::name);
        if (it == unit.order.end() || (*it)->pure() || !(*it)->sig || (*it)->clauses.empty() ||
            (*it)->clauses.front().loc != o.loc)
            return false;
        const auto& inputs = (*it)->sig->inputs;
        if (inputs.size() != 2 || !equal(inputs[0], inputs[1]) || inputs[0]->kind != K::Vector ||
            !equal(inputs[0]->args[1], range({}, {})))
            return false;
        for (size_t i = 0; i < inputs.size(); ++i) {
            auto k = row->args[i]->kind;
            const auto& premise = o.assumptions[i];
            if ((k != K::Nil && k != K::Cons) || premise.op != (k == K::Nil ? "=" : ">") ||
                !equal(premise.lhs, inputs[i]->args[0]) || !equal(premise.rhs, integer(0)) ||
                premise.sources.size() != 1 || premise.sources.front() != EvidenceSite{o.loc})
                return false;
        }
        return true;
    }

    void goal(const Obligation& o) {
        if (o.kind == GoalKind::Coverage && !vectorCoverage(o))
            unsupported(o.loc, "coverage outside a definition");
        Context ctx{o.loc};
        std::vector<std::string> args;
        for (auto& var : o.parameters()) {
            args.push_back(paren(binder(var) + " : " + type(o.binders.at(var), ctx)));
            ctx.bind(var, binder(var), o.binders.at(var));
        }
        for (size_t i = 0; i < o.assumptions.size(); ++i)
            args.push_back(
                paren("h_" + std::to_string(i + 1) + " : " + relation(o.assumptions[i], ctx)));
        auto name = "ebi_goal_" + std::to_string(o.id);
        auto error = code(o.kind);
        begin(name, args, o.kind == GoalKind::Coverage ? "False" : relation(o.goal, ctx), o.loc,
              error);
        doc.add(o.kind == GoalKind::Reflexivity ? "  eq_refl." : "  ltac:(ebi_auto).", o.loc,
                error);
        doc.goals.emplace(o.id, name);
        if (o.subtraction)
            subtractions.emplace(o.subtraction.get(), &o);
    }

    std::string application(const Function& f, std::vector<std::string> args, const Expr* call) {
        if (vectorDefinition(f))
            return vectorApplication(f, args);
        Context actual{call ? call->loc : f.loc};
        auto checks = constraints(f, args, actual);
        orderBinders(f, args);
        for (auto& check : checks) {
            if (call)
                args.push_back(checkIndex(call->args[check.parameter], check.formula));
            else
                args.push_back(paren("ltac:(ebi_auto) : " + check.formula));
        }
        auto term = paren(functionName(f) + (args.empty() ? "" : " " + join(args, " ")));
        return project(f.sig->output, term);
    }

    std::string proof(const Node& e, const Context& ctx) {
        if (e->text == "refl")
            return "eq_refl";
        if (e->text == "auto")
            return "ltac:(ebi_auto)";
        if (e->text == "exact")
            return expression(e->args[0], ctx);
        if (e->text == "symm")
            return paren("eq_sym " + expression(e->args[0], ctx));
        if (e->text == "induction") {
            const auto& x = e->args[0];
            if (x->op != Op::Var || !nat(x->type))
                unsupported(e->loc, "induction requires a natural variable");
            return "ltac:(induction " + expression(x, ctx) + "; cbn; ebi_auto)";
        }
        if (e->text == "congr") {
            const auto& ref = e->args[0];
            auto f = ref->target;
            if (ref->op != Op::Ref || !f || f->mode != Mode::Total || f->key.second != 1 ||
                !doc.definitions.contains(f))
                unsupported(ref->loc, "congruence requires a verified unary function");
            Context actual{ref->loc};
            if (!constraints(*f, {"x"}, actual).empty())
                unsupported(ref->loc, "congruence with constrained inputs");
            auto apply = project(f->sig->output, paren(functionName(*f) + " x"));
            return paren("f_equal (fun x => " + apply + ") " + expression(e->args[1], ctx));
        }
        if (e->text == "trans" || e->text == "rewrite") {
            auto first = expression(e->args[0], ctx);
            auto second = expression(e->args[1], ctx);
            if (e->text == "trans")
                return paren("eq_trans " + first + " " + second);
            // Require exactly one residual goal after rewriting. Even a
            // reflexive equality must consume the supplied second proof.
            return "ltac:(rewrite " + first + "; [ exact " + second + " ])";
        }
        unsupported(e->loc, "proof operation " + e->text);
    }

    // A linked obligation is discharged where the checked expression occurs.
    // Keep the original proposition even when conversion or an inferred
    // argument type could make a simpler one look sufficient.
    std::string expression(const Node& e, const Context& ctx, const Ty& expected = {},
                           bool overZ = false) {
        auto term = operand(e, ctx);
        if ((naturalTerm(e->type) || naturalCallback(e->type)) && e->valueId)
            operands.emplace("value#" + std::to_string(e->valueId), term);
        auto [first, last] = linked[ctx.function].equal_range(e->valueId);
        for (auto it = first; it != last; ++it) {
            const auto& o = *it->second;
            if (!o.use.valueId || o.use != evidenceSite(e) || o.loc != e->loc)
                continue;
            auto formula = relation(o.goal, ctx, overZ);
            if (o.kind == GoalKind::Index) {
                checkIndex(e, formula);
            } else if ((o.kind == GoalKind::Proposition && primitive(e, "auto")) ||
                       (o.kind == GoalKind::Reflexivity && primitive(e, "refl"))) {
                if (type(e->type, ctx, overZ) != formula)
                    unsupported(o.loc, "mismatched proof argument");
                term = local(term, o.loc, code(o.kind), formula);
            } else
                unsupported(o.loc, "unhandled proof operation at " + o.context);
            if (!doc.goals.emplace(o.id, functionName(*ctx.function)).second)
                unsupported(o.loc, "reused verification site");
        }
        return expected && signedInteger(domain(expected)) && naturalTerm(e->type) ? embed(term)
                                                                                   : term;
    }

    // In a single-arm conditional, a constructor and its pattern can
    // be checked field by field. Numeric operands get ordinary local
    // definitions, including discarded ones with proof obligations.
    void bindKnown(const Node& pattern, const Node& subject, const Context& env, Context& scope) {
        if (pattern->op == Op::Tuple && subject->op == Op::Tuple &&
            pattern->args.size() == subject->args.size()) {
            for (size_t i = 0; i < pattern->args.size(); ++i)
                bindKnown(pattern->args[i], subject->args[i], env, scope);
            return;
        }
        if ((pattern->op == Op::Atom || pattern->op == Op::Int) && subject->op == pattern->op &&
            subject->text == pattern->text)
            return;
        if (pattern->op == Op::Var && pattern->text == "_" && subject->op == Op::Atom)
            return; // Includes the synthetic prefix of a scoped sequence.
        if (pattern->op == Op::Match && pattern->args.size() == 2 && naturalTerm(subject->type)) {
            auto& first = pattern->args[0];
            auto term = local(expression(subject, env), subject->loc, "E_PROOF");
            if (first->op == Op::Var)
                scope.variable(first, term);
            else if (first->op != Op::Int || subject->op != Op::Int || first->text != subject->text)
                unsupported(first->loc, "expected an irrefutable final conditional pattern");
            scope.variable(pattern->args[1], term);
            return;
        }
        if (pattern->op == Op::Var && naturalTerm(subject->type)) {
            auto term = local(expression(subject, env), subject->loc, "E_PROOF");
            scope.variable(pattern, term);
            return;
        }
        unsupported(pattern->loc, "conditional pattern requires a known constructor");
    }

    std::string conditional(const Node& e, const Context& ctx) {
        if (e->args.size() != 1 || e->clauses.empty() || e->clauses.size() > 2 ||
            !naturalTerm(e->type) || std::ranges::any_of(e->clauses, [](const Clause& row) {
                return !row.guards.empty() || row.patterns.size() != 1;
            }))
            unsupported(e->loc, "expected a natural conditional result");
        const auto& subject = e->args[0];
        const auto& hit = e->clauses.front();
        auto pattern = hit.patterns.front();
        Context success = ctx;
        if (e->clauses.size() == 1) {
            bindKnown(pattern, subject, ctx, success);
            return sequence(hit.body, success, e->type);
        }
        // A final ?= binds the full subject in addition to the user
        // pattern. Both outcomes return that same evaluated term.
        if (!naturalTerm(subject->type))
            unsupported(subject->loc, "expected a natural conditional subject");
        auto value = local(expression(subject, ctx), subject->loc, "E_PROOF");
        if (pattern->op == Op::Match && pattern->args.size() == 2) {
            success.variable(pattern->args[1], value);
            pattern = pattern->args[0];
        }
        if (pattern->op != Op::Int || !nat(pattern->type))
            unsupported(pattern->loc, "expected a natural literal conditional pattern");
        auto& miss = e->clauses.back();
        Context failure = ctx;
        failure.variable(miss.patterns.front(), value);
        auto n = std::to_string(++temporary);
        auto name = "v_" + n;
        conditionalResult = true;
        doc.add("  let " + name + " : nat := match Nat.eq_dec " + value + " " +
                    numeral(pattern->text) + " with",
                e->loc, "E_COVERAGE");
        // Keep local proofs and their supporting operands in the matching
        // branch. A successful comparison is never a premise of the miss.
        auto previous = operands;
        doc.add("  | left hit_" + n + " =>", pattern->loc, "E_PROOF");
        auto yes = sequence(hit.body, success, e->type);
        doc.add("  " + yes, hit.body.back()->loc, "E_PROOF");
        operands = previous;
        doc.add("  | right miss_" + n + " =>", miss.loc, "E_PROOF");
        auto no = sequence(miss.body, failure, e->type);
        doc.add("  " + no, miss.body.back()->loc, "E_PROOF");
        operands = std::move(previous);
        doc.add("  end in", e->loc, "E_COVERAGE");
        return name;
    }

    std::string callback(const Node& e, const Context& ctx) {
        if (e->op == Op::Ref) {
            const auto* f = e->target;
            if (!f || f->external || f->mode != Mode::Total || !doc.definitions.contains(f) ||
                !naturalCallback(e->type) || e->origin ||
                !equal(e->type, function(f->sig->inputs, f->sig->output)))
                unsupported(e->loc, "callback requires a verified named total function");
            auto name = functionName(*f);
            return f->sig->inputs.empty() ? paren("fun (_ : unit) => " + name) : name;
        }
        const auto& source = e->args.front();
        const auto& contract = ctx.function->callbacks;
        auto verified = [&](const auto& site) {
            return site.call == e->loc && site.effect == CallbackEffect::Total;
        };
        // A formal parameter needs a checked requirement at this call. For
        // a bound reference the supplying function records concrete evidence.
        if (!contract || !contract->pure || e->origin || source->origin ||
            !naturalCallback(source->type) || source->type->args.size() != e->args.size() ||
            (!std::ranges::any_of(contract->requirements, verified) &&
             !std::ranges::any_of(contract->evidence, verified)))
            unsupported(e->loc, "callback application requires checked total evidence");
        auto target = expression(source, ctx);
        auto argument = e->args.size() == 1 ? "tt" : expression(e->args[1], ctx);
        // Keep each evaluation in its own definition, including repeated
        // applications. Dependent goals refer to this term by Core value ID.
        return local(paren(target + " " + argument), e->loc, "E_PROOF", "nat");
    }

    std::string operand(const Node& e, const Context& ctx) {
        switch (e->op) {
        case Op::Ref:
        case Op::Apply:
            return callback(e, ctx);
        case Op::Case:
            // A wildcard discards the value, but the subject still runs.
            // The ordinary conditional path preserves its original proof sites.
            if (e->text == "maybe" || e->text == "?=" ||
                (e->clauses.size() == 1 && e->clauses[0].patterns.size() == 1 &&
                 e->clauses[0].patterns[0]->op == Op::Var &&
                 e->clauses[0].patterns[0]->text == "_"))
                return conditional(e, ctx);
            break;
        case Op::Var:
            if (auto it = ctx.variables.find(e->binding); it != ctx.variables.end())
                return it->second;
            break;
        case Op::Int:
            return numeral(e->text);
        case Op::Unary: {
            const auto& arg = e->args[0];
            if (!signedInteger(arg->type) && !nat(arg->type))
                break;
            auto term = expression(arg, ctx);
            if (e->text == "+")
                return term;
            if (e->text == "-" && signedInteger(e->type))
                return paren("Z.opp " + (nat(arg->type) ? embed(term) : term));
            break;
        }
        case Op::BinaryOp: {
            auto lhs = e->args[0]->type, rhs = e->args[1]->type;
            auto a = expression(e->args[0], ctx, e->type);
            auto b = expression(e->args[1], ctx, e->type);
            if (signedInteger(e->type) && (nat(lhs) || signedInteger(lhs)) &&
                (nat(rhs) || signedInteger(rhs))) {
                if (e->text == "+")
                    return paren("Z.add " + a + " " + b);
                if (e->text == "-")
                    return paren("Z.sub " + a + " " + b);
                if (e->text == "*")
                    return paren("Z.mul " + a + " " + b);
            }
            if (!nat(lhs) || !nat(rhs) || !nat(e->type))
                break;
            if (e->text == "+")
                return paren("ebi_add " + a + " " + b);
            if (e->text == "*")
                return paren("ebi_mul " + a + " " + b);
            if (e->text == "-") {
                auto bound = checkIndex(e, paren(b + " <= " + a), "E_NAT_SUB");
                return paren("ebi_index_sub " + a + " " + b + " " + bound);
            }
            if (e->text == "div" || e->text == "rem") {
                auto bound = checkIndex(e, paren("0 < " + b), "E_DIV_ZERO");
                return paren("ebi_" + e->text + " " + a + " " + b + " " + bound);
            }
            break;
        }
        case Op::Call:
            if (e->target) {
                if (e->target == ctx.function)
                    checkRecursion(e, ctx);
                else if (!doc.definitions.contains(e->target))
                    unsupported(e->loc, "unchecked call to " + e->target->name());
                if (payloadConsumer(*e->target))
                    return payloadApplication(unit, e, doc);
                std::vector<std::string> args;
                for (size_t i = 0; i < e->args.size(); ++i) {
                    const auto& arg = e->args[i];
                    const auto& input = e->target->sig->inputs[i];
                    bool overZ = signedPredicate(input, *e->target);
                    auto term = expression(arg, ctx, input, overZ);
                    if (input->kind == K::Predicate && !primitive(arg, "refl") &&
                        !primitive(arg, "auto"))
                        term = local(term, arg->loc, "E_PROOF", type(arg->type, ctx, overZ));
                    args.push_back(term);
                }
                return application(*e->target, std::move(args), e.get());
            }
            if (e->module == "ebi")
                return proof(e, ctx);
            break;
        default:
            break;
        }
        unsupported(e->loc, "expression in a verified definition");
    }

    // In the second row the tested variable denotes S predecessor. The
    // generated subtraction and its source obligation remain intact. Rocq's
    // structural guard checks that the recursive argument reduces to the
    // predecessor, independently of the syntactic restriction here.
    static void checkRecursion(const Node& e, const Context& ctx) {
        if (!ctx.decreasing)
            unsupported(e->loc, "recursive call outside a successor branch");
        auto i = *ctx.decreasing;
        const auto& step = e->args[i];
        const auto& parameter = ctx.function->clauses[1].patterns[i];
        if (step->op != Op::BinaryOp || step->text != "-" || step->args[0]->op != Op::Var ||
            step->args[0]->binding != parameter->binding || step->args[1]->op != Op::Int ||
            step->args[1]->text != "1")
            unsupported(e->loc, "recursive call requires the immediate predecessor");
    }

    // Ordered, exhaustive rows f(..., 0, ...) and f(..., N, ...). Other
    // coordinates must be irrefutable and cannot constrain the split.
    static std::optional<size_t> naturalSplit(const Function& f, bool recursive) {
        for (const auto& row : f.clauses)
            if (!row.guards.empty())
                unsupported(row.loc, "guarded clause in " + f.name());
        if (f.clauses.size() == 1 && !recursive && f.measure < 0)
            return {};
        if (f.mode != Mode::Total || f.clauses.size() != 2 || !simpleInt(f.sig->output))
            unsupported(f.loc, "pattern matching or recursion in " + f.name());
        std::optional<size_t> split;
        for (size_t i = 0; i < f.sig->inputs.size(); ++i) {
            auto input = domain(f.sig->inputs[i]);
            bool namedNat = singleton(input) && input->args[0]->kind == K::Value;
            if (!simpleInt(input) && !namedNat)
                unsupported(f.loc, "dependent parameters in natural pattern matching");
            const auto& pattern = f.clauses[0].patterns[i];
            if (pattern->op == Op::Var)
                continue;
            if (split || pattern->op != Op::Int || pattern->text != "0" ||
                !(equal(input, natural()) || namedNat))
                unsupported(pattern->loc, "expected one natural zero pattern");
            split = i;
        }
        if (!split || (f.measure >= 0 && size_t(f.measure) != *split))
            unsupported(f.loc, "missing structural argument in " + f.name());
        return split;
    }

    std::string sequence(const Nodes& nodes, Context& localScope, const Ty& result) {
        for (size_t i = 0; i + 1 < nodes.size(); ++i) {
            const auto& node = nodes[i];
            if (node->op == Op::Match) {
                auto term = local(expression(node->args[1], localScope), node->loc, "E_PROOF");
                localScope.variable(node->args[0], term);
            } else
                local(expression(node, localScope), node->loc, "E_PROOF");
        }
        return expression(nodes.back(), localScope, result);
    }

    void body(const Clause& row, Context localScope, bool branch) {
        const auto& result = localScope.function->sig->output;
        checkedIndices.clear();
        operands.clear();
        conditionalResult = false;
        const auto& last = row.body.back();
        auto value = sequence(row.body, localScope, result);
        std::string error = primitive(last, "refl") ? "E_REFL" : "E_PROOF";
        if (bounded(result)) {
            auto constraint = membership(result, "r", localScope);
            auto evidence = conditionalResult
                                ? "ltac:(first [ebi_auto | repeat match goal with x := _ |- _ => "
                                  "subst x end; cbv zeta; "
                                  "repeat match goal with |- context[Nat.eq_dec ?x ?y] => "
                                  "destruct (Nat.eq_dec x y) end; ebi_auto])"
                                : "ltac:(ebi_auto)";
            value = "exist (fun r : nat => " + constraint + ") " + value + " " + evidence;
            error = "E_INDEX_EVIDENCE";
        }
        doc.add("  " + value + (branch ? "" : "."), last->loc, error);
    }

    void definition(const Function& f) {
        bool recursive = std::ranges::find(f.calls, &f) != f.calls.end();
        auto split = naturalSplit(f, recursive);
        const auto& sig = *f.sig;
        Context ctx{f.loc, &f};
        std::vector<std::string> params, args;
        std::set<std::string> seen;
        for (size_t i = 0; i < sig.inputs.size(); ++i) {
            auto& input = sig.inputs[i];
            std::string name = "p_" + std::to_string(i + 1);
            if ((input->kind == K::Val || singleton(input)) && input->args[0]->kind == K::Value &&
                seen.insert(input->args[0]->name).second)
                name = binder(input->args[0]->name);
            params.push_back(name);
        }
        auto checks = constraints(f, params, ctx);
        if (split && !checks.empty())
            unsupported(f.loc, "constrained natural pattern matching in " + f.name());
        for (size_t i = 0; i < params.size(); ++i)
            args.push_back(paren(params[i] + " : " + type(sig.inputs[i], ctx)));
        orderBinders(f, args);
        for (auto& check : checks)
            args.push_back(paren("h_" + std::to_string(args.size() + 1) + " : " + check.formula));

        std::string result = type(sig.output, ctx);
        if (bounded(sig.output))
            result = "{r : nat | " + membership(sig.output, "r", ctx) + "}";
        auto name = functionName(f);
        begin(name, args, result, f.loc, "E_PROOF", recursive ? params[*split] : "");
        for (auto [id, o] : linked[&f]) {
            if (id)
                continue;
            if (o->kind != GoalKind::Proposition || f.mode != Mode::Proof ||
                o->loc != sig.output->loc || result != relation(o->goal, ctx))
                unsupported(o->loc, "unmatched declaration obligation in " + f.name());
            doc.goals.emplace(o->id, name);
        }

        if (split)
            doc.add("  match " + params[*split] + " with", f.loc, "E_COVERAGE");
        for (size_t j = 0; j < f.clauses.size(); ++j) {
            const auto& row = f.clauses[j];
            auto scope = ctx;
            if (split) {
                doc.add(j ? "  | S pred_n =>" : "  | O =>", row.loc, "E_COVERAGE");
                if (j && recursive)
                    scope.decreasing = split;
                for (auto& [_, term] : scope.symbols)
                    if (term == params[*split])
                        term = j ? "(S pred_n)" : "O";
            }
            for (size_t i = 0; i < params.size(); ++i) {
                if (split == i && !j)
                    continue;
                scope.variable(row.patterns[i], split == i ? "(S pred_n)" : params[i]);
            }
            body(row, std::move(scope), split.has_value());
        }
        if (split)
            doc.add("  end.", f.loc, "E_COVERAGE");
        doc.definitions.emplace(&f, name);
    }

public:
    Emitter(const VerificationUnit& input, Document& output) : unit(input), doc(output) {}
    void generate(const Options& opts) {
        emitFamilies(unit, doc);
        std::map<std::string, std::vector<const Obligation*>> premises;
        for (const auto& o : unit.obligations) {
            if (o.definition)
                linked[o.definition].emplace(o.use.valueId, &o);
            if (o.kind == GoalKind::NatSub)
                premises[o.context].push_back(&o);
        }
        for (auto f : unit.order) {
            if (auto it = premises.find(f->name()); it != premises.end())
                for (auto o : it->second)
                    goal(*o);
            if (!f->pure())
                continue;
            if (tupleComparison(*f)) {
                operands.clear();
                checkedIndices.clear();
                conditionalResult = false;
                emitTupleComparison(unit, *f, doc, [&](const Node& operand) {
                    return expression(operand, Context{f->loc, f});
                });
            } else if (auto emit = familyDefinition(*f)    ? emitFamilyDefinition
                                   : payloadDefinition(*f) ? emitPayloadDefinition
                                   : vectorDefinition(*f)  ? emitVectorDefinition
                                                           : nullptr) {
                operands.clear();
                checkedIndices.clear();
                conditionalResult = false;
                auto scope = [f](const VectorLocals& symbols, const Loc& loc) {
                    Context ctx{loc, f};
                    ctx.symbols = symbols;
                    return ctx;
                };
                emit(unit, *f, doc,
                     {[&](const Ty& t, const VectorLocals& symbols, const Loc& loc) {
                          return index(t, scope(symbols, loc));
                      },
                      [&](const Relation& r, const VectorLocals& symbols, const Loc& loc) {
                          return relation(r, scope(symbols, loc));
                      },
                      [&](const Node& e) { return expression(e, Context{e->loc, f}); }});
            } else
                definition(*f);
        }
        for (const auto& o : unit.obligations)
            if (!doc.goals.contains(o.id)) {
                if (o.definition)
                    unsupported(o.loc, "unmatched verification site in " + o.context);
                goal(o);
            }
        if (!opts.model)
            return;
        const auto& functions = unit.program.modules.at(unit.program.entry).functions;
        auto it = functions.find({opts.entry, 0});
        if (it == functions.end() || it->second.mode != Mode::Total || !it->second.exported ||
            it->second.erased())
            throw Error("--model requires an exported -total runtime entry of arity zero");
        auto& f = it->second;
        if (tupleComparison(f)) {
            doc.booleanModel = true;
            doc.model = functionName(f);
            return;
        }
        if (f.sig->output->kind == K::Vector || f.sig->output->kind == K::Product ||
            f.sig->output->kind == K::Sigma) {
            doc.compositeModel = f.sig->output;
            doc.model = functionName(f);
            return;
        }
        doc.signedModel = signedInteger(f.sig->output);
        if (!nat(f.sig->output) && !doc.signedModel)
            unsupported(f.loc, "--model requires a natural or integer result");
        doc.model = project(f.sig->output, functionName(f));
    }
};
} // namespace

void emitPure(const VerificationUnit& unit, const Options& opts, Document& doc) {
    Emitter(unit, doc).generate(opts);
}
} // namespace ebi::rocq
