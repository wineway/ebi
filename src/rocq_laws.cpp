#include "ebi/rocq_laws.hpp"
#include "ebi/rocq.hpp"
#include "rocq_tuple_all.hpp"

#include <algorithm>

namespace ebi::rocq {
std::string lawPrefix(const Alias& alias) {
    return "el_" + familyName(alias).substr(3) + "__";
}

namespace {
[[noreturn]] void unsupported(const Loc& loc, const std::string& reason) {
    fail(loc, "E_LAW_UNSUPPORTED: " + reason);
}
[[noreturn]] void invalid(const Loc& loc, const std::string& reason) {
    fail(loc, "E_LAW_INSTANCE: " + reason);
}

bool literal(const Ty& t, std::string_view value) {
    return t->kind == K::Literal && t->name == value;
}
bool alternative(const Ty& t, std::string_view tag) {
    return t->kind == K::Product && t->name.empty() && t->args.size() == 2 &&
           literal(t->args[0], tag);
}

// The head matters even when two implementations have isomorphic variants.
// Check the resolved arms as well as the constructor recorded on the alias.
enum class Carrier { Option, Result };
Carrier carrier(const Alias& alias, const Ty& t, const Ty& value) {
    if (!t || !t->origins.selected || t->origins.selected->module != alias.module ||
        t->origins.selected->name != alias.key.first || t->origins.selected->args.size() != 1 ||
        !equal(t->origins.selected->args.front(), value) || t->kind != K::Union ||
        t->args.size() != 2)
        invalid(alias.loc, "expected the selected unary constructor " + label(alias.key));
    auto ok = t->args[0], other = t->args[1];
    if (!alternative(ok, "ok"))
        std::swap(ok, other);
    if (alternative(ok, "ok") && equal(ok->args[1], value)) {
        if (literal(other, "none"))
            return Carrier::Option;
        if (alternative(other, "error") && other->args[1]->kind == K::Atom)
            return Carrier::Result;
    }
    unsupported(alias.loc, "expected none | {ok,A} or {error, atom()} | {ok,A}");
}

const Function& operation(const Module& m, const char* name, int arity, const Loc& loc) {
    const Key key{name, arity};
    auto it = m.functions.find(key);
    if (it == m.functions.end())
        invalid(loc, "missing " + label(key));
    const auto& f = it->second;
    if (f.external || f.mode != Mode::Runtime || (!f.checkedExport && !f.exported) ||
        f.instanceOf || !f.sig || f.sig->inputs.size() != static_cast<size_t>(key.second) ||
        !f.sig->constraints.empty())
        invalid(f.loc, "expected an exported generic implementation of " + label(key));
    return f;
}

const Clause& single(const Clauses& clauses, const Loc& loc) {
    if (clauses.size() != 1)
        unsupported(loc, "expected one unconditional clause");
    return clauses.front();
}

const Node& body(const Clause& c, size_t arity) {
    if (c.patterns.size() != arity || !c.guards.empty() || c.body.size() != 1)
        unsupported(c.loc, "the law model requires a single unguarded expression");
    return c.body.front();
}

using Scope = std::map<unsigned, std::string>;
void introduce(Scope& env, const Node& var, const std::string& name) {
    if (var->op != Op::Var)
        unsupported(var->loc, "expected a variable pattern");
    if (var->text != "_" && (!var->binding || !env.emplace(var->binding, name).second))
        unsupported(var->loc, "missing or repeated variable binding");
}

// Each of the compiler's derived operations is checked in the generic
// definition, before monomorphization or any change to callback order.
struct Implementation {
    const Function &pure, &bind, &map, &ap;
    std::string prefix;
    Carrier shape;

    Implementation(const Module& m, const Alias& alias, const Loc& loc)
        : pure(operation(m, "pure", 1, loc)), bind(operation(m, "bind", 2, loc)),
          map(operation(m, "map", 2, loc)), ap(operation(m, "ap", 2, loc)),
          prefix(lawPrefix(alias)), shape(carrier(alias, pure.sig->output, pure.sig->inputs[0])) {
        if (pure.sig->inputs[0]->kind != K::Var)
            invalid(pure.loc, "expected pure(A) -> M(A)");
        auto application = [&](const Ty& t, const Ty& element) {
            return carrier(alias, t, element) == shape;
        };
        auto fn = bind.sig->inputs[1];
        if (fn->kind != K::Fun || fn->args.size() != 2 || fn->args[0]->kind != K::Var ||
            !fn->args[1]->origins.selected || fn->args[1]->origins.selected->args.size() != 1)
            invalid(bind.loc, "expected a unary generic callback");
        auto a = fn->args[0], b = fn->args[1]->origins.selected->args[0];
        if (b->kind != K::Var || equal(a, b) || !application(bind.sig->inputs[0], a) ||
            !application(fn->args[1], b) || !application(bind.sig->output, b))
            invalid(bind.loc, "expected bind(M(A), fun((A) -> M(B))) -> M(B)");
        auto mapper = map.sig->inputs[0];
        if (mapper->kind != K::Fun || mapper->args.size() != 2 || mapper->args[0]->kind != K::Var ||
            mapper->args[1]->kind != K::Var || equal(mapper->args[0], mapper->args[1]) ||
            !application(map.sig->inputs[1], mapper->args[0]) ||
            !application(map.sig->output, mapper->args[1]) ||
            !application(ap.sig->inputs[0], mapper) ||
            !application(ap.sig->inputs[1], mapper->args[0]) ||
            !application(ap.sig->output, mapper->args[1]))
            invalid(loc, "unexpected derived map or ap signature");
    }

    bool option() const { return shape == Carrier::Option; }
    std::string success() const { return option() ? "Some" : "inr"; }

    std::string term(const Function& owner, const Node& e, const Scope& scope) const {
        if (e->erased || e->stack || e->gc || e->explicitAllocation || e->arenaIntrinsic)
            unsupported(e->loc, "erasure or resource placement in a law definition");
        auto arg = [&](size_t i) {
            return term(owner, e->args[i], scope);
        };
        switch (e->op) {
        case Op::Var:
            if (auto it = scope.find(e->binding); it != scope.end())
                return it->second;
            unsupported(e->loc, "unbound variable in a law definition");
        case Op::Atom:
            if (!option())
                return atomCode(e->text);
            if (e->text == "none")
                return "None";
            break;
        case Op::Tuple:
            if (e->args.size() == 2 && e->args[0]->op == Op::Atom) {
                if (e->args[0]->text == "ok")
                    return "(" + success() + " " + arg(1) + ")";
                if (!option() && e->args[0]->text == "error")
                    return "(inl " + arg(1) + ")";
            }
            break;
        case Op::Apply:
            if (e->args.size() == 2 && e->args[0]->op == Op::Var)
                return "(" + arg(0) + " " + arg(1) + ")";
            break;
        case Op::Call: {
            // Supply only the type arguments of the selected derivation.
            // Values, callee identity and lexical scope all come from Core.
            std::string types;
            if (&owner == &map && e->target == &pure)
                types = " B";
            else if (&owner == &map && e->target == &bind)
                types = " A B";
            else if (&owner == &ap && e->target == &bind)
                types = " (A -> B) B";
            else if (&owner == &ap && e->target == &map)
                types = " A B";
            else
                unsupported(e->loc, "unmodeled call in " + owner.name());
            const auto& key = e->target->key;
            if (e->args.size() != static_cast<size_t>(key.second) || e->text != key.first)
                unsupported(e->loc, "incorrect derived call target");
            auto call = "(" + prefix + key.first + types;
            for (size_t i = 0; i < e->args.size(); ++i)
                call += " " + arg(i);
            return call + ")";
        }
        case Op::Lambda:
            if (&owner == &map || &owner == &ap) {
                auto& clause = single(e->clauses, e->loc);
                auto& expression = body(clause, 1);
                auto inner = scope;
                // Local names remain stable when the enclosing package
                // receives different global binding ids on import.
                auto variable = "v" + std::to_string(scope.size() + 1);
                introduce(inner, clause.patterns[0], variable);
                return "(fun " + variable + " => " + term(owner, expression, inner) + ")";
            }
            break;
        default:
            break;
        }
        unsupported(e->loc, "operation outside the pure total fragment in " + owner.name());
    }

    std::string direct(const Function& f) const {
        const auto& clause = single(f.clauses, f.loc);
        const bool unary = &f == &pure;
        const auto& expression = body(clause, unary ? 1 : 2);
        Scope scope;
        if (!unary)
            introduce(scope, clause.patterns[0], "f");
        introduce(scope, clause.patterns.back(), "x");
        return (unary ? "fun A x => " : "fun A B f x => ") + term(f, expression, scope);
    }

    std::string branches() const {
        std::string result = "fun A B x f => match x with";
        std::set<std::string> tags;
        for (const auto& clause : bind.clauses) {
            const auto& expression = body(clause, 2);
            const auto& pattern = clause.patterns[0];
            Scope scope;
            introduce(scope, clause.patterns[1], "f");
            std::string tag;
            if (option() && pattern->op == Op::Atom && pattern->text == "none") {
                tag = "None";
            } else if (pattern->op == Op::Tuple && pattern->args.size() == 2 &&
                       pattern->args[0]->op == Op::Atom) {
                auto& label = pattern->args[0]->text;
                if (label == "ok")
                    tag = success() + " y";
                else if (!option() && label == "error")
                    tag = "inl y";
                introduce(scope, pattern->args[1], "y");
            }
            if (tag.empty() || !tags.insert(tag).second)
                unsupported(pattern->loc, "expected disjoint constructor patterns for bind/2");
            result += "\n  | " + tag + " => " + term(bind, expression, scope);
        }
        if (tags.size() != 2)
            unsupported(bind.loc, "bind/2 must cover both constructors");
        return result + "\n  end";
    }
};

constexpr std::string_view universes[] = {"", "@{u +}", "@{u v +}", "@{u v w +}"};
constexpr std::string_view types[] = {"", "forall (A : Type@{u})",
                                      "forall (A : Type@{u}) (B : Type@{v})",
                                      "forall (A : Type@{u}) (B : Type@{v}) (C : Type@{w})"};

// Only the compiler's equation templates use '$'. The implementation terms
// are translated separately from the selected clauses above.
LawPlan equations(const Implementation& impl, const Alias& alias, const Loc& request) {
    LawPlan result{alias.module + ":" + label(alias.key), {}};
    auto instantiate = [&](std::string text) {
        for (size_t pos = 0; (pos = text.find('$', pos)) != std::string::npos;)
            text.replace(pos, 1, impl.prefix);
        return text;
    };
    auto add = [&](const Loc& loc, const std::string& name, unsigned arity, std::string type,
                   std::string term, std::string property = {}) {
        if (name != "type")
            type = std::string(types[arity]) + type;
        result.declarations.push_back({impl.prefix + name, std::string(universes[arity]),
                                       instantiate(std::move(type)), std::move(term), loc,
                                       std::move(property)});
    };
    add(alias.loc, "type", 1, "Type@{u} -> Type@{u}",
        impl.option() ? "fun A => option A" : "fun A => sum positive A");
    add(impl.pure.loc, "pure", 1, ", A -> $type A", impl.direct(impl.pure));
    add(impl.bind.loc, "bind", 2, ", $type A -> (A -> $type B) -> $type B", impl.branches());
    add(impl.map.loc, "map", 2, ", (A -> B) -> $type A -> $type B", impl.direct(impl.map));
    add(impl.ap.loc, "ap", 2, ", $type (A -> B) -> $type A -> $type B", impl.direct(impl.ap));

    auto law = [&](const std::string& group, const std::string& name, unsigned arity,
                   const std::string& equation, const std::string& steps = "intros") {
        add(request, name, arity, " " + equation, "ltac:(" + steps + "; reflexivity)",
            group + "." + name);
    };

    law("LawfulMonad", "left_identity", 2,
        "(x : A) (f : A -> $type B), $bind A B ($pure A x) f = f x");
    law("LawfulMonad", "right_identity", 1, "(x : $type A), $bind A A x ($pure A) = x",
        "intros A x; destruct x");
    law("LawfulMonad", "associativity", 3,
        "(x : $type A) (f : A -> $type B) (g : B -> $type C),\n"
        "  $bind B C ($bind A B x f) g = $bind A C x (fun y => $bind B C (f y) g)",
        "intros A B C x f g; destruct x");
    law("LawfulMonad", "derived_map", 2,
        "(f : A -> B) (x : $type A),\n"
        "  $map A B f x = $bind A B x (fun a => $pure B (f a))");
    law("LawfulMonad", "derived_ap", 2,
        "(f : $type (A -> B)) (x : $type A),\n"
        "  $ap A B f x = $bind (A -> B) B f (fun g => $map A B g x)");

    law("LawfulFunctor", "map_identity", 1, "(x : $type A), $map A A (fun a => a) x = x",
        "intros A x; destruct x");
    law("LawfulFunctor", "map_composition", 3,
        "(f : A -> B) (g : B -> C) (x : $type A),\n"
        "  $map A C (fun a => g (f a)) x = $map B C g ($map A B f x)",
        "intros A B C f g x; destruct x");

    law("LawfulApplicative", "ap_identity", 1,
        "(x : $type A), $ap A A ($pure (A -> A) (fun a => a)) x = x", "intros A x; destruct x");
    law("LawfulApplicative", "ap_composition", 3,
        "(f : $type (B -> C)) (g : $type (A -> B)) (x : $type A),\n"
        "  $ap A C ($ap (A -> B) (A -> C)\n"
        "    ($ap (B -> C) ((A -> B) -> A -> C)\n"
        "      ($pure ((B -> C) -> (A -> B) -> A -> C) (fun h k a => h (k a))) f) g) x\n"
        "  = $ap B C f ($ap A B g x)",
        "intros A B C f g x; destruct f, g, x");
    law("LawfulApplicative", "homomorphism", 2,
        "(f : A -> B) (x : A),\n"
        "  $ap A B ($pure (A -> B) f) ($pure A x) = $pure B (f x)");
    law("LawfulApplicative", "interchange", 2,
        "(f : $type (A -> B)) (x : A),\n"
        "  $ap A B f ($pure A x) = $ap (A -> B) B ($pure ((A -> B) -> B) (fun g => g x)) f",
        "intros A B f x; destruct f");
    law("LawfulApplicative", "map_consistency", 2,
        "(f : A -> B) (x : $type A), $map A B f x = $ap A B ($pure (A -> B) f) x",
        "intros A B f x; destruct x");
    return result;
}
} // namespace

std::vector<LawPlan> lawPlans(const Program& program) {
    std::vector<LawPlan> plans;
    for (const auto& [_, m] : program.modules) {
        for (const auto& [group, loc] : m.laws) {
            const auto& [name, key] = group;
            if (name == "tuple_all") {
                plans.push_back(tupleAllPlan(program, m, key, loc));
                continue;
            }
            auto has = [&](std::string_view iface, bool derived) {
                return std::ranges::any_of(m.behaviours, [&](const Behaviour& impl) {
                    return impl.constructor == key && impl.name == iface && impl.derived == derived;
                });
            };
            auto it = m.aliases.find(key);
            if (m.header || name != "monad" || key.second != 1 || it == m.aliases.end() ||
                !it->second.exported || !has("monad", false) || !has("applicative", true) ||
                !has("functor", true))
                invalid(loc, "expected a local monad implementation for exported " + label(key));
            auto iface = program.modules.find(name);
            if (iface == program.modules.end() || iface->second.header ||
                !iface->second.callbacks.contains({"pure", 1}) ||
                !iface->second.callbacks.contains({"bind", 2}))
                invalid(loc, "the monad interface must declare both pure/1 and bind/2");
            const auto& alias = it->second;
            plans.push_back(equations(Implementation(m, alias, loc), alias, loc));
        }
    }
    return plans;
}

void emitLaws(const LawPlan& plan, Document& doc) {
    for (const auto& decl : plan.declarations) {
        if (!decl.property.empty() &&
            !doc.laws.emplace(plan.instance + " " + decl.property, decl.name).second)
            fail(decl.loc, "E_PROOF_EVIDENCE: duplicate law " + decl.property);
        doc.claim(decl.name, decl.type, decl.loc, "E_LAW_PROOF", decl.universes);
        doc.add("Polymorphic Definition " + decl.name + decl.universes + " : " + decl.type +
                    " :=\n  " + decl.term + ".",
                decl.loc, "E_LAW_PROOF");
    }
}
} // namespace ebi::rocq
