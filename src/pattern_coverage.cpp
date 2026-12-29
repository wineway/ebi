#include "parameter_names.hpp"
#include "pattern_coverage.hpp"
#include "ebi/arrays.hpp"
#include "ebi/contracts.hpp"

#include <algorithm>

namespace ebi::coverage {
// Intersection and subtraction compare values, so they can strip a mode
// from a narrowed field. Recover its permissions from the original domain,
// ignoring only alternatives known to have matched successfully.
std::string failureCode(const Ty& input, const Ty& residual) {
    if (!input || residual->kind == K::Bottom || input->kind == K::Fun || input->kind == K::Pi)
        return {};
    if (modeType(input))
        return input->name == "local" ? "E_LOCAL_ESCAPE" : "E_RESOURCE_MATCH";
    if (arrayContainer(input) && input->name == "slice")
        return "E_SLICE_ESCAPE";
    if (input->kind == K::Name &&
        (resourceType(input) || (input->module == "ebi_mem" && input->name == "arena")))
        return "E_RESOURCE_MATCH";
    if (input->args.empty())
        return {};
    if (input != residual && residual->kind == K::Union) {
        for (const auto& row : residual->args)
            if (auto code = failureCode(input, row); !code.empty())
                return code;
        return {};
    }
    if (input->kind == K::List && residual->kind == K::Nil)
        return {};
    if (input->kind == K::List && residual->kind == K::Cons) {
        auto head = failureCode(input->args[0], residual->args[0]);
        return head.empty() ? failureCode(input, residual->args[1]) : head;
    }
    bool product = (input->kind == K::Product || input->kind == K::Cons) &&
                   input->kind == residual->kind && input->args.size() == residual->args.size();
    for (size_t i = 0; i < input->args.size(); ++i) {
        const auto& field = input->args[i];
        auto rest = product ? residual->args[i] : field;
        if (input->kind == K::Union && input != residual)
            rest = meet(field, residual);
        if (auto code = failureCode(field, rest); !code.empty())
            return code;
    }
    return {};
}

bool trackable(const Ty& type) {
    return !dependent(type) && !openPatternType(type) && failureCode(type, type).empty();
}

// A captured value stays fixed across clauses. Give each such name a
// separate column so that A and not A can cover a case on B without
// either of them proving anything about B alone.
std::set<std::string> captures(const Clauses& clauses, const Env& outer, const Node& subject,
                               bool anonymous) {
    std::set<std::string> names;
    auto collect = [&](const Node& x) {
        if (x->op != Op::Var || (subject && subject->text == x->text) || names.contains(x->text))
            return;
        auto it = outer.bindings.find(x->text);
        if (it == outer.bindings.end() || it->second.origin || it->second.erased)
            return;
        if (trackable(it->second.type))
            names.insert(x->text);
    };
    for (const auto& clause : clauses) {
        if (clause.guards.empty())
            continue;
        auto shadowed = anonymous ? parameterNames(clause.patterns) : std::set<std::string>{};
        for (const auto& guard : clause.guards)
            for (const auto& test : guard)
                walk(test, [&](const Node& x) {
                    if (!shadowed.contains(x->text))
                        collect(x);
                });
    }
    return names;
}

Ty projectInputs(const Ty& remaining, const Ty& domain) {
    if (remaining->kind == K::Union) {
        Types rows;
        for (const auto& row : remaining->args)
            rows.push_back(projectInputs(row, domain));
        return unionOf(rows);
    }
    if (remaining->kind != K::Product || remaining->args.size() < domain->args.size())
        return domain;
    auto fields = remaining->args;
    fields.resize(domain->args.size());
    return ty(K::Product, {}, std::move(fields));
}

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

namespace {
// Bound the number of product regions retained during a split. If a split
// is too large, keep the original input for coverage and proof checking.
constexpr size_t maxRegions = 64;

// Type inference joins alternatives for the body. Coverage instead keeps
// their correlations until each product has been subtracted separately.
struct GuardSplit {
    const Refine& refine;
    size_t budget{maxRegions * maxRegions};

    bool complete{true};

    void select(const Node& test, bool truth, Env path, Regions& out) {
        if (!budget || out.size() >= maxRegions) {
            complete = false;
            return;
        }
        --budget;
        const auto& op = test->text;
        const auto& args = test->args;
        if (test->op == Op::Unary && op == "not")
            return select(args.front(), !truth, std::move(path), out);
        if (test->op != Op::BinaryOp ||
            (op != "andalso" && op != "orelse" && op != "and" && op != "or" && op != "xor")) {
            if (!refine(test, path, truth))
                complete = false;
            else if (path.reachable)
                out.push_back(std::move(path));
            return;
        }

        for (bool left : {false, true}) {
            bool skip = (op == "andalso" && !left) || (op == "orelse" && left);
            if (skip && left != truth)
                continue;
            Regions prefix;
            select(args[0], left, path, prefix);
            for (auto& branch : prefix) {
                if (skip) {
                    if (out.size() >= maxRegions) {
                        complete = false;
                        return;
                    }
                    out.push_back(std::move(branch));
                    continue;
                }
                // Strict operators must also establish a normal result for
                // the right operand when the left determines the answer.
                for (bool right : {false, true}) {
                    bool result = op == "xor"                      ? left != right
                                  : op == "and" || op == "andalso" ? left && right
                                                                   : left || right;
                    if (result == truth)
                        select(args[1], right, branch, out);
                }
            }
        }
    }
};

// In a later pattern only a repeated name or a fully specified value
// guarantees equality. In particular two wildcards can match different values.
bool identical(const Node& a, const Node& b) {
    if (a->op != b->op)
        return false;
    switch (a->op) {
    case Op::Var:
        return a->text != "_" && a->text == b->text;
    case Op::Int:
    case Op::Atom:
    case Op::Float:
    case Op::String:
    case Op::Nil:
        return a->text == b->text;
    case Op::Tuple:
    case Op::Cons:
        return std::ranges::equal(a->args, b->args, identical);
    default:
        return false;
    }
}

bool members(const Ty& domain, Types& values) {
    if (domain->kind == K::Union)
        return std::ranges::all_of(domain->args, [&](const Ty& t) { return members(t, values); });
    if (singleton(domain)) {
        values.push_back(domain);
        return values.size() <= maxRegions;
    }
    if (domain->kind == K::Range) {
        auto lo = lower(domain), hi = upper(domain);
        if (lo && hi && *hi - *lo < maxRegions - values.size()) {
            for (mpz_class i = *lo; i <= *hi; ++i)
                values.push_back(integer(i));
            return true;
        }
    }
    return false;
}
} // namespace

Alternatives alternatives(const Nodes& tests, const Env& start, const Refine& refine) {
    GuardSplit split{refine};
    Regions pending{start};
    for (const auto& test : tests) {
        Regions next;
        for (auto& path : pending)
            split.select(test, true, std::move(path), next);
        pending = std::move(next);
    }
    return {std::move(pending), split.complete};
}

std::optional<Regions> equalities(const Nodes& patterns, const Env& outer, const Env& matched,
                                  const std::set<std::string>& captures) {
    std::set<std::string> seen, repeated;
    bool supported = true;
    for (const auto& pattern : patterns)
        walk(pattern, [&](const Node& p) {
            if (p->op == Op::Var && p->text != "_") {
                if (auto it = outer.bindings.find(p->text); it != outer.bindings.end()) {
                    if (it->second.origin || it->second.erased ||
                        (!captures.contains(p->text) && !singleton(it->second.type)))
                        supported = false;
                    repeated.insert(p->text);
                } else if (!seen.insert(p->text).second)
                    repeated.insert(p->text);
            } else if (p->op != Op::Var && p->op != Op::Tuple && p->op != Op::Cons &&
                       p->op != Op::Match && p->op != Op::Atom && p->op != Op::Int &&
                       p->op != Op::Nil)
                supported = false;
        });
    if (!supported || repeated.empty())
        return {};
    Regions rows{matched};
    for (const auto& name : repeated) {
        const auto& binding = matched.bindings.at(name);
        Types values;
        if (binding.origin || binding.erased || !members(binding.type, values) ||
            rows.size() * values.size() > maxRegions)
            return {};
        Regions next;
        for (const auto& row : rows)
            for (const auto& value : values) {
                next.push_back(row);
                next.back().bindings.at(name).type = value;
            }
        rows = std::move(next);
    }
    return rows;
}

// An unguarded equality can shadow a later row even when the domain is
// too large to enumerate, e.g. f(X,X) followed by f(7,7) or f(Y,Y).
bool subsumes(const Nodes& earlier, const Nodes& later, const Env& outer) {
    std::map<std::string, Node> seen;
    auto covers = [&](auto& self, const Node& a, const Node& b) -> bool {
        if (a->op == Op::Var) {
            if (a->text == "_")
                return true;
            if (outer.bindings.contains(a->text))
                return identical(a, b);
            auto [it, fresh] = seen.emplace(a->text, b);
            return fresh || identical(it->second, b);
        }
        if (a->op != b->op)
            return false;
        if (a->op == Op::Tuple || a->op == Op::Cons)
            return std::ranges::equal(
                a->args, b->args, [&](const Node& x, const Node& y) { return self(self, x, y); });
        return identical(a, b);
    };
    return std::ranges::equal(earlier, later,
                              [&](const Node& a, const Node& b) { return covers(covers, a, b); });
}
} // namespace ebi::coverage
