#include "rocq_vectors.hpp"
#include "rocq_tuples.hpp"

#include <algorithm>

namespace ebi::rocq {
// The first field binds a fresh natural in exactly the second field's
// length. A constrained binder or a different index needs its own model.
bool vectorPair(const Ty& t) {
    if (!t || t->layout || t->kind != K::Sigma || t->args.size() != 2)
        return false;
    const auto& first = t->args[0];
    const auto& second = t->args[1];
    return first->kind == K::Nat && first->args.size() == 1 && !first->layout &&
           first->args[0]->kind == K::Value && second->kind == K::Vector &&
           second->args.size() == 2 && !second->layout && equal(first->args[0], second->args[0]);
}

namespace {
bool composite(const Ty& t) {
    return t && (t->kind == K::Vector || t->kind == K::Product || vectorPair(t));
}

bool vectorSignature(const Function& f) {
    if (!f.sig || f.external || f.mode != Mode::Total)
        return false;
    const auto& sig = *f.sig;
    if (!composite(sig.output) && !simpleInt(sig.output) && sig.output->kind != K::Var)
        return false;
    if (std::ranges::any_of(sig.inputs, [](const Ty& t) {
            return t->kind == K::Val || t->kind == K::Predicate || t->kind == K::Nat;
        }))
        return false;
    return composite(sig.output) || std::ranges::any_of(sig.inputs, composite);
}
} // namespace

bool vectorDefinition(const Function& f) {
    if (vectorSignature(f))
        return true;
    if (f.mode != Mode::Total || !f.sig || !f.sig->inputs.empty() || !simpleInt(f.sig->output))
        return false;
    bool callsVector = false;
    walk(f.clauses, [&](const Node& e) {
        if (e->op == Op::Call && e->target && vectorSignature(*e->target))
            callsVector = true;
    });
    return callsVector;
}

bool needsVectors(const VerificationUnit& unit) {
    if (std::ranges::any_of(unit.laws, &LawPlan::usesTuples))
        return true;
    return std::ranges::any_of(unit.definitions, [](const Function* f) {
        return tupleComparison(*f) || vectorDefinition(*f);
    });
}

namespace {
[[noreturn]] void unsupported(const Loc& loc, const std::string& reason) {
    fail(loc, "E_ROCQ_UNSUPPORTED: " + reason);
}
std::string paren(const std::string& s) {
    return "(" + s + ")";
}
std::string numbered(std::string_view prefix, size_t i) {
    return std::string(prefix) + std::to_string(i + 1);
}
std::string param(const std::string& name, const std::string& type) {
    return paren(name + " : " + type);
}

// In a nested pair, an element may still refer to the outer length.
std::string bindLength(VectorLocals& symbols, const std::string& key) {
    std::string name = "n";
    while (std::ranges::any_of(symbols, [&](const auto& entry) { return entry.second == name; }))
        name += '_';
    symbols[key] = name;
    return name;
}

// Only compiler-generated names enter Gallina. Keep source order, including
// the order of the first occurrence of each implicit type and extent.
struct Parameters {
    std::vector<std::string> types, sizes;
    std::vector<size_t> vectors, finite;

    explicit Parameters(const Function& f) {
        auto add = [](auto& names, const std::string& key) {
            if (std::ranges::find(names, key) == names.end())
                names.push_back(key);
        };
        auto collect = [&](auto&& self, const Ty& t) -> void {
            if (t->kind == K::Var)
                add(types, t->name);
            for (const auto& item : t->args)
                self(self, item);
        };
        const auto& inputs = f.sig->inputs;
        for (size_t i = 0; i < inputs.size(); ++i) {
            const auto& t = inputs[i];
            collect(collect, t);
            if (t->kind == K::Vector) {
                vectors.push_back(i);
                if (t->args[0]->kind == K::Value)
                    add(sizes, t->args[0]->name);
            }
            if (t->kind == K::Fin)
                finite.push_back(i);
        }
    }
};

// A vector inside a definition consists of its *actual* list, a precise
// extent expression, and the equality connecting them. Only the declaration
// and call boundaries use the dependent package. In particular a recursive
// call can pass a matched list tail directly to Rocq's structural checker.
struct Value {
    Ty type;
    std::string term, extent, witness, package;
};
struct Environment {
    VectorLocals symbols;
    std::map<unsigned, Value> values;
};

class Vectors {
    const Function& f;
    const Signature& sig;
    const Parameters parameters;
    Document& doc;
    const VectorRenderer& render;
    std::multimap<unsigned, const Obligation*> obligations;
    std::map<unsigned, std::map<std::string, std::string>> proofs;
    std::optional<size_t> decreasing;
    unsigned next{};

    void line(const std::string& text, const Loc& loc, const std::string& code = "E_PROOF") {
        doc.add("  " + text, loc, code);
    }
    std::string local(const std::string& term, const Loc& loc, const std::string& type = {},
                      const std::string& code = "E_PROOF", std::string name = {}) {
        if (name.empty())
            name = numbered("value_", next++);
        line("let " + name + (type.empty() ? "" : " : " + type) + " := " + term + " in", loc, code);
        return name;
    }
    std::string extent(const Ty& type, const VectorLocals& symbols) const {
        return render.index(type->args[0], symbols, f.loc);
    }

    // Numerical refinements computed by the checker share a carrier. Never
    // widen a declared field restriction in order to make a definition fit.
    Ty carrier(const Ty& t, const Loc& site) const {
        if (t->layout)
            unsupported(site, "value type " + show(t));
        if (t->kind == K::Union && !t->args.empty()) {
            auto first = carrier(t->args[0], site);
            for (const auto& part : t->args)
                if (!equal(first, carrier(part, site)))
                    unsupported(site, "mixed vector element types");
            return first;
        }
        if (simpleInt(t))
            return subtype(t, natural()) ? natural() : range({}, {});
        if (t->kind == K::Product && t->name.empty()) {
            Types fields;
            for (const auto& a : t->args)
                fields.push_back(carrier(a, site));
            return withArgs(t, std::move(fields));
        }
        if (t->kind == K::Vector)
            return withArgs(t, {t->args[0], carrier(t->args[1], site)});
        return t;
    }

    std::string fieldTypes(const Ty& tuple, const VectorLocals& env) const {
        std::vector<std::string> fields;
        // A suffix of first-order fields can otherwise force list Set before
        // elaboration sees a polymorphic element or a dependent package.
        bool mixed = contains(tuple, K::Vector) || contains(tuple, K::Var);
        for (const auto& field : tuple->args) {
            auto t = type(field, env);
            fields.push_back(mixed ? paren(t + " : Type") : t);
        }
        return "[" + join(fields, "; ") + "]";
    }
    std::string type(const Ty& t, const VectorLocals& env) const {
        if (!t->layout) {
            if (equal(t, natural()))
                return "nat";
            if (equal(t, range({}, {})))
                return "Z";
            if (t->kind == K::Var) {
                auto found = std::ranges::find(parameters.types, t->name);
                if (found != parameters.types.end())
                    return numbered("T_", found - parameters.types.begin());
            }
            if (t->kind == K::Product && t->name.empty())
                return "(ETuple " + fieldTypes(t, env) + ")";
            if (t->kind == K::Vector)
                return "{xs : list " + type(t->args[1], env) +
                       " | List.length xs = " + extent(t, env) + "}";
            if (vectorPair(t)) {
                auto inner = env;
                auto name = bindLength(inner, t->args[0]->args[0]->name);
                return "{" + name + " : nat & " + type(t->args[1], inner) + "}";
            }
        }
        unsupported(f.loc, "value type " + show(t));
    }

    Value unpack(const Ty& t, const std::string& term, const VectorLocals& env) const {
        if (t->kind != K::Vector)
            return {t, term};
        return {t, paren("proj1_sig " + term), extent(t, env), paren("proj2_sig " + term), term};
    }
    void record(const Obligation& o) {
        if (!doc.goals.emplace(o.id, functionName(f)).second)
            unsupported(o.loc, "reused verification site in " + f.name());
    }

    // The generated premises are goals in the local match context. They
    // can only be established from actual scrutinees, guards and parameters.
    void evidence(const Obligation& o, const Environment& env, bool empty = false) {
        for (auto dep : o.dependencies)
            if (!doc.goals.contains(dep))
                unsupported(o.loc, "unchecked prerequisite for " + o.describe());
        auto code = empty ? "E_COVERAGE" : "E_INDEX_EVIDENCE";
        for (const auto& assumption : o.assumptions)
            local("ltac:(ebi_auto)", o.loc, render.relation(assumption, env.symbols, o.loc), code);
        auto goal = empty ? "False" : render.relation(o.goal, env.symbols, o.loc);
        auto name = local("ltac:(ebi_auto)", o.loc, goal, code, "evidence_" + std::to_string(o.id));
        proofs[o.use.valueId].emplace(goal, name);
        record(o);
    }
    void evidence(const Node& e, const Environment& env) {
        auto [begin, end] = obligations.equal_range(e->valueId);
        for (auto it = begin; it != end; ++it) {
            const auto& o = *it->second;
            if (!o.use.valueId || o.use != evidenceSite(e) || o.loc != e->loc)
                continue;
            if (o.kind != GoalKind::Index)
                unsupported(e->loc, "unexpected " + o.describe());
            evidence(o, env);
        }
    }

    std::string bound(const Node& e, const std::string& proposition,
                      const std::string& code = "E_INDEX_EVIDENCE") {
        auto& known = proofs[e->valueId];
        if (auto it = known.find(proposition); it != known.end())
            return it->second;
        return local("ltac:(ebi_auto)", e->loc, proposition, code);
    }

    std::string align(const Value& x, const std::string& size, const Node& site) {
        if (x.extent.empty())
            unsupported(site->loc, "expected a vector");
        if (size == x.extent)
            return x.witness;
        const auto& known = proofs[site->valueId];
        std::string eq;
        auto formula = paren(size + " = " + x.extent);
        if (auto it = known.find(formula); it != known.end())
            eq = paren("eq_sym " + it->second);
        else
            eq = bound(site, paren(x.extent + " = " + size));
        return paren("eq_trans " + x.witness + " " + eq);
    }
    std::string pack(const Value& value, const Ty& required, const VectorLocals& env,
                     const Node& site) {
        if (required->kind == K::Vector) {
            auto size = extent(required, env);
            auto listType = "list " + type(required->args[1], env);
            auto predicate = paren("fun xs : " + listType + " => List.length xs = " + size);
            return paren("exist " + predicate + " " + value.term + " " + align(value, size, site));
        }
        if (equal(required, range({}, {})) && equal(value.type, natural()))
            return paren("Z.of_nat " + value.term);
        return value.term;
    }

    // Recover only carriers from inferred operand types. Extents below come
    // from evaluated operands and the callee's original signature instead.
    void infer(const Ty& formal, const Ty& actual, Subst& types, const Loc& loc) const {
        if (!actual || actual->kind == K::Bottom)
            return;
        if (formal->kind == K::Var) {
            auto t = carrier(actual, loc);
            auto [it, added] = types.emplace(formal->name, t);
            if (!added && !equal(it->second, t)) {
                if (simpleInt(t) && simpleInt(it->second))
                    it->second = range({}, {});
                else
                    unsupported(loc, "incompatible vector element representations");
            }
        } else if (vectorPair(formal) && vectorPair(actual))
            infer(formal->args[1], actual->args[1], types, loc);
        else if (formal->kind == K::Vector && lengthOf(actual))
            infer(formal->args[1], itemType(actual), types, loc);
        else if (formal->kind == K::Product && actual->kind == K::Product &&
                 formal->args.size() == actual->args.size())
            for (size_t i = 0; i < formal->args.size(); ++i)
                infer(formal->args[i], actual->args[i], types, loc);
    }

    Value apply(const Node& e, const Environment& scope, const Ty& expected) {
        const auto& target = *e->target;
        bool recursive = &target == &f;
        if (target.external || target.mode != Mode::Total ||
            (!recursive && !doc.definitions.contains(&target)))
            unsupported(e->loc, "unchecked call to " + target.name());
        if (recursive && !decreasing)
            unsupported(e->loc, "recursive call outside a decreasing vector branch");
        const auto& formal = *target.sig;
        if (!vectorDefinition(target) && !std::ranges::all_of(formal.inputs, [](const Ty& t) {
                return equal(t, natural()) || equal(t, range({}, {}));
            }))
            unsupported(e->loc, "constrained scalar call in a vector definition");
        Parameters callee(target);
        Subst types;
        for (size_t i = 0; i < e->args.size(); ++i)
            infer(formal.inputs[i], e->args[i]->type, types, e->args[i]->loc);
        if (expected && types.size() < callee.types.size())
            infer(formal.output, expected, types, e->loc);
        std::vector<std::string> args;
        for (const auto& key : callee.types) {
            if (!types.contains(key))
                unsupported(e->loc, "undetermined vector element type");
            if (recursive && !equal(types.at(key), ty(K::Var, key)))
                unsupported(e->loc, "polymorphic recursion in a vector definition");
            if (!recursive)
                args.push_back(type(types.at(key), scope.symbols));
        }
        VectorLocals indices;
        std::vector<Value> inputs;
        Types required;
        for (size_t i = 0; i < e->args.size(); ++i) {
            auto t = substitute(formal.inputs[i], types);
            required.push_back(t);
            auto arg = expression(e->args[i], scope, t);
            if (t->kind == K::Vector && t->args[0]->kind == K::Value)
                indices.emplace(t->args[0]->name, arg.extent);
            inputs.push_back(std::move(arg));
        }
        for (const auto& key : callee.sizes)
            args.push_back(indices.at(key));
        for (size_t i = 0; i < inputs.size(); ++i) {
            const auto& t = required[i];
            args.push_back(recursive && t->kind == K::Vector
                               ? inputs[i].term
                               : pack(inputs[i], t, indices, e->args[i]));
        }
        if (recursive)
            for (auto i : callee.vectors)
                args.push_back(align(inputs[i], extent(required[i], indices), e->args[i]));
        for (auto i : callee.finite)
            args.push_back(
                bound(e->args[i], paren(inputs[i].term + " < " + extent(required[i], indices))));
        auto name = recursive ? "recur" : functionName(target);
        auto result = local(args.empty() ? name : paren(name + " " + join(args, " ")), e->loc);
        if (formal.output->kind == K::Nat || formal.output->kind == K::Index ||
            formal.output->kind == K::Fin || finUnion(formal.output))
            return {natural(), paren("proj1_sig " + result)};
        return unpack(substitute(formal.output, types), result, indices);
    }

    Value field(const Value& tuple, size_t i, const Environment& scope, const Loc& loc) const {
        if (vectorPair(tuple.type) && i < 2) {
            auto first = paren("projT1 " + tuple.term);
            if (!i)
                return {natural(), first};
            auto env = scope.symbols;
            env[tuple.type->args[0]->args[0]->name] = first;
            return unpack(tuple.type->args[1], paren("projT2 " + tuple.term), env);
        }
        if (tuple.type->kind != K::Product || i >= tuple.type->args.size())
            unsupported(loc, "projection outside tuple arity");
        auto projection = paren("projT2 " + tuple.term);
        for (size_t j = 0; j < i; ++j)
            projection = paren("snd " + projection);
        return unpack(tuple.type->args[i], paren("fst " + projection), scope.symbols);
    }

    void bind(const Node& pattern, const Value& value, Environment& env) const {
        if (pattern->op == Op::Tuple &&
            (value.type->kind == K::Product || vectorPair(value.type)) &&
            pattern->args.size() == value.type->args.size()) {
            for (size_t i = 0; i < pattern->args.size(); ++i)
                bind(pattern->args[i], field(value, i, env, pattern->loc), env);
            return;
        }
        if (pattern->op != Op::Var)
            unsupported(pattern->loc, "refutable vector field pattern");
        if (pattern->text == "_")
            return;
        if (!pattern->binding || !env.values.emplace(pattern->binding, value).second)
            unsupported(pattern->loc, "repeated variable in verified pattern");
        auto key = "v" + std::to_string(pattern->binding);
        if (vectorPair(value.type))
            env.symbols.emplace("sigma_" + key, paren("projT1 " + value.term));
        auto term = value.term;
        if (value.type->kind == K::Vector) {
            // Source length indices use the same package as the evaluation.
            // Matched tails already have their local list equality.
            term = value.package;
            if (term.empty()) {
                auto element = type(value.type->args[1], env.symbols);
                auto predicate =
                    paren("fun xs : list " + element + " => List.length xs = " + value.extent);
                term = paren("exist " + predicate + " " + value.term + " " + value.witness);
            }
        }
        env.symbols.emplace(std::move(key), std::move(term));
    }

    Value operand(const Node& e, const Environment& scope, const Ty& expected) {
        switch (e->op) {
        case Op::Var:
            if (auto found = scope.values.find(e->binding); found != scope.values.end())
                return found->second;
            break;
        case Op::Int:
            if (mpz_class n(e->text, 10); n >= 0)
                return {natural(), n.get_str()};
            else
                return {range({}, {}), paren(n.get_str()) + "%Z"};
        case Op::Unary: {
            auto x = expression(e->args[0], scope);
            if (!simpleInt(x.type) || !simpleInt(e->type))
                break;
            if (e->text == "+")
                return x;
            if (e->text == "-" && !subtype(e->type, natural())) {
                auto z = range({}, {});
                return {z, paren("Z.opp " + pack(x, z, scope.symbols, e->args[0]))};
            }
            break;
        }
        case Op::Tuple: {
            if (e->args.size() == 2 && (vectorPair(expected) || vectorPair(e->type))) {
                auto pair = vectorPair(expected) ? expected : e->type;
                const auto& key = pair->args[0]->args[0]->name;
                const auto& tail = pair->args[1];
                auto count = expression(e->args[0], scope, natural());
                // Instantiate the entire second field, including nested
                // elements. A same-named index in source operands still
                // refers to the surrounding function's parameter.
                auto scoped = scope;
                auto witness = ebi::value("#pair" + std::to_string(e->valueId));
                scoped.symbols.emplace(witness->name, count.term);
                auto field = substitute(tail, {{key, witness}});
                auto xs = expression(e->args[1], scoped, field);
                auto inner = scope.symbols;
                auto name = bindLength(inner, key);
                auto family = paren("fun " + name + " : nat => " + type(tail, inner));
                auto value = pack(xs, field, scoped.symbols, e->args[1]);
                return {pair, local("existT " + family + " " + count.term + " " + value, e->loc)};
            }
            Ty result =
                expected && expected->kind == K::Product ? expected : carrier(e->type, e->loc);
            if (result->kind != K::Product || result->args.size() != e->args.size() ||
                e->type->layout || !e->text.empty())
                break;
            std::vector<std::string> items;
            for (size_t i = 0; i < e->args.size(); ++i) {
                const auto& arg = e->args[i];
                auto x = expression(arg, scope, result->args[i]);
                items.push_back(pack(x, result->args[i], scope.symbols, arg));
            }
            std::string fields = "tt";
            for (auto it = items.rbegin(); it != items.rend(); ++it)
                fields = paren(*it + ", " + fields);
            auto term = "tuple " + fieldTypes(result, scope.symbols) + " " + fields;
            return {result, local(term, e->loc)};
        }
        case Op::Nil:
        case Op::Cons: {
            auto element = expected && expected->kind == K::Vector
                               ? expected->args[1]
                               : carrier(itemType(e->type), e->loc);
            auto length = lengthOf(e->type);
            if (!length)
                break;
            auto list = ty(K::Vector, {}, {length, element});
            if (e->op == Op::Nil)
                return {list, paren("@nil " + type(element, scope.symbols)), "0", "(eq_refl 0)"};
            auto first = expression(e->args[0], scope, element);
            auto head = pack(first, element, scope.symbols, e->args[0]);
            auto rest = expression(e->args[1], scope, list);
            if (rest.extent.empty())
                break;
            auto actual = local("cons " + head + " " + rest.term, e->loc);
            auto size = rest.extent.find_first_not_of("0123456789") == std::string::npos
                            ? mpz_class(mpz_class(rest.extent) + 1).get_str()
                            : paren("ebi_add " + rest.extent + " 1");
            return {list, actual, size, paren("f_equal S " + rest.witness)};
        }
        case Op::Call:
            if (e->target)
                return apply(e, scope, expected);
            if ((e->module.empty() || e->module == "erlang") && e->text == "length" &&
                e->args.size() == 1) {
                auto xs = expression(e->args[0], scope);
                if (xs.type->kind != K::Vector)
                    break;
                return {natural(), paren("List.length " + xs.term)};
            }
            if ((e->module.empty() || e->module == "erlang") && e->text == "element" &&
                e->args.size() == 2 && e->args[0]->op == Op::Int) {
                expression(e->args[0], scope);
                auto tuple = expression(e->args[1], scope);
                mpz_class i(e->args[0]->text, 10);
                if (i < 1 || i > tuple.type->args.size())
                    break;
                return field(tuple, i.get_ui() - 1, scope, e->loc);
            }
            break;
        default:
            break;
        }
        unsupported(e->loc, "expression in a verified vector definition");
    }

    // Reuse the pure emitter for closed arithmetic and calls. A literal
    // expression can still require a proof about a matched vector's length.
    bool closedOperand(const Node& e) const {
        if (e->origin || e->stack || e->gc)
            return false;
        auto [first, last] = obligations.equal_range(e->valueId);
        for (auto it = first; it != last; ++it)
            if (!it->second->binders.empty() || !it->second->assumptions.empty())
                return false;
        switch (e->op) {
        case Op::Int:
            return true;
        case Op::Unary:
        case Op::BinaryOp:
            break;
        case Op::Call:
            if (e->target) {
                if (!e->target->pure() || vectorDefinition(*e->target))
                    return false;
            } else if (e->module != "ebi")
                return false;
            break;
        default:
            return false;
        }
        return std::ranges::all_of(e->args, [this](const Node& arg) { return closedOperand(arg); });
    }

    Value expression(const Node& e, const Environment& scope, const Ty& expected = {}) {
        if (e->origin || e->erased || e->stack || e->gc)
            unsupported(e->loc, "unmodeled vector operand");
        auto scalar = e->type->kind == K::Nat || e->type->kind == K::Index ||
                      e->type->kind == K::Fin || finUnion(e->type);
        if (e->op != Op::Int && (scalar || simpleInt(e->type)) && closedOperand(e)) {
            auto t = scalar || subtype(e->type, natural()) ? natural() : range({}, {});
            return {t, render.expression(e)};
        }
        if (e->op == Op::BinaryOp && e->args.size() == 2) {
            auto a = expression(e->args[0], scope);
            auto b = expression(e->args[1], scope);
            evidence(e, scope);
            if (simpleInt(e->type) && !subtype(e->type, natural()) && simpleInt(a.type) &&
                simpleInt(b.type)) {
                auto z = range({}, {});
                std::string op;
                if (e->text == "+")
                    op = "Z.add";
                else if (e->text == "-")
                    op = "Z.sub";
                else if (e->text == "*")
                    op = "Z.mul";
                else
                    unsupported(e->loc, "signed operator in a vector definition");
                return {z, paren(op + " " + pack(a, z, scope.symbols, e->args[0]) + " " +
                                 pack(b, z, scope.symbols, e->args[1]))};
            }
            if (!equal(a.type, natural()) || !equal(b.type, natural()) ||
                !subtype(e->type, natural()))
                unsupported(e->loc, "non-natural arithmetic in a vector definition");
            auto args = a.term + " " + b.term;
            if (e->text == "-")
                return {natural(), paren("ebi_index_sub " + args + " " +
                                         bound(e, paren(b.term + " <= " + a.term), "E_NAT_SUB"))};
            if (e->text == "+" || e->text == "*")
                return {natural(), paren((e->text == "+" ? "ebi_add " : "ebi_mul ") + args)};
            unsupported(e->loc, "operator in a vector definition");
        }
        auto result = operand(e, scope, expected);
        evidence(e, scope);
        return result;
    }

    void body(const Clause& row, Environment scope) {
        for (size_t i = 0; i + 1 < row.body.size(); ++i) {
            const auto& statement = row.body[i];
            if (statement->op == Op::Match && statement->args.size() == 2) {
                auto value = expression(statement->args[1], scope);
                evidence(statement, scope);
                bind(statement->args[0], value, scope);
            } else
                local(expression(statement, scope).term, statement->loc);
        }
        const auto& last = row.body.back();
        auto value = expression(last, scope, sig.output);
        line(pack(value, sig.output, scope.symbols, last), last->loc);
    }

    using Columns = std::vector<size_t>;
    using Rows = std::vector<const Clause*>;

    // Compile only disjoint nil/cons rows. A missing row requires an exact
    // coverage obligation for that combination of input shapes.
    size_t mask(const Columns& split, const Clause& row) const {
        size_t result = 0;
        for (size_t j = 0; j < split.size(); ++j) {
            const auto& p = row.patterns[split[j]];
            if (p->op == Op::Cons && p->args.size() == 2)
                result |= size_t(1) << j;
            else if (p->op != Op::Nil)
                unsupported(p->loc, "expected a nil or cons vector pattern");
        }
        return result;
    }

    void unreachable(const Columns& split, size_t bits, const Environment& env) {
        const Obligation* selected = nullptr;
        auto [begin, end] = obligations.equal_range(0);
        for (auto it = begin; it != end; ++it) {
            const auto& o = *it->second;
            const auto& row = o.goal.lhs;
            if (o.kind != GoalKind::Coverage || o.loc != f.loc || o.goal.op != "empty" || !row ||
                row->kind != K::Product || row->args.size() != sig.inputs.size())
                continue;
            bool same = true;
            for (size_t i = 0; i < sig.inputs.size(); ++i) {
                auto axis = std::ranges::find(split, i);
                if (axis == split.end())
                    same &= equal(sig.inputs[i], row->args[i]);
                else {
                    auto cons = bits & (size_t(1) << (axis - split.begin()));
                    same &= row->args[i]->kind == (cons ? K::Cons : K::Nil);
                }
            }
            if (!same)
                continue;
            if (selected)
                unsupported(o.loc, "ambiguous coverage evidence");
            selected = &o;
        }
        if (!selected)
            unsupported(f.loc, "missing vector coverage evidence");
        evidence(*selected, env, true);
        line("False_rect _ evidence_" + std::to_string(selected->id), selected->loc, "E_COVERAGE");
    }

    void chooseDecrease(const Columns& split) {
        if (std::ranges::find(f.calls, &f) == f.calls.end())
            return;
        auto rejected = f.loc;
        for (auto axis : split) {
            if (f.measure >= 0 && size_t(f.measure) != axis)
                continue;
            bool valid = true;
            for (const auto& row : f.clauses) {
                const auto& p = row.patterns[axis];
                for (const auto& body : row.body)
                    walk(body, [&](const Node& e) {
                        if (e->target != &f)
                            return;
                        if (e->op != Op::Call || p->op != Op::Cons || p->args.size() != 2 ||
                            p->args[1]->op != Op::Var || !p->args[1]->binding ||
                            e->args[axis]->op != Op::Var ||
                            e->args[axis]->binding != p->args[1]->binding) {
                            valid = false;
                            rejected = e->loc;
                        }
                    });
            }
            if (valid) {
                decreasing = axis;
                return;
            }
        }
        unsupported(rejected, "recursive call requires a matched vector tail");
    }

    // One group of vector patterns may dispatch on a finite index. Validate
    // the actual guard and the bound variable before emitting a successor.
    void finiteRows(const Rows& rows, const std::string& result, Environment env,
                    const std::vector<Value>& inputs, const Columns& split) {
        if (rows.size() != 2 || parameters.finite.size() != 1)
            unsupported(rows.front()->loc, "overlapping vector clauses");
        size_t i = parameters.finite.front();
        const Clause* zero = nullptr;
        const Clause* positive = nullptr;
        for (auto row : rows) {
            const auto& p = row->patterns[i];
            if (p->op == Op::Int && p->text == "0" && row->guards.empty())
                zero = row;
            if (p->op == Op::Var && p->binding && row->guards.size() == 1 &&
                row->guards[0].size() == 1) {
                const auto& guard = row->guards[0][0];
                if (guard->op == Op::BinaryOp && guard->text == ">" && guard->args.size() == 2 &&
                    guard->args[0]->op == Op::Var && guard->args[0]->binding == p->binding &&
                    guard->args[1]->op == Op::Int && guard->args[1]->text == "0")
                    positive = row;
            }
        }
        if (!zero || !positive)
            unsupported(rows.front()->loc, "expected zero and a guarded positive finite index");
        line("match " + inputs[i].term + " as k return k < " + extent(sig.inputs[i], env.symbols) +
                 " -> " + result + " with",
             f.loc, "E_COVERAGE");
        line("| O => fun index_zero =>", zero->loc, "E_COVERAGE");
        rowBody(*zero, env, inputs, split, i);
        line("| S pred_n => fun index_succ =>", positive->loc, "E_COVERAGE");
        const auto& guard = positive->guards[0][0];
        local("Nat.lt_0_succ pred_n", guard->loc, "S pred_n > 0", "E_COVERAGE");
        bind(positive->patterns[i], {natural(), "(S pred_n)"}, env);
        rowBody(*positive, env, inputs, split, i);
        line("end " + numbered("bound_", i), f.loc, "E_COVERAGE");
    }

    void rowBody(const Clause& row, Environment env, const std::vector<Value>& inputs,
                 const Columns& split, std::optional<size_t> tested = {}) {
        for (size_t i = 0; i < inputs.size(); ++i) {
            if (tested == i)
                continue;
            const auto& pat = row.patterns[i];
            const auto& v = inputs[i];
            if (std::ranges::find(split, i) == split.end())
                bind(pat, v, env);
            else if (pat->op == Op::Cons) {
                auto item = sig.inputs[i]->args[1];
                bind(pat->args[0], unpack(item, numbered("head_", i), env.symbols), env);
                auto tail = numbered("tail_", i);
                auto k = paren("ebi_index_sub " + v.extent + " 1 " + numbered("nonempty_", i));
                auto proof = local("ltac:(cbn in " + numbered("shape_", i) + "; ebi_auto)",
                                   pat->loc, "List.length " + tail + " = " + k, "E_INDEX_EVIDENCE");
                bind(pat->args[1], {pat->args[1]->type, tail, k, proof}, env);
            }
        }
        body(row, std::move(env));
    }

    void branches(const Columns& split, const std::string& result, const Environment& env,
                  const std::vector<Value>& inputs) {
        std::vector<Rows> groups(size_t(1) << split.size());
        for (const auto& row : f.clauses)
            groups[mask(split, row)].push_back(&row);
        std::vector<std::string> tests, equalities, witnesses, names;
        for (auto i : split) {
            auto item = numbered("s_", i);
            tests.push_back(inputs[i].term + " as " + item);
            equalities.push_back("List.length " + item + " = " + inputs[i].extent);
            witnesses.push_back(inputs[i].witness);
            names.push_back(numbered("shape_", i));
        }
        line("match " + join(tests, ", ") + " return " + join(equalities, " -> ") + " -> " +
                 result + " with",
             f.loc, "E_COVERAGE");
        for (size_t bits = 0; bits < groups.size(); ++bits) {
            const auto& rows = groups[bits];
            auto loc = rows.empty() ? f.loc : rows.front()->loc;
            std::vector<std::string> patterns;
            for (size_t j = 0; j < split.size(); ++j) {
                auto i = split[j];
                patterns.push_back(bits & (size_t(1) << j)
                                       ? numbered("head_", i) + " :: " + numbered("tail_", i)
                                       : "nil");
            }
            line("| " + join(patterns, ", ") + " => fun " + join(names, " ") + " =>", loc,
                 "E_COVERAGE");
            for (size_t j = 0; j < split.size(); ++j) {
                auto i = split[j];
                auto n = inputs[i].extent;
                if (bits & (size_t(1) << j))
                    local("ltac:(cbn in " + names[j] + "; ebi_auto)", loc, n + " > 0", "E_COVERAGE",
                          numbered("nonempty_", i));
                else
                    local("eq_sym " + names[j], loc, n + " = 0", "E_COVERAGE");
            }
            if (rows.empty())
                unreachable(split, bits, env);
            else if (rows.size() == 1 && rows.front()->guards.empty())
                rowBody(*rows.front(), env, inputs, split);
            else
                finiteRows(rows, result, env, inputs, split);
        }
        line("end " + join(witnesses, " "), f.loc, "E_COVERAGE");
    }

public:
    Vectors(const VerificationUnit& unit, const Function& function, Document& out,
            const VectorRenderer& renderer)
        : f(function), sig(*f.sig), parameters(f), doc(out), render(renderer) {
        for (const auto& o : unit.obligations)
            if (o.definition == &f)
                obligations.emplace(o.use.valueId, &o);
    }

    void generate() {
        if (!sig.constraints.empty() || !sig.interfaces.empty() || f.clauses.empty())
            unsupported(f.loc, "constrained vector declaration");
        Columns split;
        for (auto i : parameters.vectors)
            if (std::ranges::any_of(
                    f.clauses, [&](const Clause& row) { return row.patterns[i]->op != Op::Var; }))
                split.push_back(i);
        if (split.size() > 2)
            unsupported(f.loc, "more than two vector pattern dimensions");
        chooseDecrease(split);
        Environment env;
        std::vector<std::string> params, inner, actuals;
        std::vector<Value> inputs;
        for (size_t i = 0; i < parameters.types.size(); ++i)
            params.push_back(param(numbered("T_", i), "Type"));
        for (size_t i = 0; i < parameters.sizes.size(); ++i) {
            auto n = numbered("n_", i);
            env.symbols.emplace(parameters.sizes[i], n);
            params.push_back(param(n, "nat"));
            inner.push_back(params.back());
            actuals.push_back(n);
        }
        for (size_t i = 0; i < sig.inputs.size(); ++i) {
            const auto& t = sig.inputs[i];
            auto p = numbered("p_", i), x = numbered("x_", i);
            auto formal = t->kind == K::Fin ? natural() : t;
            auto domain = type(formal, env.symbols);
            params.push_back(param(p, domain));
            if (split.empty())
                inputs.push_back(unpack(formal, p, env.symbols));
            else if (t->kind == K::Vector) {
                inner.push_back(param(x, "list " + type(t->args[1], env.symbols)));
                actuals.push_back(paren("proj1_sig " + p));
                inputs.push_back({t, x, extent(t, env.symbols), numbered("length_", i)});
            } else {
                inner.push_back(param(x, domain));
                actuals.push_back(p);
                inputs.push_back({formal, x});
            }
        }
        if (!split.empty())
            for (auto i : parameters.vectors) {
                const auto& v = inputs[i];
                inner.push_back(param(v.witness, "List.length " + v.term + " = " + v.extent));
                actuals.push_back(paren("proj2_sig " + numbered("p_", i)));
            }
        for (auto i : parameters.finite) {
            auto n = extent(sig.inputs[i], env.symbols);
            auto h = numbered("bound_", i);
            params.push_back(param(h, numbered("p_", i) + " < " + n));
            inner.push_back(param(h, numbered("x_", i) + " < " + n));
            actuals.push_back(h);
        }
        auto name = functionName(f);
        auto result = type(sig.output, env.symbols);
        auto signature = params.empty() ? "" : "forall " + join(params, " ") + ", ";
        doc.claim(name, signature + result, f.loc, "E_PROOF");
        doc.add("Definition " + name + (params.empty() ? "" : " " + join(params, " ")) + " : " +
                    result + " :=",
                f.loc, "E_PROOF");
        if (split.empty()) {
            if (f.clauses.size() != 1 || !f.clauses.front().guards.empty())
                unsupported(f.loc, "unmodeled vector clauses");
            rowBody(f.clauses.front(), env, inputs, split);
            line(".", f.loc);
        } else {
            auto keyword = decreasing ? "let fix recur " : "let recur ";
            auto guard = decreasing ? " {struct " + inputs[*decreasing].term + "}" : "";
            line(keyword + join(inner, " ") + guard + " : " + result + " :=", f.loc);
            branches(split, result, env, inputs);
            line("in recur " + join(actuals, " ") + ".", f.loc);
        }
        doc.definitions.emplace(&f, name);
    }
};
} // namespace

std::string vectorApplication(const Function& f, const std::vector<std::string>& operands) {
    Parameters parameters(f);
    std::vector<std::string> args{functionName(f)};
    // The checked operands already carry their types and vector lengths.
    // Let Rocq infer those binders from the packages without rewriting a
    // source application to its declared result or its length.
    args.insert(args.end(), parameters.types.size() + parameters.sizes.size(), "_");
    args.insert(args.end(), operands.begin(), operands.end());
    args.insert(args.end(), parameters.finite.size(), "ltac:(ebi_auto)");
    return paren(join(args, " "));
}

void emitVectorDefinition(const VerificationUnit& unit, const Function& f, Document& doc,
                          const VectorRenderer& renderer) {
    Vectors(unit, f, doc, renderer).generate();
}
} // namespace ebi::rocq
