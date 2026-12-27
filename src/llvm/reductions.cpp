#include "emitter.hpp"

namespace ebi::aot {
namespace {
bool variable(const RuntimeNode& term) {
    return term->op == Op::Var && term->text != "_" && term->binding;
}

bool same(const RuntimeNode& term, const RuntimeNode& binding) {
    return variable(term) && term->binding == binding->binding;
}

bool tagged(const RuntimeNode& node, std::string_view tag) {
    return node->op == Op::Tuple && node->args.size() == 2 && node->args[0]->op == Op::Atom &&
           node->args[0]->text == tag;
}

struct ResultCase {
    RuntimeNode call, value, success, failure;
};

// A disjoint two-arm match on a checked primitive. No guards, hidden calls,
// repeated variables or extra statements may be skipped in either arm.
std::optional<ResultCase> branches(const RuntimeNode& term, std::string_view reason) {
    if (term->op != Op::Case || term->clauses.size() != 2 || term->args.size() != 1)
        return {};
    const auto& call = term->args[0];
    if (call->op != Op::Call || call->target || call->args.size() != 2)
        return {};
    ResultCase result{call};
    for (const auto& arm : term->clauses) {
        if (!arm.guards.empty() || arm.patterns.size() != 1 || arm.body.size() != 1)
            return {};
        const auto& pattern = arm.patterns.front();
        if (tagged(pattern, "ok") && variable(pattern->args[1])) {
            result.value = pattern->args[1];
            result.success = arm.body.front();
        } else if (tagged(pattern, "error") && pattern->args[1]->op == Op::Atom &&
                   pattern->args[1]->text == reason) {
            result.failure = arm.body.front();
        }
    }
    if (!result.success || !result.failure)
        return {};
    return result;
}

bool plus(const RuntimeNode& term) {
    return term->op == Op::BinaryOp && term->text == "+" && term->args.size() == 2;
}

bool unsignedMachine(const Ty& type) {
    return simpleInt(type) && type->module == "ebi" && lower(type) == 0 && upper(type) &&
           *upper(type) > 0 && upper(type)->fits_ulong_p();
}
} // namespace

// Prove an induction invariant from Runtime IR bindings, independent of
// function names. At iteration i the accumulator is the sum of i nonnegative
// elements, at most i * maxElement. Only the success edge advances i (by one)
// and it passes the exact same view. A length check at entry therefore covers
// every conversion, including the last one. We lower the original expressions
// twice; the slow version keeps every range check and error edge.
std::optional<Reduction> Emitter::reduction() {
    const auto& fn = current->source;
    if (fn.inputs.size() != 3 || fn.clauses.size() != 1 || !current->tagged)
        return {};
    const auto& clause = fn.clauses.front();
    if (clause.patterns.size() != 3 || !clause.guards.empty() || clause.body.size() != 1)
        return {};
    const auto& vars = clause.patterns;
    std::set<unsigned> seen;
    for (const auto& var : vars)
        if (!variable(var) || !seen.insert(var->binding).second)
            return {};

    auto read = branches(clause.body.front(), "bounds");
    if (!read || read->call->text != "at" ||
        (read->call->module != "ebi_slice" && read->call->module != "ebi_array") ||
        !seen.insert(read->value->binding).second || !tagged(read->failure, "ok"))
        return {};
    auto step = branches(read->success, "overflow");
    if (!step || step->call->module != "ebi_num" || step->call->text != "checked" ||
        !seen.insert(step->value->binding).second || !tagged(step->failure, "error") ||
        step->failure->args[1]->op != Op::Atom)
        return {};

    size_t data = 3, index = 3, total = 3;
    for (size_t i = 0; i < 3; ++i) {
        if (same(read->call->args[0], vars[i]))
            data = i;
        if (same(read->call->args[1], vars[i]))
            index = i;
        if (same(read->failure->args[1], vars[i]))
            total = i;
    }
    if (data == 3 || index == 3 || total == 3 || data == index || data == total || index == total)
        return {};
    auto collection = base(fn.inputs[data]);
    auto position = base(fn.inputs[index]);
    auto accumulator = base(fn.inputs[total]);
    if (!view(collection) || !simpleInt(position) || lower(position) != 0 ||
        !unsignedMachine(accumulator) || !equal(accumulator, current->payload))
        return {};
    auto element = collection->args.back();
    if (!unsignedMachine(element) || step->call->args[0]->op != Op::Atom ||
        step->call->args[0]->text != accumulator->name)
        return {};
    bool checked = false;
    const auto converted = resultType(step->call->type, checked, step->call->loc);
    if (!checked || !equal(converted, accumulator))
        return {};
    const auto& add = step->call->args[1];
    if (!plus(add) || !((same(add->args[0], vars[total]) && same(add->args[1], read->value)) ||
                        (same(add->args[1], vars[total]) && same(add->args[0], read->value))))
        return {};
    const auto& tail = step->success;
    if (tail->op != Op::Call || !tail->tail || !tail->target || tail->target->external ||
        &target(tail) != current || tail->args.size() != 3 || !same(tail->args[data], vars[data]) ||
        !same(tail->args[total], step->value))
        return {};
    const auto& next = tail->args[index];
    if (!plus(next) || !same(next->args[0], vars[index]) || next->args[1]->op != Op::Int ||
        next->args[1]->text != "1")
        return {};

    mpz_class limit = *upper(accumulator) / *upper(element);
    if (auto maximum = upper(position); maximum && *maximum < limit)
        limit = *maximum;
    if (limit <= 0)
        return {};
    return Reduction{data, index, total, limit.get_ui(), step->call.get()};
}
} // namespace ebi::aot
