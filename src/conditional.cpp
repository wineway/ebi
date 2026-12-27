#include "ebi/checker.hpp"
#include "ebi/contracts.hpp"
#include "ebi/effects.hpp"
#include "ebi/heap.hpp"

#include <algorithm>

namespace ebi {
namespace {
// The nominal identity of a type parameter is not evidence that it cannot
// contain a constructor. Use an upper bound for inspecting the pattern only.
// Keep unconstrained projections typed, including a variable bound by a
// sibling pattern. The generated miss branch receives the original subject.
Ty patternDomain(const Ty& input, const Ty& wanted) {
    if (!openPatternType(input) || subtype(input, wanted))
        return input;
    switch (input->kind) {
    case K::Var:
    case K::Meta:
    case K::Hkt:
        return ty(K::Any);
    case K::Union: {
        Types alternatives;
        for (auto& part : input->args)
            alternatives.push_back(patternDomain(part, wanted));
        return unionOf(std::move(alternatives));
    }
    case K::Product:
    case K::Cons:
        if (input->kind == K::Cons && wanted->kind == K::List)
            return withArgs(input, {patternDomain(input->args[0], wanted->args[0]),
                                    patternDomain(input->args[1], wanted)});
        if (input->kind == wanted->kind && input->args.size() == wanted->args.size()) {
            Types fields;
            for (size_t i = 0; i < input->args.size(); ++i)
                fields.push_back(patternDomain(input->args[i], wanted->args[i]));
            return withArgs(input, std::move(fields));
        }
        return input;
    case K::List:
        if (wanted->kind == K::List)
            return list(patternDomain(input->args[0], wanted->args[0]));
        if (wanted->kind == K::Cons) {
            auto head = patternDomain(input->args[0], wanted->args[0]);
            auto tail = patternDomain(input, wanted->args[1]);
            return unionOf({ty(K::Nil), ty(K::Cons, {}, {head, tail})});
        }
        return input;
    case K::Map: {
        auto fields = input->args;
        for (auto& field : fields) {
            auto& k = field->args[0];
            if (auto test = requiredMapField(wanted, k))
                field = withArgs(field, {k, patternDomain(field->args[1], test)});
        }
        return withArgs(input, std::move(fields));
    }
    case K::Difference:
        return patternDomain(input->args.front(), wanted);
    default:
        return input;
    }
}

// shape() accounts for the literals and constructors. Two occurrences of
// a fresh variable introduce an additional equality which shape() cannot
// express. Keep the dynamic test unless both positions are singletons.
bool singleton(const Ty& t) {
    switch (t->kind) {
    case K::Integer:
    case K::Literal:
    case K::Nil:
        return true;
    case K::Product:
    case K::Cons:
        return std::ranges::all_of(t->args, singleton);
    default:
        return false;
    }
}

struct Repetitions {
    const Env& env;
    Subst seen;
    bool repeated{}, exact{true};

    bool possible(const Node& p, const Ty& t) {
        auto& args = p->args;
        switch (p->op) {
        case Op::Var: {
            if (p->text == "_")
                return true;
            if (auto it = env.bindings.find(p->text); it != env.bindings.end()) {
                if (it->second.origin || it->second.erased) {
                    exact = false;
                    return true;
                }
                seen.try_emplace(p->text, it->second.type);
            }
            auto [it, inserted] = seen.try_emplace(p->text, t);
            if (inserted)
                return true;
            auto& prior = it->second;
            repeated = true;
            if (openPatternType(prior) || openPatternType(t)) {
                exact = false;
                return true;
            }
            exact &= singleton(prior) && equal(prior, t);
            prior = meet(prior, t);
            return prior->kind != K::Bottom;
        }
        case Op::Match:
            return possible(args[0], t) && possible(args[1], t);
        case Op::Tuple:
        case Op::Cons:
            for (size_t i = 0; i < args.size(); ++i)
                if (!possible(args[i], patternField(t, i)))
                    return false;
            return true;
        case Op::Map:
            // Only a required field selected by a literal key can prove a
            // value for each arm of the map's type.
            for (auto& item : args) {
                auto& key = item->args[0];
                if (key->op != Op::Atom && key->op != Op::Int) {
                    exact = false;
                    continue;
                }
                auto k = key->op == Op::Atom ? atom(key->text) : integer(mpz_class(key->text));
                auto value = requiredMapField(t, k);
                if (!value)
                    exact = false;
                else if (!possible(item->args[1], value))
                    return false;
            }
            return true;
        case Op::Int:
        case Op::Nil:
        case Op::Atom:
            return true;
        default:
            // The type of a float, string or bit pattern need not specify
            // exactly the matched value.
            exact = false;
            return true;
        }
    }
};

// An impossible success edge has no input type on which to run normal
// inference. Check lexical scope before pruning it. Neither hypothetical
// pattern values nor the discarded calls may enter the proof or effect graph.
class DiscardedNames {
    using Names = std::map<std::string, bool>; // true for locals that may be versioned

    void pattern(const Node& p, Names& names, bool shadow = false) const {
        auto& args = p->args;
        switch (p->op) {
        case Op::Var:
            if (p->text != "_") {
                if (shadow)
                    names[p->text] = true;
                else
                    names.try_emplace(p->text, true);
            }
            return;
        case Op::Int:
        case Op::Atom:
        case Op::Float:
        case Op::Nil:
        case Op::String:
            return;
        case Op::Map:
            for (auto& x : args) {
                if (x->op != Op::Field || x->text != ":=")
                    fail(x->loc, "map patterns require ':=' fields");
                expression(x->args[0], names);
                pattern(x->args[1], names, shadow);
            }
            return;
        case Op::Segment:
            if (args.size() == 2)
                expression(args[1], names);
            pattern(args[0], names, shadow);
            return;
        case Op::Cons:
        case Op::Tuple:
        case Op::Binary:
        case Op::Match:
            for (auto& part : args)
                pattern(part, names, shadow);
            return;
        default:
            fail(p->loc, "invalid pattern");
        }
    }

    void expression(const Node& e, Names& names) const {
        auto& args = e->args;
        auto kind = e->op;
        if (kind == Op::Var && !names.contains(e->text))
            fail(e->loc, "unbound variable " + e->text);
        if (kind == Op::Call && e->moduleVariable && !e->abstractCall && !names.contains(e->module))
            fail(e->loc, "unbound variable " + e->module);
        if (kind == Op::Ref && !e->target)
            fail(e->loc, "unknown function reference " + e->text);
        if (kind == Op::Call && !e->target && !e->moduleVariable && !e->abstractCall) {
            if (e->module == "ebi_heap")
                checkHeapCall(e);
            if (builtinEffect(*e) == BuiltinEffect::Unknown ||
                (e->module == "ebi_mem" && !memorySignature(e)))
                fail(e->loc, "unknown function " + (e->module.empty() ? "" : e->module + ":") +
                                 label({e->text, static_cast<int>(args.size())}));
        }
        if (kind == Op::Match || kind == Op::Generate) {
            if (e->text == ":=") {
                auto it = names.find(args[0]->text);
                if (it == names.end() || !it->second)
                    fail(args[0]->loc, "E_VERSION_BINDING: expected a local runtime binding, got " +
                                           args[0]->text);
            }
            expression(args[1], names);
            pattern(args[0], names, kind == Op::Generate);
            return;
        }
        if (kind == Op::Comprehension) {
            auto inner = names;
            for (size_t i = 1; i < args.size(); ++i)
                expression(args[i], inner);
            expression(args[0], inner);
            return;
        }
        if (kind == Op::Try || kind == Op::Catch || kind == Op::Lambda || kind == Op::Receive ||
            (kind == Op::Case && !e->text.empty())) {
            auto inner = names;
            if (kind == Op::Lambda)
                for (auto& [_, local] : inner)
                    local = false;
            if (!args.empty())
                expression(args[0], inner);
            clauses(e->clauses, inner, kind == Op::Lambda, false);
            for (size_t i = 1; i < args.size(); ++i) {
                auto scope = names;
                expression(args[i], scope);
            }
            return;
        }
        for (auto& x : args)
            expression(x, names);
        if (!e->clauses.empty())
            clauses(e->clauses, names, false, true);
    }

    void clauses(const Clauses& rows, Names& names, bool shadow, bool publish) const {
        Names joined;
        for (auto& c : rows) {
            auto inner = names;
            for (auto& p : c.patterns)
                pattern(p, inner, shadow);
            for (auto& guard : c.guards)
                for (auto& test : guard)
                    expression(test, inner);
            for (auto& x : c.body)
                expression(x, inner);
            // A non-returning arm does not have to contribute a binding.
            // Keep possible names here and leave definite assignment to
            // ordinary checking when the continuation actually has a type.
            if (publish)
                joined.insert(inner.begin(), inner.end());
        }
        if (publish)
            names.insert(joined.begin(), joined.end());
    }

public:
    DiscardedNames(const Clause& row, const Env& env, unsigned captureLimit) {
        Names names;
        for (auto& [name, binding] : env.bindings)
            names[name] = !binding.erased && binding.id > captureLimit;
        for (auto& p : row.patterns)
            pattern(p, names);
        for (auto& x : row.body)
            expression(x, names);
    }
};
} // namespace

Ty Checker::conditionalMatch(const Node& e, Env& outer, const Ty& hint) {
    auto before = fresh;
    auto env = outer;
    auto& subject = e->args.front();
    auto input = infer(subject, env);
    auto t = input;
    if (input->kind == K::Bottom) {
        // There is no matching edge after an unconditional exception.
        DiscardedNames(e->clauses.front(), env, captureLimit);
        e->op = Op::Block;
        e->clauses.clear();
    } else {
        bool always = false;
        if (e->clauses.size() == 2) {
            // A statically failing pattern still evaluates and returns the
            // whole subject. Validate names and syntax on the discarded edge.
            auto& pat = e->clauses.front().patterns.front();
            auto space = adtSpace(input, pat);
            // A type parameter is not a disjoint runtime tag. An existing
            // polymorphic name only adds a comparison after matching shape.
            // Check before shape() can erase the parameter in an alias such
            // as A=1, whose nominal intersection with T would be bottom.
            bool open = openPatternType(space);
            if (!open)
                walk(pat, [&](const Node& p) {
                    if (open || p->op != Op::Var)
                        return;
                    auto it = env.bindings.find(p->text);
                    open = it != env.bindings.end() && openPatternType(it->second.type);
                });
            auto wanted = shape(pat, env, !open);
            bool local = !subject->origin && !dependent(space) && !resourceType(space);
            auto domain = local ? patternDomain(space, wanted) : space;
            auto overlap = meet(domain, wanted);
            Repetitions tests{env, {}};
            if (overlap->kind == K::Bottom || (local && !tests.possible(pat, overlap))) {
                DiscardedNames(e->clauses.front(), env, captureLimit);
                e->clauses.erase(e->clauses.begin());
            } else if (tests.repeated && tests.exact && subtype(space, wanted)) {
                // Keep the original non-linear pattern, including all its
                // bindings. Only the compiler-generated miss arm is impossible.
                e->clauses.pop_back();
                always = true;
            } else if (domain != space) {
                input = domain;
            }
        }
        t = clauses(e->clauses, {input}, env, hint, !always, false, false, subject->origin, e);
    }
    if (e->text == "maybe") {
        // Keep the inner scope out of the surrounding Erlang variable
        // namespace too, including names on a single successful path.
        walk(e, [&](const Node& x) {
            if (x->binding > before)
                privateBindings.insert(x->binding);
            for (auto& merge : x->merges)
                if (merge.binding > before)
                    privateBindings.insert(merge.binding);
        });
    }
    return t;
}

void Checker::nameVersions() {
    if (privateBindings.empty())
        return;
    // Leave source spelling intact until all templates have been checked.
    // Ownership checks use names too, so give private bindings
    // names outside the source alphabet, coalescing ordinary branch joins.
    std::map<unsigned, unsigned> joined;
    for (auto f : program.order)
        walk(f->clauses, [&](const Node& x) {
            for (auto& merge : x->merges)
                for (auto& [_, input] : merge.inputs)
                    joined[input] = merge.binding;
        });
    auto name = [&](const std::string& source, unsigned id) {
        if (!privateBindings.contains(id))
            return source;
        while (joined.contains(id))
            id = joined.at(id);
        return source.substr(0, 225) + "$" + std::to_string(id);
    };
    for (auto& [x, prior] : versions)
        x->versionOf = name(x->args.front()->text, prior);
    for (auto f : program.order)
        walk(f->clauses, [&](const Node& x) {
            if (x->op == Op::Var && x->binding)
                x->text = name(x->text, x->binding);
        });
}

} // namespace ebi
