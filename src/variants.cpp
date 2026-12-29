#include "ebi/variants.hpp"
#include "ebi/contracts.hpp"
#include "ebi/core.hpp"
#include "ebi/heap.hpp"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace ebi {
std::optional<VariantAlternative> taggedAlternative(const Ty& type) {
    if (!type)
        return {};
    if (type->kind == K::Literal)
        return VariantAlternative{type->name, false, {}};
    if (type->kind != K::Product || type->args.empty() ||
        (!type->name.empty() && !type->name.starts_with('#')))
        return {};
    const auto& tag = type->args.front();
    if (!tag || tag->kind != K::Literal)
        return {};
    return VariantAlternative{tag->name, true, {type->args.begin() + 1, type->args.end()}};
}

std::optional<VariantAlternative> variantAlternative(const Ty& type) {
    // The private ABI must not replace a declared representation.
    if (!type || type->layout ||
        (type->kind == K::Product &&
         (!type->name.empty() || (!type->args.empty() && type->args.front()->layout))))
        return {};
    return taggedAlternative(type);
}

namespace {
bool closedField(const Ty& type) {
    if (!type || type->layout)
        return false;
    // Private selections can hold an opaque handle in an SSA column.
    // The storage ABI still admits only its independently verified scalars.
    if (type->kind == K::Name) {
        auto value = base(type);
        return heapCell(value) ||
               (value->name == "buffer" && (value->module == "ebi_mem" || value->module == "ebi"));
    }
    switch (type->kind) {
    case K::Literal:
    case K::Atom: // A Result reason can be an arbitrary atom.
    case K::Integer:
    case K::Float:
    case K::Binary:
    case K::Bits:
    case K::Nil:
        return true;
    case K::Range:
        return type->args.size() == 2 && std::ranges::all_of(type->args, [](const Ty& bound) {
                   return bound && (bound->kind == K::Integer || bound->kind == K::Unbounded);
               });
    case K::Fun: // A local callable field never receives a storage layout.
    case K::Union:
        return !type->args.empty() && std::ranges::all_of(type->args, closedField);
    case K::Product:
        return type->name.empty() && std::ranges::all_of(type->args, closedField);
    default:
        return false;
    }
}

bool overlap(const VariantAlternative& a, const VariantAlternative& b) {
    if (a.tuple != b.tuple || a.tag != b.tag || a.fields.size() != b.fields.size())
        return false;
    for (size_t i = 0; i < a.fields.size(); ++i)
        if (meet(a.fields[i], b.fields[i])->kind == K::Bottom)
            return false;
    return true;
}
} // namespace

std::optional<VariantShape> variantShape(const Ty& type) {
    if (!type || type->layout)
        return {};
    VariantShape shape{{}, type->origins};
    auto add = [&](const Ty& t) {
        auto alt = variantAlternative(t);
        if (!alt || !std::ranges::all_of(alt->fields, closedField))
            return false;
        for (const auto& prior : shape.alternatives)
            if (overlap(prior, *alt))
                return false;
        shape.alternatives.push_back(std::move(*alt));
        return true;
    };
    if (type->kind == K::Union) {
        if (type->args.empty())
            return {};
        for (const auto& item : type->args)
            if (!add(item))
                return {};
    } else if (!add(type))
        return {};
    return shape;
}

namespace {
std::optional<VariantShape> taggedShape(const Ty& type) {
    // Opaque handles can participate in a private SSA join. They cannot
    // authorize an ordinary variant projection in the erased program:
    // the checked resource contract still owns each projection and exit.
    if (resourceType(type))
        return {};
    // Leave ordinary atom tests (including boolean guards) alone.
    auto tuple = [](const Ty& t) {
        return t && t->kind == K::Product;
    };
    if (!type ||
        (!tuple(type) && (type->kind != K::Union || !std::ranges::any_of(type->args, tuple))))
        return {};
    return variantShape(type);
}

Ty domain(const VariantAlternative& alt) {
    if (!alt.tuple)
        return atom(alt.tag);
    Types args{atom(alt.tag)};
    args.insert(args.end(), alt.fields.begin(), alt.fields.end());
    return ty(K::Product, {}, std::move(args));
}

std::optional<size_t> select(const VariantShape& shape, const Ty& actual) {
    std::optional<size_t> result;
    for (size_t i = 0; i < shape.alternatives.size(); ++i)
        if (subtype(actual, domain(shape.alternatives[i]))) {
            if (result)
                return {};
            result = i;
        }
    return result;
}

// All maps are local to one checked function. Only immutable types and
// numeric identities survive erasure. In particular, an application is
// never reconstructed from the spelling or order of constructor tags.
class Analysis {
    VariantAnnotations annotations;
    std::set<unsigned> excluded, unavailable;
    std::map<unsigned, Ty> consumers;

    void excludeBindings(const Node& pattern) {
        walk(pattern, [&](const Node& p) {
            if (p->binding)
                unavailable.insert(p->binding);
        });
    }

    // A placement or external origin follows the value even after a local
    // binding or a branch join. Do not infer a register value from its type.
    bool excludedValue(const Node& e) {
        if (e->erased) {
            for (const auto& arg : e->args)
                if (arg->preserveEvaluation)
                    excludedValue(arg);
            return false;
        }
        bool unsafe = e->stack || e->gc || e->origin || (e->target && e->target->external) ||
                      (e->type && e->type->layout) || unavailable.contains(e->binding);
        if (e->op == Op::Match && e->args.size() == 2) {
            unsafe |= excludedValue(e->args[1]);
            if (unsafe)
                excludeBindings(e->args[0]);
        } else {
            for (const auto& arg : e->args) {
                bool input = excludedValue(arg);
                if (e->op != Op::Block || arg == e->args.back())
                    unsafe |= input;
            }
        }
        bool subject = unsafe;
        for (const auto& c : e->clauses) {
            if (subject)
                for (const auto& p : c.patterns)
                    excludeBindings(p);
            for (const auto& guard : c.guards)
                for (const auto& g : guard)
                    excludedValue(g);
            for (const auto& statement : c.body) {
                bool result = excludedValue(statement);
                if (statement == c.body.back())
                    unsafe |= result;
            }
        }
        for (const auto& merge : e->merges)
            if (std::ranges::any_of(merge.inputs, [&](const auto& input) {
                    return unavailable.contains(input.second);
                }))
                unavailable.insert(merge.binding);
        if (unsafe)
            excluded.insert(e->valueId);
        return unsafe;
    }

    void annotate(const Node& e, VariantAnnotation info) {
        if (e->valueId && info.source && !excluded.contains(e->valueId))
            annotations.emplace(e->valueId,
                                std::make_shared<const VariantAnnotation>(std::move(info)));
    }

    void project(const Node& pattern, const VariantAnnotation& test, size_t arm) {
        if (pattern->op == Op::Match) {
            for (const auto& arg : pattern->args)
                project(arg, test, arm);
            return;
        }
        const auto& alt = test.shape.alternatives[arm];
        if (!alt.tuple || pattern->op != Op::Tuple || pattern->args.size() != alt.fields.size() + 1)
            return;
        for (size_t i = 0; i < pattern->args.size(); ++i) {
            const auto& field = pattern->args[i];
            if ((!i && field->op == Op::Atom) || (field->op == Op::Var && field->text == "_"))
                continue;
            annotate(field, {VariantOp::Project, test.shape, test.source, arm, unsigned(i + 1)});
        }
    }

    void branch(const Node& e, const Node& subject, const Nodes& patterns) {
        if (patterns.empty() || !e->valueId || !subject->valueId || excluded.contains(e->valueId) ||
            excluded.contains(subject->valueId))
            return;
        auto shape = taggedShape(subject->type);
        if (!shape)
            return;
        VariantAnnotation test{VariantOp::Switch, std::move(*shape), subject->valueId};
        for (const auto& pattern : patterns) {
            if (!pattern->valueId || !pattern->type || pattern->origin || pattern->type->layout)
                return;
            VariantEdge edge{test.edges.size(),
                             pattern->valueId,
                             pattern->binding,
                             {},
                             meet(subject->type, pattern->type)};
            for (size_t i = 0; i < test.shape.alternatives.size(); ++i)
                if (meet(domain(test.shape.alternatives[i]), edge.narrowed)->kind != K::Bottom)
                    edge.alternatives.push_back(i);
            if (edge.alternatives.empty())
                return;
            test.edges.push_back(std::move(edge));
        }
        // Narrowing belongs only to a successful match on that edge. A
        // wildcard or a partial mismatch may leave several alternatives.
        for (const auto& edge : test.edges)
            if (edge.alternatives.size() == 1)
                project(patterns[edge.clause], test, edge.alternatives.front());
        annotate(e, std::move(test));
    }

    void element(const Node& e) {
        const auto& index = e->args.front();
        const auto& subject = e->args.back();
        if (index->op != Op::Int || !index->type || index->type->kind != K::Integer ||
            excluded.contains(subject->valueId))
            return;
        auto shape = taggedShape(subject->type);
        auto field = *lower(index->type);
        if (!shape || shape->alternatives.size() != 1 || field < 1 ||
            field > shape->alternatives.front().fields.size() + 1)
            return;
        annotate(e, {VariantOp::Project, std::move(*shape), subject->valueId, 0,
                     static_cast<unsigned>(field.get_ui())});
    }

    // Walk uses before their definitions so that a producer can see the
    // consumer's full union, including bindings exported by a case. Two
    // incompatible uses must never select a constructor identity by order.
    void consume(unsigned binding, const Ty& type) {
        if (!binding || unavailable.contains(binding) || !taggedShape(type))
            return;
        auto [it, fresh] = consumers.try_emplace(binding, type);
        if (fresh || !it->second || it->second == type)
            return;
        auto& prior = it->second;
        if (!prior->origins.possible.empty() || !type->origins.possible.empty() ||
            (prior->origins.selected && type->origins.selected &&
             !equal(prior->origins.selected, type->origins.selected)))
            prior.reset();
        else if (subtype(prior, type) && (!prior->origins.selected || type->origins.selected))
            prior = type;
        else if (!subtype(type, prior))
            prior.reset();
    }

    void sequence(const Nodes& nodes, const Ty& result = {}) {
        for (auto it = nodes.rbegin(); it != nodes.rend(); ++it)
            visit(*it, it == nodes.rbegin() ? result : Ty{});
    }

    void visit(const Node& e, const Ty& expected = {}) {
        if (e->erased) {
            for (const auto& arg : e->args)
                if (arg->preserveEvaluation)
                    visit(arg);
            return;
        }
        if (!e->type || e->stack || e->gc)
            return;
        auto type = e->type;
        const auto& context = expected ? expected : e->sourceConstraint;
        if (context &&
            (type->kind == K::Product || type->kind == K::Union || type->kind == K::Literal) &&
            subtype(type, context))
            type = context;
        if (e->op == Op::Var) {
            consume(e->binding, type);
            return;
        }
        for (const auto& merge : e->merges)
            if (auto it = consumers.find(merge.binding); it != consumers.end() && it->second)
                for (const auto& [_, input] : merge.inputs)
                    consume(input, it->second);
        if (e->op == Op::Block) {
            sequence(e->args, type);
            return;
        }
        if (e->op == Op::Match && e->args.size() == 2) {
            const auto& pattern = e->args.front();
            const auto& rhs = e->args.back();
            if (pattern->op == Op::Var) {
                auto use = consumers.find(pattern->binding);
                if (use != consumers.end() && use->second)
                    type = use->second;
            } else
                branch(e, rhs, {pattern});
            visit(rhs, type);
            return;
        }
        if (e->op == Op::Case && e->args.size() == 1) {
            Nodes patterns;
            for (const auto& c : e->clauses)
                if (c.patterns.size() == 1)
                    patterns.push_back(c.patterns.front());
            if (patterns.size() == e->clauses.size())
                branch(e, e->args.front(), patterns);
        }
        for (const auto& c : e->clauses)
            clause(c, e->op == Op::Case || e->op == Op::If ? type : Ty{});
        if (e->op == Op::Call && !e->target && e->text == "element" &&
            (e->module.empty() || e->module == "erlang") && e->args.size() == 2)
            element(e);
        if ((e->op == Op::Tuple || e->op == Op::Atom) && !excluded.contains(e->valueId) &&
            variantAlternative(e->type)) {
            if (auto shape = taggedShape(type))
                if (auto arm = select(*shape, e->type)) {
                    // The selected tuple supplies each field's own consumer
                    // domain, including nested constructor applications.
                    if (type->kind == K::Union)
                        type = type->args[*arm];
                    annotate(e, {VariantOp::Construct, std::move(*shape), e->valueId, arm});
                }
        }
        for (size_t i = 0; i < e->args.size(); ++i) {
            Ty input;
            if (e->op == Op::Call && e->target && e->target->sig && !e->target->external &&
                i < e->target->sig->inputs.size())
                input = e->target->sig->inputs[i];
            else if (e->op == Op::Tuple && type->kind == K::Product && i < type->args.size())
                input = type->args[i];
            visit(e->args[i], input);
        }
    }

    void clause(const Clause& c, const Ty& result) {
        sequence(c.body, result);
        for (const auto& guard : c.guards)
            sequence(guard);
    }

public:
    VariantAnnotations run(const Function& f) {
        if (!f.sig || f.erased() || f.external)
            return {};
        for (const auto& c : f.clauses) {
            for (const auto& guard : c.guards)
                for (const auto& e : guard)
                    excludedValue(e);
            for (const auto& e : c.body)
                excludedValue(e);
            clause(c, f.sig->output);
        }
        return std::move(annotations);
    }
};
} // namespace

VariantAnnotations analyzeVariants(const Function& function) {
    return Analysis{}.run(function);
}

std::string describeVariant(const VariantAnnotation& info) {
    std::ostringstream out;
    out << (info.op == VariantOp::Construct ? "Construct"
            : info.op == VariantOp::Switch  ? "SwitchVariant"
                                            : "Project")
        << " source=v" << info.source << " shape=[";
    for (size_t i = 0; i < info.shape.alternatives.size(); ++i) {
        const auto& alt = info.shape.alternatives[i];
        out << (i ? " | " : "") << (alt.tuple ? "tuple " : "atom ") << std::quoted(alt.tag);
        if (alt.tuple)
            out << "/" << alt.fields.size() + 1 << "(" << display(alt.fields) << ")";
    }
    out << "]";
    if (info.shape.origins.selected)
        out << " application=" << show(info.shape.origins.selected);
    for (const auto& head : info.shape.origins.possible)
        out << " possible=" << show(head);
    if (info.alternative)
        out << " alternative=" << *info.alternative;
    if (info.field)
        out << " field=" << info.field;
    for (const auto& edge : info.edges) {
        out << " edge[" << edge.clause << "]=v" << edge.pattern;
        if (edge.binding)
            out << ":b" << edge.binding;
        out << "[";
        for (size_t j = 0; j < edge.alternatives.size(); ++j)
            out << (j ? "," : "") << edge.alternatives[j];
        out << "](" << show(edge.narrowed) << ")";
    }
    auto line = out.str();
    // Quoted atom names can contain newlines and other control characters.
    // Keep one operation per line even inside displayed field types.
    std::string escaped;
    for (unsigned char c : line) {
        if (c < 32 || c == 127) {
            constexpr std::string_view hex = "0123456789abcdef";
            escaped += "\\x";
            escaped += hex[c >> 4];
            escaped += hex[c & 15];
        } else
            escaped += static_cast<char>(c);
    }
    return escaped;
}
} // namespace ebi
