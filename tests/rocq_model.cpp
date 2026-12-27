#include "../src/rocq_model.hpp"

#include <iostream>

using namespace ebi;
using namespace ebi::rocq;

namespace {
using Rows = std::vector<std::string>;
std::string decode(const Document& model, const Rows& rows) {
    size_t cursor{};
    auto result = decodeModel(model, rows, cursor);
    if (cursor != rows.size())
        throw Error("E_ROCQ_AUDIT: unexpected trailing model output");
    return result;
}

void reject(const Document& model, const Rows& rows) {
    try {
        decode(model, rows);
    } catch (const Error& e) {
        if (std::string_view(e.what()).starts_with("E_ROCQ_"))
            return;
        throw;
    }
    throw Error("accepted an invalid model result");
}

void exercise() {
    Document model;
    model.model = "ef_main";
    reject(model, {});
    reject(model, {"EBI_MODEL 01"});
    reject(model, {"EBI_MODEL (-1)"});
    model.signedModel = true;
    reject(model, {"EBI_MODEL (-0)"});
    reject(model, {"EBI_MODEL 1 + 1"});
    if (decode(model, {"EBI_MODEL (-4294967297)"}) != "-4294967297")
        throw Error("signed model value lost its precision");
    model.signedModel = false;
    model.booleanModel = true;
    for (std::string value : {"false", "true"})
        if (decode(model, {"EBI_MODEL " + value}) != value)
            throw Error("incorrect boolean result");
    reject(model, {"EBI_MODEL 0"});
    reject(model, {"EBI_MODEL true", "EBI_MODEL false"});
    model.booleanModel = false;

    auto tuple = ty(K::Product, {}, {natural(), ty(K::Product, {}, {range({}, {})})});
    model.compositeModel = ty(K::Vector, {}, {integer(2), tuple});
    Rows rows{"EBI_MODEL_BEGIN", "EBI_ITEM 2", "EBI_ITEM 2", "EBI_ITEM 1",
              "EBI_ITEM 1", "EBI_ITEM (-123456789123456789123456789)",
              "EBI_ITEM 2", "EBI_ITEM 0", "EBI_ITEM 1", "EBI_ITEM 42", "EBI_MODEL_DONE"};
    if (decode(model, rows) != "[{1,{-123456789123456789123456789}},{0,{42}}]")
        throw Error("nested model value lost its shape");
    for (size_t i = 0; i < rows.size(); ++i) {
        auto truncated = rows;
        truncated.erase(truncated.begin() + i);
        reject(model, truncated);
    }
    for (const auto& [index, replacement] : std::map<unsigned, std::string>{
             {1, "EBI_ITEM 3"}, {2, "EBI_ITEM 1"}, {3, "EBI_ITEM (-4)"},
             {4, "EBI_ITEM 18446744073709551616"}, {5, "EBI_ITEM 0x10"},
             {6, "EBI_ITEM (-2)"}, {7, "EBI_ITEM 00"}, {8, "EBI_ITEM 0"},
             {9, "EBI_AUDIT_DONE"}, {10, "Closed under the global context"}}) {
        auto altered = rows;
        altered.at(index) = replacement;
        reject(model, altered);
    }
    model.compositeModel = ty(K::Product, {}, {ty(K::Product), ty(K::Vector, {}, {integer(0), tuple})});
    if (decode(model, {"EBI_MODEL_BEGIN", "EBI_ITEM 2", "EBI_ITEM 0", "EBI_ITEM 0",
                       "EBI_MODEL_DONE"}) != "{{},[]}")
        throw Error("empty tuple and vector confused");
    auto n = value("N");
    auto sigma = ty(K::Sigma, {}, {ty(K::Nat, {}, {n}), ty(K::Vector, {}, {n, natural()})});
    model.compositeModel = ty(K::Product, {}, {sigma, sigma});
    Rows pairs{"EBI_MODEL_BEGIN", "EBI_ITEM 2", "EBI_ITEM 2", "EBI_ITEM 1", "EBI_ITEM 1",
               "EBI_ITEM 7", "EBI_ITEM 2", "EBI_ITEM 0", "EBI_ITEM 0", "EBI_MODEL_DONE"};
    if (decode(model, pairs) != "{{1,[7]},{0,[]}}")
        throw Error("dependent vector witnesses lost their scope");
    for (size_t i : {2, 3, 4, 7, 8}) {
        auto altered = pairs;
        altered[i] = "EBI_ITEM 3";
        reject(model, altered);
    }
    auto bad = ty(K::Sigma, {}, {ty(K::Nat, {}, {value("M")}), sigma->args[1]});
    model.compositeModel = ty(K::Product, {}, {sigma, bad});
    reject(model, pairs);
    auto m = value("M");
    auto row = ty(K::Vector, {}, {ty(K::Calc, "succ", {n}), natural()});
    auto inner = ty(K::Sigma, {}, {ty(K::Nat, {}, {m}), ty(K::Vector, {}, {m, row})});
    model.compositeModel = ty(K::Sigma, {}, {sigma->args[0], ty(K::Vector, {}, {n, inner})});
    Rows nested{"EBI_MODEL_BEGIN", "EBI_ITEM 2", "EBI_ITEM 1", "EBI_ITEM 1", "EBI_ITEM 2",
                "EBI_ITEM 1", "EBI_ITEM 1", "EBI_ITEM 2", "EBI_ITEM 7", "EBI_ITEM 8",
                "EBI_MODEL_DONE"};
    if (decode(model, nested) != "{1,[{1,[[7,8]]}]}")
        throw Error("lost an outer length witness in a nested pair");
    nested[7] = "EBI_ITEM 1";
    nested.erase(nested.begin() + 9);
    reject(model, nested);
}
} // namespace

int main() {
    try {
        exercise();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
