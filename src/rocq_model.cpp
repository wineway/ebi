#include "rocq_model.hpp"
#include "rocq_vectors.hpp"

#include <charconv>

namespace ebi::rocq {
namespace {
[[noreturn]] void malformed() {
    throw Error("E_ROCQ_MODEL: unexpected evaluation result");
}

// Emit a typed stream of decimal integers. Lengths are computed on the
// actual list. An explicit arity keeps tuple boundaries in the transcript,
// including empty and singleton tuples. No source names enter this query.
std::string encode(const Ty& type, std::string term, unsigned depth = 0) {
    auto name = "v" + std::to_string(depth);
    if (type->kind == K::Sigma) {
        // Keep both the witness and the independently evaluated list length.
        if (!vectorPair(type))
            fail(type->loc, "E_ROCQ_UNSUPPORTED: model field " + show(type));
        auto vector = encode(type->args[1], "(projT2 " + name + ")", depth + 1);
        return "(let " + name + " := " + term + " in cons 2%Z (cons (Z.of_nat (projT1 " +
               name + ")) " + vector + "))";
    }
    if (type->kind == K::Vector) {
        auto row = "item" + std::to_string(depth);
        auto body = encode(type->args.at(1), row, depth + 1);
        return "(let " + name + " := proj1_sig " + term +
               " in cons (Z.of_nat (List.length " + name + ")) (ebi_rows " + name +
               " (fun " + row + " => " + body + ")))";
    }
    if (type->kind == K::Product && type->name.empty()) {
        auto fields = "(projT2 " + term + ")";
        std::string code, end;
        // Name each suffix once. Repeating snd on the same spine for
        // every projection would make large output queries quadratic.
        for (size_t i = 0; i < type->args.size(); ++i) {
            auto suffix = name + "_" + std::to_string(i);
            code += "(let " + suffix + " := " + fields + " in List.app " +
                    encode(type->args[i], "(fst " + suffix + ")", depth + 1) + " ";
            fields = "(snd " + suffix + ")";
            end += ")";
        }
        return "(cons " + std::to_string(type->args.size()) + "%Z " + code + "nil" + end + ")";
    }
    if (simpleInt(type)) {
        if (subtype(type, natural()))
            term = "(Z.of_nat " + term + ")";
        return "(cons " + term + " nil)";
    }
    if (equal(type, boolean()))
        return "(cons (if " + term + " then 1%Z else 0%Z) nil)";
    fail(type->loc, "E_ROCQ_UNSUPPORTED: model field " + show(type));
}

std::string number(std::string value, bool allowNegative) {
    // In the locked Z notation a negative literal prints as (-123).
    // Keep arbitrary precision without accepting an unevaluated expression.
    bool negative = allowNegative && value.starts_with("(-") && value.ends_with(')');
    if (negative)
        value = value.substr(2, value.size() - 3);
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos ||
        (value.front() == '0' && (negative || value.size() > 1)))
        malformed();
    return negative ? "-" + value : value;
}

std::string take(const std::vector<std::string>& rows, size_t& index, std::string_view prefix) {
    if (index >= rows.size() || !rows[index].starts_with(prefix))
        throw Error("E_ROCQ_MODEL: missing model evaluation");
    return rows[index++].substr(prefix.size());
}

// Evaluate only closed size expressions when validating the returned data.
// No result from this check enters the verification unit or the proof.
using Lengths = std::map<std::string, mpz_class>;
std::optional<mpz_class> expectedLength(const Ty& index, const Lengths& lengths) {
    if (index->kind == K::Integer)
        return mpz_class(index->name, 10);
    if (index->kind == K::Value) {
        auto it = lengths.find(index->name);
        if (it == lengths.end())
            malformed();
        return it->second;
    }
    if (index->kind != K::Calc)
        return {};
    Types args;
    for (auto& part : index->args) {
        auto extent = expectedLength(part, lengths);
        if (!extent)
            return {};
        args.push_back(integer(*extent));
    }
    auto result = calc(index->name, std::move(args));
    if (result->kind != K::Integer)
        return {};
    return mpz_class(result->name, 10);
}

std::string decode(const Ty& type, const std::vector<std::string>& rows, size_t& index,
                   const Lengths& lengths = {}) {
    auto item = take(rows, index, "EBI_ITEM ");
    if (type->kind == K::Sigma) {
        if (item != "2" || !vectorPair(type))
            malformed();
        auto witness = number(take(rows, index, "EBI_ITEM "), false);
        auto inner = lengths;
        inner[type->args[0]->args[0]->name] = mpz_class(witness, 10);
        auto vector = decode(type->args[1], rows, index, inner);
        return "{" + witness + "," + vector + "}";
    }
    if (simpleInt(type)) {
        auto result = number(std::move(item), !subtype(type, natural()));
        auto lo = lower(type), hi = upper(type);
        auto value = mpz_class(result, 10);
        if ((lo && value < *lo) || (hi && value > *hi))
            malformed();
        return result;
    }
    if (equal(type, boolean())) {
        if (item == "1" || item == "0")
            return item == "1" ? "true" : "false";
        malformed();
    }
    bool tuple = type->kind == K::Product && type->name.empty();
    if (!tuple && type->kind != K::Vector)
        malformed();
    auto digits = number(std::move(item), false);
    size_t count{};
    auto end = digits.data() + digits.size();
    auto [parsed, error] = std::from_chars(digits.data(), end, count);
    if (error != std::errc{} || parsed != end || count > rows.size() - index)
        malformed();
    if (tuple) {
        if (count != type->args.size())
            malformed();
    } else {
        auto expected = expectedLength(type->args.at(0), lengths);
        if (expected && *expected != count)
            malformed();
    }
    std::string result = tuple ? "{" : "[";
    for (size_t i = 0; i < count; ++i) {
        if (i)
            result += ",";
        result += decode(type->args.at(tuple ? i : 1), rows, index, lengths);
    }
    return result + (tuple ? "}" : "]");
}
} // namespace

std::string modelQuery(const Document& model) {
    if (!model.compositeModel) {
        std::string scope = model.signedModel ? "Open Scope Z_scope.\n" : "";
        return scope + "Goal 0 = 0. let value := eval vm_compute in (" + model.model +
               ") in idtac \"EBI_MODEL\" value. reflexivity. Qed.";
    }
    return R"(Polymorphic Definition ebi_rows {A : Type} (xs : list A)
    (emit : A -> list Z) : list Z := List.concat (List.map emit xs).
Ltac ebi_items xs :=
  lazymatch xs with
  | nil => idtac "EBI_MODEL_DONE"
  | cons ?n ?ys => idtac "EBI_ITEM" n; ebi_items ys
  end.
Open Scope Z_scope.
Goal 0 = 0.
  idtac "EBI_MODEL_BEGIN".
  let values := eval vm_compute in )" + encode(model.compositeModel, model.model) +
           " in ebi_items values.\n  reflexivity.\nQed.";
}

std::string decodeModel(const Document& model, const std::vector<std::string>& rows,
                        size_t& cursor) {
    if (model.compositeModel) {
        if (cursor >= rows.size() || rows[cursor++] != "EBI_MODEL_BEGIN")
            malformed();
        auto result = decode(model.compositeModel, rows, cursor);
        if (cursor >= rows.size() || rows[cursor++] != "EBI_MODEL_DONE")
            malformed();
        return result;
    }
    auto item = take(rows, cursor, "EBI_MODEL ");
    if (model.booleanModel) {
        if (item != "true" && item != "false")
            malformed();
        return item;
    }
    return number(std::move(item), model.signedModel);
}
} // namespace ebi::rocq
