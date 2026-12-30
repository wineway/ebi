#include "ebi/records.hpp"
#include "ebi/numbers.hpp"

#include <algorithm>

namespace ebi {
namespace {
class Expansion {
    Module& module;
    const RecordUses& uses;
    std::set<std::string> names;
    unsigned serial{};
    std::set<const Expr*> defaults;

    static auto fieldAccess(const RecordDecl& decl, size_t i) {
        return std::make_shared<RecordFieldAccess>(decl.name, decl.fields[i].name,
                                                   static_cast<unsigned>(i + 1),
                                                   static_cast<unsigned>(decl.fields.size() + 1));
    }
    // A projection always uses the intrinsic, even if the module defines a
    // local element/2. Field positions include the tag in slot one.
    Node select(const Node& source, const RecordDecl& decl, size_t i, const Loc& loc) {
        auto result =
            node(Op::Call, loc, "element", {node(Op::Int, loc, std::to_string(i + 2)), source});
        result->module = "erlang";
        result->recordField = fieldAccess(decl, i);
        return result;
    }
    Node bindOnce(const Node& value, Nodes& before) {
        std::string id;
        do
            id = "_EbiRecord" + std::to_string(++serial);
        while (!names.insert(id).second);
        before.push_back(node(Op::Match, value->loc, "=", {node(Op::Var, value->loc, id), value}));
        return node(Op::Var, value->loc, id);
    }
    Node record(const Node& raw, const RecordSyntax& syntax, bool pattern, bool version) {
        if (syntax.arrow && !syntax.versionBinding)
            fail(*syntax.arrow,
                 "E_MAYBE_FIELD: a field binding requires a maybe version statement");
        auto decl = module.records.find(syntax.name);
        if (decl == module.records.end())
            fail(raw->loc, "E_RECORD: unknown record #" + syntax.name);
        auto& fields = decl->second.fields;
        auto index = [&](const Token& id) {
            auto it = std::ranges::find(fields, id.text, &RecordField::name);
            if (it == fields.end())
                fail(id.loc, "E_RECORD_FIELD: unknown field #" + syntax.name + "." + id.text);
            return static_cast<size_t>(it - fields.begin());
        };
        auto recordType = ty(K::Record, syntax.name, {}, {}, raw->loc);
        Node base;
        if (syntax.hasBase) {
            if (pattern)
                fail(raw->loc, "E_RECORD: a projection or update is not a pattern");
            base = rewrite(raw->args[0], false);
            if (base->sourceConstraint && base->sourceConstraint->name != syntax.name)
                fail(raw->loc, "E_RECORD: expected #" + syntax.name + "{}, got " +
                                   show(base->sourceConstraint));
            if (syntax.projection && !base->sourceConstraint) {
                // Reading a field needs the tag and field domains, not the
                // outer storage layout. Keep nested field requirements.
                Types shape{atom(syntax.name)};
                for (auto& field : fields)
                    shape.push_back(field.type);
                base->sourceConstraint = ty(K::Product, {}, std::move(shape), {}, raw->loc);
            } else
                base->sourceConstraint = recordType;
        }
        if (syntax.projection) {
            size_t i = index(*syntax.projection);
            if (!base)
                return node(Op::Int, raw->loc, std::to_string(i + 2));
            return select(base, decl->second, i, raw->loc);
        }
        std::vector<size_t> positions;
        for (auto& field : syntax.fields)
            positions.push_back(index(field));
        Nodes before, values(fields.size());
        if (base)
            base = bindOnce(base, before);
        bool reorder = !std::ranges::is_sorted(positions);
        // A returned owner needs its own binding before tuple construction.
        // Keep the base and call in source order regardless of field order.
        bool step =
            version && base && positions.size() == 1 &&
            (syntax.arrow || raw->args[1]->op == Op::Call || uses.contains(raw->args[1].get()));
        // Save the inherited projections while the base is still intact.
        // This is safe only for the compiler's static, effect-free reads.
        // Their holders are checked again when constructing the new tuple.
        if (step) {
            for (size_t i = 0; i < fields.size(); ++i) {
                if (i == positions.front())
                    continue;
                auto field = select(std::make_shared<Expr>(*base), decl->second, i, raw->loc);
                values[i] = bindOnce(field, before);
            }
        }
        for (size_t i = 0; i < positions.size(); ++i) {
            auto value = rewrite(raw->args[i + syntax.hasBase], pattern, step);
            if (!pattern && (reorder || step)) {
                // Keep the same field context that the tuple checker would
                // have passed to literals and anonymous functions.
                if (!syntax.arrow && !value->sourceConstraint)
                    value->sourceConstraint = fields[positions[i]].type;
                value = bindOnce(value, before);
                if (syntax.arrow)
                    value->sourceConstraint = fields[positions[i]].type;
            }
            values[positions[i]] = value;
        }
        auto tuple = node(Op::Tuple, raw->loc, {}, {node(Op::Atom, raw->loc, syntax.name)});
        tuple->stack = raw->stack;
        if (!pattern) {
            // A context attached to a reordered field can also be a record
            // type. Only the record constructor itself supplies its identity.
            tuple->text = "#" + syntax.name;
            tuple->sourceConstraint = recordType;
        }
        for (size_t i = 0; i < fields.size(); ++i) {
            auto& value = values[i];
            auto& field = fields[i];
            if (!value) {
                if (pattern)
                    value = node(Op::Var, raw->loc, "_");
                else if (base)
                    value = select(std::make_shared<Expr>(*base), decl->second, i, raw->loc);
                else if (auto& init = field.defaultValue) {
                    if (!defaults.insert(init.get()).second)
                        fail(field.loc, "E_RECORD_DEFAULT: cyclic default for " + field.name);
                    value = rewrite(init, false);
                    defaults.erase(init.get());
                } else
                    value = node(Op::Atom, raw->loc, "undefined");
            }
            tuple->args.push_back(value);
        }
        if (before.empty())
            return tuple;
        before.push_back(tuple);
        auto result = node(Op::Block, raw->loc, {}, std::move(before));
        if (step)
            result->recordField = fieldAccess(decl->second, positions.front());
        return result;
    }
    Node rewrite(const Node& x, bool pattern, bool version = false) {
        if (pattern && x->stack)
            fail(*x->stack, "E_STACK_SITE: stack requires an allocation expression");
        if (pattern && x->gc)
            fail(*x->gc, "E_GC_SITE: gc:hint/1 is not permitted in a pattern");
        if (auto it = uses.find(x.get()); it != uses.end()) {
            auto result = record(x, it->second, pattern, version);
            // The final construction can move into a maybe callback while
            // the block's saved operands stay in the caller.
            auto& value = result->op == Op::Block ? result->args.back() : result;
            value->unpredictable = x->unpredictable;
            return result;
        }
        auto result = std::make_shared<Expr>(*x);
        for (size_t i = 0; i < x->args.size(); ++i) {
            bool binds = i == 0 && (x->op == Op::Match || x->op == Op::Generate);
            bool versionRhs = x->op == Op::Match && x->text == ":=" && i == 1;
            result->args[i] = rewrite(x->args[i], pattern || binds, versionRhs);
        }
        rewrite(result->clauses);
        return result;
    }
    void rewrite(Clauses& clauses) {
        for (auto& c : clauses) {
            for (auto& pat : c.patterns)
                pat = rewrite(pat, true);
            for (auto& guard : c.guards)
                for (auto& test : guard)
                    test = rewrite(test, false);
            for (auto& expr : c.body)
                expr = rewrite(expr, false);
        }
    }

public:
    Expansion(Module& m, const RecordUses& syntax) : module(m), uses(syntax) {}
    void run(const std::vector<Token>& tokens) {
        for (auto& token : tokens)
            if (token.kind == TokenKind::Var)
                names.insert(token.text);
        for (auto& [key, f] : module.functions)
            rewrite(f.clauses);
    }
};
} // namespace
void expandRecords(Module& module, const RecordUses& uses, const std::vector<Token>& tokens) {
    Expansion(module, uses).run(tokens);
}

void checkRecordDefaults(const RecordDecl& decl, const Ty& record) {
    for (size_t i = 0; i < decl.fields.size(); ++i) {
        auto& field = decl.fields[i];
        auto& init = field.defaultValue;
        if (!init || init->layoutQuery)
            continue;
        auto& target = record->args.at(i + 1);
        const bool resolved = !dependent(target) && !contains(target, K::Var);
        if (!resolved && !init->unpredictable)
            continue;
        // Literal defaults can be checked even if the record is never
        // constructed. Other expressions are resolved in the expanded body.
        Ty actual;
        switch (init->op) {
        case Op::Atom:
            actual = atom(init->text);
            break;
        case Op::Int:
            actual = integer(mpz_class(init->text));
            break;
        case Op::Nil:
            actual = ty(K::Nil);
            break;
        case Op::Float: {
            auto text = init->text;
            actual = floatLiteral(text, init->loc, target);
            break;
        }
        default:
            continue;
        }
        if (init->unpredictable && !subtype(actual, boolean()))
            fail(init->loc, "E_RECORD_DEFAULT: ebi:unpredictable/1 requires a Boolean, got " +
                                show(actual));
        if (resolved && !subtype(actual, target))
            fail(init->loc, "E_RECORD_DEFAULT: #" + decl.name + "." + field.name + " expects " +
                                show(target) + ", got " + show(actual));
    }
}
} // namespace ebi
