#include "sequence_plan.hpp"

#include "ebi/contracts.hpp"

#include <algorithm>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

namespace ebi::aot {
namespace {
// Use mathematical endpoints for the entire calculation. In particular,
// a product or prefix sum cannot wrap into an apparently valid interval.
struct Domain {
    mpz_class lo, hi;
    unsigned stride{};
    bool contains(const Domain& other) const { return lo <= other.lo && other.hi <= hi; }
};

bool number(const Ty& t, mpz_class& n) {
    return t && t->kind == K::Integer && t->args.empty() && t->module.empty() && !t->layout &&
           t->name.size() <= 40 && n.set_str(t->name, 10) == 0 && n.get_str() == t->name;
}

std::optional<Domain> domain(const Ty& t, unsigned wordBits) {
    if (!t || t->layout)
        return {};
    Domain d;
    if (t->kind == K::Integer && number(t, d.lo))
        d.hi = d.lo;
    else if (t->kind != K::Range || t->args.size() != 2 || !number(t->args[0], d.lo) ||
             !number(t->args[1], d.hi) || d.lo >= d.hi)
        return {};
    const bool sign = d.lo < 0;
    for (unsigned bits : {8, 16, 32, 64, 128}) {
        mpz_class limit = mpz_class(1) << (bits - sign);
        if (d.lo < -limit || d.hi >= limit)
            continue;
        // A named machine type cannot claim a different logical interval.
        if (t->kind == K::Range && (!t->module.empty() || !t->name.empty())) {
            const std::string prefix = sign ? "i" : "u";
            if (t->module != "ebi" || d.hi != limit - 1 || d.lo != (sign ? -limit : mpz_class(0)) ||
                (t->name != prefix + std::to_string(bits) &&
                 !(bits == wordBits && t->name == prefix + "size")))
                return {};
        }
        d.stride = bits / 8;
        return d;
    }
    return {};
}

bool plain(const RuntimeNode& n) {
    return !n->target && n->module.empty() && n->clauses.empty() && n->merges.empty() &&
           n->captures.empty() && !n->variant && !n->stack && !n->gc && !n->tail &&
           !n->maySuspend && (!n->binding || n->op == Op::Var);
}

bool variable(const RuntimeNode& n) {
    return n->op == Op::Var && plain(n) && n->args.empty() && !n->mayThrow && !n->fullExpression &&
           !n->text.empty() && ((n->text == "_") == !n->binding);
}

bool builtin(const RuntimeNode& n, std::string_view name) {
    const bool sum = name == "sum";
    return n->op == Op::Call && !n->target && n->module == (sum ? "ebi_vector" : "ebi_array") &&
           n->text == name && n->args.size() == (sum ? 1 : 2) && n->clauses.empty() &&
           n->captures.empty() && n->merges.empty() && !n->variant && !n->stack && !n->gc &&
           !n->binding && n->mayThrow && n->maySuspend && (sum || (!n->tail && !n->fullExpression));
}

bool container(const Ty& t, bool filtered = false) {
    return t && t->kind == K::Name && !t->layout && t->args.size() == 2 &&
           t->module == (filtered ? "ebi_vector" : "ebi") &&
           t->name == (filtered ? "filtered" : "array");
}

struct Site {
    RuntimeNode node;
    const RuntimeNodes* body{};
    size_t index{};
    bool pattern{};
};

struct Binding {
    const RuntimeExpr* first{};
    size_t count{};
};

struct Uses {
    std::unordered_map<unsigned, Binding> bindings;
    std::unordered_set<const RuntimeExpr*> arrayInputs;
    std::vector<Site> sums;
    bool valid{true};

    // Count references even inside patterns, guards, captures and joins.
    // Record statement positions so that finding both producers costs at
    // most two predecessor lookups for each sum.
    Uses(const RuntimeFunction& fn, auto firstVisit) {
        std::vector<Site> pending;
        auto push = [&](const RuntimeNodes& nodes, bool body = false, bool pattern = false) {
            for (size_t i = nodes.size(); i > 0; --i)
                pending.push_back({nodes[i - 1], body ? &nodes : nullptr, i - 1, pattern});
        };
        auto clauses = [&](const RuntimeClauses& rows) {
            for (const auto& row : std::views::reverse(rows)) {
                push(row.body, true);
                for (const auto& guard : std::views::reverse(row.guards))
                    push(guard);
                push(row.patterns, false, true);
            }
        };
        // A variable used as the data operand must agree with the declared
        // container, even when a stale expression carries a plausible type.
        for (const auto& row : fn.clauses) {
            if (row.patterns.size() != fn.inputs.size()) {
                valid = false;
                break;
            }
            for (size_t i = 0; i < row.patterns.size(); ++i) {
                const auto& p = row.patterns[i];
                if (p && container(p->type)) {
                    if (!equal(p->type, fn.inputs[i]))
                        valid = false;
                    arrayInputs.insert(p.get());
                }
            }
        }
        clauses(fn.clauses);
        std::unordered_set<unsigned> ids;
        while (!pending.empty()) {
            const auto here = pending.back();
            pending.pop_back();
            const auto& n = here.node;
            if (!n || !firstVisit(n.get()) || !n->valueId || !ids.insert(n->valueId).second) {
                valid = false;
                continue;
            }
            if (n->binding) {
                auto& use = bindings[n->binding];
                if (!use.count++ && here.pattern && variable(n))
                    use.first = n.get();
            }
            for (auto id : n->captures)
                ++bindings[id].count;
            for (const auto& merge : n->merges) {
                ++bindings[merge.binding].count;
                for (const auto& [_, input] : merge.inputs)
                    ++bindings[input].count;
            }
            if (builtin(n, "sum"))
                sums.push_back(here);
            clauses(n->clauses);
            if (n->op == Op::Match && n->args.size() == 2) {
                pending.push_back({n->args[1], here.body, here.index});
                pending.push_back({n->args[0], nullptr, 0, true});
            } else
                push(n->args, n->op == Op::Block);
        }
    }

    RuntimeNode producer(const RuntimeNode& input, Site& site, std::string_view name) const {
        if (builtin(input, name))
            return input;
        if (!site.body || !site.index || !variable(input) || !input->binding)
            return {};
        const auto& match = site.body->at(--site.index);
        if (match->op != Op::Match || !plain(match) || match->args.size() != 2 ||
            match->text != "=" || !match->mayThrow || !match->fullExpression)
            return {};
        const auto& lhs = match->args[0];
        const auto& rhs = match->args[1];
        const auto& use = bindings.at(input->binding);
        if (use.first != lhs.get() || use.count != 2 || !variable(lhs) ||
            lhs->binding != input->binding || lhs->text != input->text || !builtin(rhs, name) ||
            !equal(input->type, rhs->type) || !equal(lhs->type, rhs->type) ||
            !equal(match->type, rhs->type))
            return {};
        return rhs;
    }
};

bool exact(std::string_view op, const Domain& a, const Domain& b, const Domain& result) {
    if (op == "+")
        return result.lo == a.lo + b.lo && result.hi == a.hi + b.hi;
    if (op == "-")
        return result.lo == a.lo - b.hi && result.hi == a.hi - b.lo;
    if (op == "*") {
        auto [lo, hi] =
            std::minmax<mpz_class>({a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi});
        return result.lo == lo && result.hi == hi;
    }
    return false;
}

// Erasure conservatively sets mayThrow on every operator and lambda, and
// maySuspend on every call. Recheck each claimed interval down to the actual
// parameter or literal. A pure annotation cannot make an unchecked call safe.
std::optional<Domain> arithmetic(const RuntimeNode& expression, const RuntimeNode& parameter,
                                 unsigned bits, bool full) {
    auto result = domain(expression->type, bits);
    if (!result)
        return {};
    std::vector<std::pair<RuntimeNode, Domain>> pending{{expression, *result}};
    while (!pending.empty()) {
        auto [e, bounds] = std::move(pending.back());
        pending.pop_back();
        if (!plain(e) || e->fullExpression != (full && e == expression))
            return {};
        if (e->op == Op::Var && e->args.empty() && !e->mayThrow && e->binding &&
            e->binding == parameter->binding && e->text == parameter->text &&
            equal(e->type, parameter->type))
            continue;
        if (e->op == Op::Int && e->args.empty() && !e->mayThrow && e->type->kind == K::Integer &&
            e->text == e->type->name)
            continue;
        if (e->op != Op::BinaryOp || !e->mayThrow || e->args.size() != 2)
            return {};
        auto a = domain(e->args[0]->type, bits);
        auto b = domain(e->args[1]->type, bits);
        if (!a || !b || !exact(e->text, *a, *b, bounds))
            return {};
        pending.emplace_back(e->args[0], std::move(*a));
        pending.emplace_back(e->args[1], std::move(*b));
    }
    return result;
}

bool predicate(const RuntimeNode& expr, const RuntimeNode& parameter, unsigned bits,
               const Ty& output) {
    if (!plain(expr) || !expr->fullExpression)
        return false;
    if (expr->op == Op::Atom && (expr->text == "true" || expr->text == "false"))
        return expr->args.empty() && !expr->mayThrow && equal(expr->type, atom(expr->text)) &&
               (equal(output, expr->type) || equal(output, boolean()));
    const auto& op = expr->text;
    return expr->op == Op::BinaryOp && expr->args.size() == 2 && expr->mayThrow &&
           (op == ">" || op == "<" || op == ">=" || op == "=<" || op == "==" || op == "/=" ||
            op == "=:=" || op == "=/=") &&
           equal(expr->type, boolean()) && equal(output, boolean()) &&
           arithmetic(expr->args[0], parameter, bits, false) &&
           arithmetic(expr->args[1], parameter, bits, false);
}

bool valueParameter(const ParameterContract& parameter, const Ty& type) {
    return parameter.permission == Permission::Value && !parameter.explicitMode &&
           !parameter.local && !parameter.once && equal(parameter.type, type);
}

bool valueContract(const RuntimeFunction& fn) {
    if (!fn.contract || fn.inputs.size() != 1 || fn.tupleExpansion != TupleExpansion::None)
        return false;
    const auto& c = *fn.contract;
    return c.inputs.size() == 1 && valueParameter(c.inputs.front(), fn.inputs.front()) &&
           valueParameter(c.output, fn.output) && c.events.empty() && c.cleanups.empty() &&
           c.argumentCleanups.empty() && c.boundCleanups.empty() && c.pendingCleanups.empty() &&
           c.resultSources.empty() && c.initializedCalls.empty() && !c.update && !c.directForward &&
           c.forwardDrops.empty() && !c.validateResult;
}

class Analysis {
    const unsigned bits;
    std::map<std::pair<std::string, Key>, const RuntimeFunction*> definitions;
    std::unordered_map<const RuntimeFunction*, Uses> summaries;
    std::unordered_map<const RuntimeFunction*, bool> safe;

    const RuntimeFunction* resolve(const std::string& owner, const RuntimeNode& node) const {
        if (!node->target || node->target->external)
            return nullptr;
        const auto& target = *node->target;
        if (target.module != (node->module.empty() ? owner : node->module))
            return nullptr;
        const auto it = definitions.find({target.module, target.key});
        if (it == definitions.end())
            return nullptr;
        const auto* fn = it->second;
        if (!fn || fn->checkedExport != target.checked || fn->sourceKey.first != node->text ||
            fn->sourceKey != fn->key ||
            (!node->module.empty() && !fn->exported && !fn->checkedExport))
            return nullptr;
        return fn;
    }

    bool body(const Uses& uses, const RuntimeClauses& rows, const Ty& input, const Ty& output,
              bool filter) const {
        if (!uses.valid || rows.size() != 1)
            return false;
        const auto& row = rows.front();
        if (row.patterns.size() != 1 || !row.guards.empty() || row.body.size() != 1)
            return false;
        const auto& p = row.patterns.front();
        if (!variable(p) || !equal(p->type, input) ||
            (p->binding && uses.bindings.at(p->binding).first != p.get()))
            return false;
        const auto& expr = row.body.front();
        if (filter)
            return predicate(expr, p, bits, output);
        auto declared = domain(output, bits);
        auto proven = arithmetic(expr, p, bits, true);
        return declared && proven && declared->contains(*proven);
    }

    bool callback(const std::string& owner, const Uses& uses, const RuntimeNode& n,
                  const Domain& item, bool filter) {
        if (!n->type || n->type->kind != K::Fun || n->type->args.size() != 2 || n->type->layout ||
            !n->type->name.empty() || !n->type->module.empty() || n->stack || n->gc || n->tail ||
            n->fullExpression || n->maySuspend || n->binding || n->variant ||
            !n->captures.empty() || !n->merges.empty())
            return false;
        const auto& input = n->type->args.front();
        const auto& output = n->type->args.back();
        auto formal = domain(input, bits);
        if (!formal || !formal->contains(item))
            return false;
        if (n->op == Op::Lambda)
            return n->args.empty() && n->module.empty() && n->text.empty() && !n->target &&
                   n->mayThrow && body(uses, n->clauses, input, output, filter);
        if (n->op != Op::Ref || n->args.size() != 1 || n->mayThrow || !n->clauses.empty())
            return false;
        const auto& arity = n->args.front();
        if (!plain(arity) || arity->op != Op::Int || arity->text != "1" || arity->type ||
            arity->mayThrow || arity->fullExpression || !arity->args.empty())
            return false;
        const auto* fn = resolve(owner, n);
        if (!fn || fn->key.second != 1 || fn->inputs.size() != 1 ||
            !equal(input, fn->inputs.front()) || !equal(output, fn->output))
            return false;
        // Map and filter have disjoint codomains. A named definition can
        // only be used in one role, regardless of the number of its callers.
        if (filter == domain(output, bits).has_value())
            return false;
        auto [it, fresh] = safe.try_emplace(fn);
        if (fresh)
            it->second =
                valueContract(*fn) && body(summaries.at(fn), fn->clauses, input, output, filter);
        return it->second;
    }

    bool data(const std::string& owner, const Uses& uses, const RuntimeNode& n) const {
        if (variable(n) && n->binding) {
            const auto* first = uses.bindings.at(n->binding).first;
            return first && first != n.get() && first->text == n->text &&
                   equal(first->type, n->type);
        }
        // The input is evaluated once, before any callback. A producing
        // call may itself have effects. It is never removed or duplicated.
        if (n->op != Op::Call)
            return false;
        if (n->target) {
            const auto* fn = resolve(owner, n);
            return fn && fn->inputs.size() == n->args.size() && equal(fn->output, n->type);
        }
        return n->module == "ebi_array" && ((n->text == "fill" && n->args.size() == 2) ||
                                            (n->text == "from_tuple" && n->args.size() == 1));
    }

    bool eligible(const std::string& owner, const RuntimeFunction& fn, const Uses& uses,
                  const SequenceChain& chain) {
        const auto& [map, filter, sum] = chain;
        const auto& input = map->args[1];
        if (!container(input->type) || !container(map->type) || !container(filter->type, true) ||
            !data(owner, uses, input))
            return false;
        const auto& source = input->type->args;
        const auto& mapped = map->type->args;
        const auto& kept = filter->type->args;
        mpz_class count;
        if (!number(source[0], count)) {
            // For varying lengths require the original indexed parameter.
            // Staging can handle other expressions with a checked extent.
            auto bound = nativeSequenceBound(source[0], fn, bits);
            if (!bound || !input->binding ||
                !uses.arrayInputs.contains(uses.bindings.at(input->binding).first))
                return false;
            count = bound->capacity;
        }
        auto from = domain(source[1], bits);
        auto to = domain(mapped[1], bits);
        if (!from || !to || count < 0 ||
            count * std::max(from->stride, to->stride) >= (mpz_class(1) << bits) ||
            !equal(source[0], mapped[0]) || !equal(mapped[0], kept[0]) ||
            !equal(mapped[1], kept[1]))
            return false;
        // The empty prefix and every partial selection must fit the exact
        // mathematical reduction type, including a strictly negative input.
        const auto reduced =
            range(std::min(mpz_class(0), to->lo) * count, std::max(mpz_class(0), to->hi) * count);
        return domain(sum->type, bits) && equal(reduced, sum->type) &&
               callback(owner, uses, map->args[0], *from, false) &&
               equal(map->args[0]->type->args.back(), mapped[1]) &&
               callback(owner, uses, filter->args[0], *to, true);
    }

public:
    explicit Analysis(const RuntimeProgram& program) : bits(program.wordBits) {
        // The emitter indexes plans by node address. A node shared by two
        // functions would otherwise be deferred at both uses.
        std::unordered_map<const RuntimeExpr*, const RuntimeFunction*> seen;
        for (const auto& module : program.modules)
            for (const auto& fn : module.functions) {
                auto [it, unique] = definitions.emplace(std::pair{module.name, fn.key}, &fn);
                if (!unique)
                    it->second = nullptr;
                auto firstVisit = [&](const RuntimeExpr* n) {
                    auto [pos, fresh] = seen.emplace(n, &fn);
                    if (!fresh && pos->second != &fn)
                        summaries.at(pos->second).valid = false;
                    return fresh;
                };
                summaries.emplace(&fn, Uses(fn, firstVisit));
            }
    }

    void collect(const std::string& owner, const RuntimeFunction& fn,
                 std::vector<SequenceChain>& out) {
        const auto& uses = summaries.at(&fn);
        if (!uses.valid || definitions.at({owner, fn.key}) != &fn)
            return;
        for (auto site : uses.sums) {
            const auto& sum = site.node;
            auto filter = uses.producer(sum->args[0], site, "filter");
            if (!filter)
                continue;
            auto map = uses.producer(filter->args[1], site, "map");
            if (map && eligible(owner, fn, uses, {map, filter, sum}))
                out.push_back({map, filter, sum});
        }
    }
};
} // namespace

std::optional<SequenceBound> nativeSequenceBound(const Ty& length, const RuntimeFunction& fn,
                                                 unsigned wordBits) {
    auto bound = sequenceBound(length, fn.inputs, wordBits);
    if (!bound || !fn.contract || fn.contract->inputs.size() != fn.inputs.size())
        return {};
    // This profile uses explicit, retained operands only. Never take a
    // scalar bound from an erased argument or a stale implicit signature.
    for (size_t i = 0; i < fn.inputs.size(); ++i)
        if (!fn.inputs[i] || !equal(fn.inputs[i], fn.contract->inputs[i].type))
            return {};
    const auto& witness = fn.contract->inputs[bound->parameter];
    if (witness.permission != Permission::Value || witness.explicitMode || witness.once ||
        witness.local || !domain(witness.type->args[1], wordBits))
        return {};
    return bound;
}

std::vector<SequenceChain> sequenceChains(const RuntimeProgram& program) {
    if (program.wordBits != 32 && program.wordBits != 64)
        return {};
    Analysis analysis(program);
    std::vector<SequenceChain> result;
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            analysis.collect(module.name, fn, result);
    return result;
}
} // namespace ebi::aot
