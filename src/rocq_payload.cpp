#include "rocq_payload.hpp"

#include <algorithm>
#include <ranges>

namespace ebi::rocq {
namespace {
[[noreturn]] void unsupported(const Loc& loc, const std::string& detail) {
    fail(loc, "E_ROCQ_UNSUPPORTED: " + detail);
}

bool atomDomain(const Ty& type) {
    return type->kind == K::Literal ||
           (type->kind == K::Union && !type->args.empty() &&
            std::ranges::all_of(type->args, [](const Ty& t) { return t->kind == K::Literal; }));
}

bool selector(const Function& f) {
    return f.sig && f.mode == Mode::Total && f.sig->inputs.size() == 1 &&
           atomDomain(f.sig->inputs.front()) && f.sig->output->kind == K::Universe &&
           f.sig->output->args.empty();
}

// Each leaf is a singleton indexed by the atom itself. Two unrelated sets
// of the same size therefore have distinct carriers. The selector's domain
// fixes the injection of every tag even if the clauses use another order.
struct Domain {
    std::vector<std::string> labels;
    std::string carrier;

    explicit Domain(const Ty& type) {
        if (type->kind == K::Literal)
            labels.push_back(type->name);
        else
            for (const auto& tag : type->args)
                labels.push_back(tag->name);
        if (labels.empty() || std::set(labels.begin(), labels.end()).size() != labels.size())
            unsupported(type->loc, "expected distinct atom alternatives");
        for (const auto& label : std::views::reverse(labels)) {
            auto leaf = "{atom : positive | atom = " + atomCode(label) + "}";
            carrier = carrier.empty() ? leaf : "(sum " + leaf + " " + carrier + ")";
        }
    }

    std::string inject(const Node& tag, bool pattern) const {
        if (tag->op != Op::Atom || !tag->args.empty() || !equal(tag->type, atom(tag->text)))
            unsupported(tag->loc, "expected a literal atom index");
        auto it = std::ranges::find(labels, tag->text);
        if (it == labels.end())
            unsupported(tag->loc, "atom index outside the declared domain");
        std::string term = pattern ? "_" : "(exist _ " + atomCode(tag->text) + " eq_refl)";
        if (std::next(it) != labels.end())
            term = "(inl " + term + ")";
        for (; it != labels.begin(); --it)
            term = "(inr " + term + ")";
        return term;
    }
};

const Function& typeFunction(const VerificationUnit& unit, const Function& f, const Document& doc) {
    const auto& input = f.sig->inputs.front();
    const auto& result = f.sig->output;
    if (input->args[0]->kind != K::Value || result->args.size() != 1 ||
        !equal(input->args[0], result->args[0]))
        unsupported(result->loc, "type application must use the declared value index");
    auto module = unit.program.modules.find(result->module);
    Key key{result->name, 1};
    if (module == unit.program.modules.end() || !module->second.functions.contains(key))
        unsupported(result->loc, "unresolved atom-indexed type function");
    const auto& target = module->second.functions.at(key);
    if (!selector(target) || !doc.definitions.contains(&target))
        unsupported(result->loc, "unchecked atom-indexed type function");
    return target;
}

const std::string byteType = "{byte : nat | byte < 256}";

std::string branchType(const Node& term) {
    if (term->op == Op::Call && !term->target && term->module == "ebi" && term->args.empty() &&
        term->type->kind == K::Universe) {
        if (term->text == "nat")
            return "nat";
        if (term->text == "binary")
            return "(list " + byteType + ")";
    }
    unsupported(term->loc, "expected a natural or binary type in an atom-indexed branch");
}

std::string branchValue(const Node& term, Document& doc, const VectorRenderer& render) {
    if (term->op != Op::Binary)
        return render.expression(term);
    std::string result;
    for (const auto& part : term->args) {
        if (part->op != Op::Segment || part->args.size() != 1 || !part->text.empty() ||
            part->args[0]->op != Op::Int || !subtype(part->args[0]->type, range(0, 255)))
            unsupported(part->loc, "expected an unsigned byte literal in the binary");
        auto name = "byte_" + std::to_string(part->valueId);
        auto value = render.expression(part->args[0]);
        doc.add("  let " + name + " : " + byteType + " := exist (fun byte : nat => byte < 256) " +
                    value + " ltac:(cbn; lia) in",
                part->loc, "E_PROOF");
        result += "(cons " + name + " ";
    }
    return result + "(@nil " + byteType + ")" + std::string(term->args.size(), ')');
}

void emitBranches(const VerificationUnit& unit, const Function& f, Document& doc,
                  const VectorRenderer& render) {
    const bool types = selector(f);
    const auto& target = types ? f : typeFunction(unit, f, doc);
    Domain domain(target.sig->inputs.front());
    if (!types &&
        !std::ranges::is_permutation(domain.labels, Domain(f.sig->inputs[0]->args[1]).labels))
        unsupported(f.sig->inputs.front()->loc,
                    "type function and consumer have different domains");

    const auto parameter = "(tag : " + domain.carrier + ")";
    const auto result = types ? "Type" : functionName(target) + " tag";
    const auto name = functionName(f);
    doc.claim(name, "forall " + parameter + ", " + result, f.loc, "E_PROOF");
    doc.add("Definition " + name + " " + parameter + " : " + result + " :=", f.loc, "E_PROOF");
    doc.add(types ? "  match tag with"
                  : "  match tag as index return " + functionName(target) + " index with",
            f.sig->output->loc, "E_COVERAGE");
    std::set<std::string> covered;
    for (const auto& row : f.clauses) {
        if (!row.guards.empty() || row.patterns.size() != 1 || row.body.size() != 1)
            unsupported(row.loc, "expected one unguarded expression per atom");
        const auto& tag = row.patterns.front();
        auto pattern = domain.inject(tag, true);
        if (!covered.insert(tag->text).second)
            unsupported(tag->loc, "repeated atom pattern");
        doc.add("  | " + pattern + " =>", tag->loc, "E_COVERAGE");
        const auto& term = row.body.front();
        auto value = types ? branchType(term) : branchValue(term, doc, render);
        doc.add("    " + value, term->loc, "E_PROOF");
    }
    if (covered.size() != domain.labels.size())
        fail(f.loc, "E_COVERAGE: missing atom branch in " + f.name());
    doc.add("  end.", f.loc, "E_COVERAGE");
}
} // namespace

bool payloadConsumer(const Function& f) {
    if (!f.sig || f.mode != Mode::Total || f.sig->inputs.size() != 1 ||
        f.sig->output->kind != K::App)
        return false;
    const auto& input = f.sig->inputs.front();
    return input->kind == K::Val && input->args.size() == 2 && atomDomain(input->args[1]);
}

bool payloadExpression(const Node& term) {
    bool found = false;
    walk(term, [&](const Node& e) {
        found |= e->op == Op::Call && e->target && payloadConsumer(*e->target);
    });
    return found;
}

bool payloadDefinition(const Function& f) {
    if (selector(f) || payloadConsumer(f))
        return true;
    if (!f.sig || f.mode != Mode::Total || !f.sig->inputs.empty() ||
        !equal(f.sig->output, natural()) || f.clauses.size() != 1)
        return false;
    const auto& row = f.clauses.front();
    return row.guards.empty() && row.body.size() == 1 && payloadExpression(row.body.front());
}

std::string payloadApplication(const VerificationUnit& unit, const Node& call, Document& doc) {
    const auto& f = *call->target;
    if (!doc.definitions.contains(&f) || call->args.size() != 1 || call->moduleVariable ||
        call->abstractCall)
        unsupported(call->loc, "expected a checked atom-indexed call");
    const auto& target = typeFunction(unit, f, doc);
    const auto& arg = call->args.front();
    Domain domain(target.sig->inputs.front());
    auto tag = "tag_" + std::to_string(arg->valueId);
    auto result = "selected_" + std::to_string(call->valueId);
    doc.add("  let " + tag + " : " + domain.carrier + " := " + domain.inject(arg, false) + " in",
            arg->loc, "E_PROOF");
    doc.add("  let " + result + " : " + functionName(target) + " " + tag +
                " := " + functionName(f) + " " + tag + " in",
            call->loc, "E_PROOF");
    return result;
}

void emitPayloadDefinition(const VerificationUnit& unit, const Function& f, Document& doc,
                           const VectorRenderer& render) {
    if (f.external || f.measure >= 0 || std::ranges::find(f.calls, &f) != f.calls.end())
        unsupported(f.loc, "external or recursive atom-indexed definition");
    auto name = functionName(f);
    if (!f.sig->inputs.empty())
        emitBranches(unit, f, doc, render);
    else {
        const auto& term = f.clauses.front().body.front();
        doc.claim(name, "nat", f.loc, "E_PROOF");
        doc.add("Definition " + name + " : nat :=", f.loc, "E_PROOF");
        doc.add("  " + render.expression(term) + ".", term->loc, "E_PROOF");
    }
    for (const auto& goal : unit.obligations)
        if (goal.definition == &f && !doc.goals.contains(goal.id))
            unsupported(goal.loc, "unmatched atom-indexed proof obligation");
    doc.definitions.emplace(&f, name);
}
} // namespace ebi::rocq
