#include "ebi/pipeline.hpp"
#include "ebi/variants.hpp"

#include <iostream>

using namespace ebi;
namespace {
void expect(bool condition, const std::string& message) {
    if (!condition)
        throw Error("variant shape: " + message);
}

void domains() {
    const auto tag = atom("item");
    auto tuple = [&](Types fields) {
        fields.insert(fields.begin(), tag);
        return ty(K::Product, {}, std::move(fields));
    };
    const auto unary = tuple({});
    const auto binary = tuple({range(0, 10)});
    const auto ternary = tuple({integer(0), ty(K::Atom)});
    auto shape = variantShape(unionOf({tag, unary, binary, ternary}));
    expect(shape && shape->alternatives.size() == 4, "different arities collapsed");
    const auto& arms = shape->alternatives;
    expect(!arms[0].tuple && arms[1].tuple && arms[1].fields.empty() &&
               arms[2].fields.size() == 1 && arms[3].fields.size() == 2,
           "bare atom, singleton tuple or field numbering changed");
    expect(arms[2].tag == "item" && equal(arms[2].fields[0], range(0, 10)) &&
               arms[3].fields[1]->kind == K::Atom,
           "the tag leaked into payload fields");

    auto sameArity = [&](Ty other) {
        return variantShape(ty(K::Union, {}, {binary, tuple({other})}));
    };
    expect(sameArity(range(11, 20)).has_value(), "disjoint payloads rejected");
    expect(!sameArity(range(10, 20)) && !sameArity(integer(2)),
           "overlapping payloads selected by order");
    const auto open = tuple({ty(K::Var, "A")});
    expect(variantAlternative(open) && !variantShape(open), "open template became a closed shape");
    // A named and an unnamed producer are indistinguishable at run time.
    // Substitution and erasure must retain the name without selecting it.
    const auto head = ty(K::Hkt, "entry", {open->args[1]}, "left");
    const auto named = withOrigins(open, {head});
    const auto other = ty(K::Hkt, "entry", {binary->args[1]}, "right");
    for (const auto& input : {unionOf({open, named}), unionOf({named, open})}) {
        const auto mixed = substitute(input, {{"A", binary->args[1]}});
        const auto view = variantShape(mixed);
        expect(view && !view->origins.selected && view->origins.possible.size() == 1 &&
                   equal(view->origins.possible.front(), withArgs(head, {binary->args[1]})) &&
                   equal(mixed, binary),
               "a partial constructor origin changed the domain or became a receiver");
        const auto joined = variantShape(unionOf({mixed, withOrigins(binary, {other}), mixed}));
        expect(joined && !joined->origins.selected && joined->origins.possible.size() == 2 &&
                   joined->origins.possible[0]->module == "left" &&
                   joined->origins.possible[1]->module == "right",
               "a later join forgot or duplicated an origin");
    }
    auto native = withLayout(binary, std::make_shared<const LayoutSpec>());
    auto record = ty(K::Product, "#item", binary->args);
    for (auto invalid : {ty(K::Any), ty(K::Atom), ty(K::Product, {}, {ty(K::Atom)}),
                         ty(K::Union, {}, {tag, integer(1)}), ty(K::Product, ":=", binary->args),
                         native, record, tuple({native}), tuple({record}), tuple({ty(K::Any)})})
        expect(!variantShape(invalid), "unsupported field or layout accepted");
    auto quoted = variantShape(ty(K::Product, {}, {atom("x\ny"), atom("a\tb")}));
    expect(quoted && describeVariant({VariantOp::Construct, *quoted, 1, 0}).find_first_of("\n\t") ==
                         std::string::npos,
           "atom split the operation report");
}

RuntimeProgram compile(const fs::path& path, bool cache = true) {
    Options options;
    options.action = "check";
    options.normalizationCache = cache;
    options.sources = {path};
    Program source;
    auto checked = checkProgram(source, options);
    auto runtime = lower(std::move(checked));
    // Every inspection in this test takes place after source destruction.
    return runtime;
}

const RuntimeFunction& lookup(const RuntimeProgram& runtime, std::string_view name) {
    for (const auto& module : runtime.modules)
        if (module.name == runtime.entry)
            for (const auto& function : module.functions)
                if (function.key.first == name)
                    return function;
    throw Error("missing fixture function " + std::string(name));
}

const VariantAnnotation& annotation(const RuntimeNode& node, VariantOp op) {
    expect(node->variant && node->variant->op == op, "unexpected operation at " + node->loc.str());
    return *node->variant;
}

void aliases(const fs::path& dir) {
    const auto source = dir / "shape_flow.ebi";
    const auto runtime = compile(source);
    const auto report = runtime.dump();
    expect(report == runtime.dump() && report == compile(source, false).dump(),
           "operation report changed between matching checks");
    expect(report.contains("\nvariants\n") && report.contains(" Construct source=v") &&
               report.contains(" SwitchVariant source=v") && report.contains(" Project source=v"),
           "missing operation in the runtime report");
    const auto& first = lookup(runtime, "first");
    const auto& second = lookup(runtime, "second");
    expect(equal(first.output, second.output), "fixture constructors should be structurally equal");
    const auto& l = annotation(first.clauses[0].body[0], VariantOp::Construct);
    const auto& r = annotation(second.clauses[0].body[0], VariantOp::Construct);
    expect(l.shape.origins.selected && r.shape.origins.selected &&
               l.shape.origins.selected->module == "shape_left" &&
               r.shape.origins.selected->module == "shape_right" && l.alternative == 1 &&
               r.alternative == 1 && l.shape.alternatives.size() == 2 &&
               r.shape.alternatives.size() == 2,
           "producer lost the consumer's constructor identity");
    const auto& nested = lookup(runtime, "nested").clauses[0].body[0];
    const auto& payload = annotation(nested->args[1], VariantOp::Construct);
    expect(payload.shape.origins.selected &&
               equal(payload.shape.origins.selected, l.shape.origins.selected) &&
               payload.shape.alternatives.size() == 2,
           "nested constructor lost the enclosing arm's field domain");
    std::set<std::string> selected;
    unsigned requests = 0;
    for (const auto& module : runtime.modules)
        for (const auto& f : module.functions) {
            if (f.requested) {
                ++requests;
                expect(f.instance && annotation(f.clauses[0].body[0], VariantOp::Construct)
                                         .shape.origins.selected,
                       "explicit specialization lost its constructor");
            }
            if (f.constructorBindings.contains("M")) {
                const auto& head = f.constructorBindings.at("M");
                const auto& call = f.clauses[0].body[0];
                expect(f.instance && !f.requested && call->target &&
                           call->target->module == head->module,
                       "selected Behaviour disagrees with the erased call");
                selected.insert(head->module);
            }
        }
    expect(requests == 1, "explicit specialization lost its retention flag");
    expect(selected == std::set<std::string>{"shape_left", "shape_right"},
           "same-layout Behaviour instances coalesced");
    const auto& joined = lookup(runtime, "joined").clauses[0].body[1];
    const auto& heads = annotation(joined, VariantOp::Switch).shape.origins;
    expect(!heads.selected && heads.possible.size() == 2 &&
               equal(heads.possible[0], l.shape.origins.selected) &&
               equal(heads.possible[1], r.shape.origins.selected),
           "a join selected one of two different applications");
    const auto& producer = lookup(runtime, "alias").clauses[0].body[0]->args[1];
    for (const auto& branch : producer->clauses) {
        const auto& construct = annotation(branch.body[0], VariantOp::Construct);
        expect(construct.shape.origins.selected &&
                   equal(construct.shape.origins.selected, l.shape.origins.selected),
               "consumer identity lost across an alias and a join");
    }
    const auto& result = lookup(runtime, "result");
    const auto& fail = annotation(result.clauses[0].body[0], VariantOp::Construct);
    expect(fail.alternative == 1 && fail.shape.alternatives[1].fields[0]->kind == K::Atom,
           "Result lost its arbitrary atom reason");

    const auto& test = lookup(runtime, "partial").clauses[0].body[0];
    const auto& info = annotation(test, VariantOp::Switch);
    const auto& success = test->clauses[0].patterns[0];
    const auto& field = annotation(success->args[1], VariantOp::Project);
    expect(info.edges.size() == 2 && info.edges[0].pattern == success->valueId &&
               info.edges[0].alternatives == std::vector<size_t>{1} &&
               info.edges[1].alternatives == std::vector<size_t>{0, 1} &&
               meet(success->type, info.edges[1].narrowed)->kind == K::Bottom,
           "payload mismatch lost the narrowed remainder");
    expect(field.field == 2 && field.source == info.source && field.alternative == 1 &&
               !test->clauses[1].patterns[0]->variant,
           "projection escaped the matching edge");
    for (const std::string name : {"marked", "placed", "external", "overlap", "wrap"})
        expect(!report.contains("  variant shape_flow:" + name + "/"),
               "unsafe shape reached the report for " + name);

    const auto& make = lookup(runtime, "item");
    const auto& arity = lookup(runtime, "arity").clauses[0].body[0];
    const auto& cases = annotation(arity, VariantOp::Switch);
    expect(cases.edges.size() == 4, "same tag with different arities lost a branch");
    for (size_t i = 0; i < 4; ++i) {
        const auto& item = annotation(make.clauses[i].body[0], VariantOp::Construct);
        expect(item.alternative == i && cases.edges[i].alternatives == std::vector<size_t>{i},
               "same-tag producer and consumer disagree");
    }
    const auto& triple = arity->clauses[3].patterns[0];
    expect(!triple->args[1]->variant && annotation(triple->args[2], VariantOp::Project).field == 3,
           "ignored field created a projection or shifted a later field");
    const auto& tag = lookup(runtime, "tag").clauses[0].body[0]->args[0]->args[0];
    expect(annotation(tag, VariantOp::Project).field == 1, "missing tag variable projection");

    const auto& bound = lookup(runtime, "bound").clauses[0];
    const auto& match = bound.body[0];
    const auto& prebound = match->clauses[0].patterns[0]->args[1];
    expect(prebound->binding == bound.patterns[1]->binding &&
               annotation(match, VariantOp::Switch).edges[1].alternatives.size() == 2,
           "pre-bound payload mismatch was treated as a complete success arm");
    for (const auto name : {"left_first", "right_first"}) {
        const auto& value = lookup(runtime, name).clauses[0].body[0]->args[1];
        expect(!annotation(value, VariantOp::Construct).shape.origins.selected,
               "conflicting consumers selected a constructor by visit order");
    }
}

void local(const fs::path& dir) {
    for (const std::string kind : {"binding", "option"}) {
        const auto runtime = compile(dir / ("local_" + kind + ".ebi"));
        for (const auto& f : runtime.modules[0].functions) {
            const auto& body = f.clauses[0].body;
            const auto& producer = body[0]->args[1];
            const auto& consumer = body[1];
            const auto& test = annotation(consumer, VariantOp::Switch);
            expect(test.source == consumer->args[0]->valueId && test.edges.size() == 2,
                   "switch lost the evaluated operand");
            if (kind == "binding")
                expect(producer->merges.size() == 1 &&
                           producer->merges[0].binding == consumer->args[0]->binding,
                       "wrong branch binding");
            for (const auto& c : producer->clauses) {
                const auto& value = kind == "binding" ? c.body[0]->args[1] : c.body[0];
                const auto& op = annotation(value, VariantOp::Construct);
                expect(op.alternative && op.shape.alternatives.size() == 2 &&
                           op.shape.alternatives[*op.alternative].tuple == (value->op == Op::Tuple),
                       "construction lost the full union");
                const auto& alt = op.shape.alternatives[*op.alternative];
                expect(alt.tag == test.shape.alternatives[*op.alternative].tag &&
                           alt.tag == (alt.tuple ? value->args[0]->text : value->text),
                       "renaming or reversing arms changed the selected alternative");
            }
        }
    }
    const auto runtime = compile(dir / "local_observe.ebi");
    for (const std::string tag : {"ok", "found"}) {
        const auto& payload = lookup(runtime, "element_" + tag).clauses[0].body[0];
        const auto& head = lookup(runtime, "tag_" + tag).clauses[0].body[0]->args[0];
        expect(annotation(payload, VariantOp::Project).field == 2 &&
                   annotation(head, VariantOp::Project).field == 1,
               "element lost the logical tuple position");
    }
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2)
        throw Error("expected the variant fixture directory");
    domains();
    aliases(argv[1]);
    local(argv[1]);
    std::cout << "Checked variant shapes, typed operations, provenance and erasure\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
