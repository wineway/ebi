#include "rocq_tuples.hpp"

namespace ebi::rocq {
namespace {
std::string fields(const std::vector<std::string>& terms) {
    if (terms.empty())
        return "tt";
    return "(" + join(terms, ", (") + ", tt" + std::string(terms.size(), ')');
}

class Comparison {
    const TupleRenderer& render;
    unsigned next{};

    std::string components(const Ty& type, const Loc& loc) const {
        std::vector<std::string> types;
        for (const auto& field : type->args)
            types.push_back(carrier(field, loc));
        return "[" + join(types, "; ") + "]";
    }

    // Integers have the same equality under == and =:=. No float or other
    // carrier may enter this comparison by coercion.
    std::string carrier(const Ty& type, const Loc& loc) const {
        if (type->kind == K::Product && type->name.empty() && !type->layout)
            return "ETuple " + components(type, loc);
        if (simpleInt(type))
            return subtype(type, natural()) ? "nat" : "Z";
        if (type->kind == K::Nat || type->kind == K::Index || type->kind == K::Fin ||
            finUnion(type))
            return "nat";
        fail(loc, "E_ROCQ_UNSUPPORTED: tuple comparison field " + show(type));
    }

    std::string construct(const Node& node) const {
        if (node->op != Op::Tuple)
            return render(node);
        if (node->type->kind != K::Product || node->args.size() != node->type->args.size())
            fail(node->loc, "E_ROCQ_UNSUPPORTED: unknown tuple arity");
        std::vector<std::string> terms;
        for (const auto& child : node->args)
            terms.push_back(construct(child));
        return "(tuple " + components(node->type, node->loc) + " " + fields(terms) + ")";
    }

    // Destructure the actual operand. A field's position and tuple boundary
    // come from this pattern, never from reducing an Ebi value in the host.
    std::string observe(const Ty& type, const std::string& value, const Loc& loc) {
        if (type->kind != K::Product)
            return carrier(type, loc) == "nat" ? "[inl (Z.of_nat " + value + ")]"
                                               : "[inl " + value + "]";
        std::vector<std::string> names, children;
        for (const auto& field : type->args) {
            names.push_back("field_" + std::to_string(++next));
            children.push_back(observe(field, names.back(), loc));
        }
        return "(let '" + fields(names) + " := projT2 " + value + " in ebi_tuple_fields [" +
               join(children, "; ") + "])";
    }

public:
    explicit Comparison(const TupleRenderer& renderer) : render(renderer) {}

    std::string operand(const Node& node, const std::string& name, Document& doc) {
        auto type = carrier(node->type, node->loc);
        auto term = construct(node);
        doc.add("  let " + name + " : " + type + " := " + term + " in", node->loc, "E_PROOF");
        return observe(node->type, name, node->loc);
    }
};
} // namespace

bool tupleComparison(const Function& f) {
    if (!f.sig || f.mode != Mode::Total || !f.sig->inputs.empty() ||
        !equal(f.sig->output, boolean()) || f.clauses.size() != 1)
        return false;
    const auto& clause = f.clauses.front();
    if (!clause.guards.empty() || clause.body.size() != 1)
        return false;
    const auto& op = clause.body.front();
    return op->op == Op::BinaryOp && op->args.size() == 2 &&
           (op->text == "=:=" || op->text == "=/=" || op->text == "==" || op->text == "/=") &&
           (op->args[0]->type->kind == K::Product || op->args[1]->type->kind == K::Product);
}

void emitTupleComparison(const VerificationUnit& unit, const Function& f, Document& doc,
                         const TupleRenderer& render) {
    const auto& op = f.clauses.front().body.front();
    auto name = functionName(f);
    doc.claim(name, "bool", f.loc, "E_PROOF");
    doc.add("Definition " + name + " : bool :=", f.loc, "E_PROOF");
    Comparison comparison(render);
    auto left = comparison.operand(op->args[0], "tuple_left", doc);
    auto right = comparison.operand(op->args[1], "tuple_right", doc);
    auto test = "ebi_tuple_eqb " + left + " " + right;
    if (op->text == "=/=" || op->text == "/=")
        test = "negb (" + test + ")";
    doc.add("  " + test + ".", op->loc, "E_PROOF");
    for (const auto& goal : unit.obligations)
        if (goal.definition == &f && !doc.goals.contains(goal.id))
            fail(goal.loc, "E_ROCQ_UNSUPPORTED: unmatched tuple comparison obligation");
    doc.definitions.emplace(&f, name);
}
} // namespace ebi::rocq
