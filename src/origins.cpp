#include "ebi/checker.hpp"
#include "ebi/numbers.hpp"
#include "map_types.hpp"

#include <algorithm>
#include <charconv>
#include <ranges>
#include <set>

namespace ebi {
namespace {
Ty hintOf(const Node& x) {
    return x->origin && x->origin->hint ? x->origin->hint : x->type;
}
// A common expression at a join needs identical bindings and operations.
// Two occurrences of a call may return different values, even if their
// source text and inferred return domains happen to agree.
bool sameField(const Node& a, const Node& b) {
    if (a == b)
        return true;
    if (a->op != b->op || a->text != b->text || !equal(a->type, b->type))
        return false;
    switch (a->op) {
    case Op::Var:
        return a->binding && a->binding == b->binding;
    case Op::Atom:
    case Op::Int:
    case Op::Nil:
    case Op::String:
        return true;
    case Op::BinaryOp:
        if (a->text != "+" && a->text != "-" && a->text != "*" && a->text != "++")
            return false;
        [[fallthrough]];
    case Op::Tuple:
    case Op::Cons:
        return std::ranges::equal(a->args, b->args, sameField);
    default:
        return false;
    }
}
Node guardedField(const Node& field, const Env& env) {
    auto domain = field->type;
    if (!domain)
        return field;
    if (field->origin) {
        auto it = env.refinements.find(field->origin->key());
        if (it != env.refinements.end())
            domain = meet(domain, it->second);
    }
    if (field->op == Op::Var && field->binding) {
        if (auto binding = env.operand(field))
            domain = meet(domain, binding->type);
    }
    if (domain == field->type)
        return field;
    // The guard changes only this proof's view of the original evaluation.
    auto view = std::make_shared<Expr>(*field);
    view->type = std::move(domain);
    return view;
}
bool aggregateType(const Ty& t) {
    switch (t->kind) {
    case K::Product:
    case K::Cons:
    case K::Map:
    case K::List:
    case K::Vector:
    case K::Nil:
        return true;
    case K::Union:
        return std::ranges::any_of(t->args, aggregateType);
    default:
        return false;
    }
}
bool armSource(const Node& x) {
    return x && (x->op == Op::Var || x->op == Op::Case || x->op == Op::If);
}
struct MapLookup {
    Node member;
    bool closed{};
    Nodes replacements;
    Node unique() const { return replacements.empty() ? member : Node{}; }
};
MapLookup knownMapField(const Node& source, const Ty& key, unsigned binding = 0) {
    if (!source || source->op != Op::Map || !key)
        return {};
    bool literal = key->kind == K::Literal || key->kind == K::Integer;
    if (!literal && !binding)
        return {};
    MapLookup result{{}, true};
    for (auto& field : source->args) {
        if (field->op != Op::Field) {
            result.closed = false;
        } else if ((literal && equal(field->args[0]->type, key)) ||
                   (binding && field->args[0]->op == Op::Var && field->args[0]->binding == binding)) {
            result.member = field->args[1];
            result.replacements.clear();
        } else if (mapKeysOverlap(field->args[0]->type, key)) {
            // A computed key can replace any earlier overlapping field.
            result.replacements.push_back(field->args[1]);
        }
    }
    return result;
}
// A forwarding summary denotes actual arguments and literal projections
// only. Never infer the callee body again or evaluate another invocation.
Node routedArgument(const Node& call, const Origin& route, auto select) {
    if (!route || !route->valueId || route->valueId > call->args.size())
        return {};
    auto value = call->args[route->valueId - 1];
    for (auto& field : route->path) {
        size_t index;
        if (field == "head" || field == "tail")
            index = field == "head" ? 0 : 1;
        else {
            auto end = field.data() + field.size();
            auto [last, error] = std::from_chars(field.data(), end, index);
            if (error != std::errc{} || last != end)
                return {};
        }
        value = select(value, index);
        if (!value)
            return {};
    }
    return value;
}
Origin from(const Node& x, const Loc& loc, const Ty& hint) {
    return std::make_shared<const ValueOrigin>(x->valueId, loc, hint);
}
Origin resultSource(const Clauses& clauses) {
    for (auto& clause : clauses)
        if (!clause.body.empty() && clause.body.back()->origin)
            return clause.body.back()->origin;
    return {};
}
Ty fieldHint(const Ty& type, const std::string& field) {
    if (!type || field.empty())
        return {};
    if (type->kind == K::Union) {
        Types alternatives;
        for (auto& branch : type->args)
            if (auto hint = fieldHint(branch, field))
                alternatives.push_back(hint);
        return alternatives.empty() ? Ty{} : unionOf(alternatives);
    }
    if (type->kind == K::List && (field == "head" || field == "tail"))
        return field == "head" ? type->args[0] : type;
    if (type->kind == K::Cons && (field == "head" || field == "tail"))
        return type->args[field == "head" ? 0 : 1];
    if (type->kind == K::Product) {
        size_t i;
        auto end = field.data() + field.size();
        auto [last, error] = std::from_chars(field.data(), end, i);
        if (error == std::errc{} && last == end && i < type->args.size())
            return type->args[i];
    }
    return {};
}
} // namespace

// Use only already-checked source nodes. Resolving a projection must never
// infer a second call, or capture a later binding with the same spelling.
Node Checker::aggregateSource(const Node& expr, const Env& env) const {
    if (!expr)
        return {};
    switch (expr->op) {
    case Op::Tuple:
    case Op::Cons:
    case Op::Nil:
    case Op::Map:
        return expr;
    case Op::Case:
    case Op::If:
        return aggregateArms.contains(expr) ? expr : Node{};
    case Op::Var: {
        auto binding = env.operand(expr);
        if (!expr->binding || !binding)
            return {};
        return aggregateJoins.contains(expr->binding) ? expr : binding->aggregate;
    }
    case Op::Block:
    case Op::Match:
        return aggregateSource(expr->args.back(), env);
    case Op::Call:
        if (auto it = forwardedResults.find(expr->target); it != forwardedResults.end()) {
            auto& route = it->second;
            if (!route->valueId && expr->type && expr->type->kind == K::Product)
                return expr;
            auto value = routedArgument(expr, route, [&](const Node& x, size_t index) {
                return commonField(aggregateSource(x, env), index, env);
            });
            return aggregateSource(value, env);
        }
        if (auto field = tupleProjection(expr, env))
            return aggregateSource(field, env);
        break;
    default:
        break;
    }
    return {};
}

Node Checker::commonField(const Node& tuple, size_t index, const Env& env) const {
    if (!tuple)
        return {};
    if (tuple->op == Op::Tuple || tuple->op == Op::Cons)
        return index < tuple->args.size() ? guardedField(tuple->args[index], env) : Node{};
    if (tuple->op == Op::Call) {
        auto& fields = forwardedResults.at(tuple->target)->fields;
        auto entry = fields.find(std::to_string(index));
        if (entry == fields.end())
            return {};
        auto value = routedArgument(tuple, entry->second, [&](const Node& x, size_t i) {
            return commonField(aggregateSource(x, env), i, env);
        });
        return value ? guardedField(value, env) : Node{};
    }
    if (!armSource(tuple))
        return {};
    auto& arms = tuple->op == Op::Var ? aggregateJoins.at(tuple->binding) : aggregateArms.at(tuple);
    Node first;
    for (auto& arm : arms) {
        auto t = aggregateSource(arm.source, *arm.scope);
        if (!t || (t->op != Op::Tuple && t->op != Op::Cons) || t->args.size() <= index)
            return {};
        auto& member = t->args[index];
        if (first && !sameField(first, member))
            return {};
        first = member;
    }
    return first ? guardedField(first, env) : Node{};
}

Node Checker::tupleProjection(const Node& expr, const Env& env) const {
    if (expr->op != Op::Call || expr->target || (!expr->module.empty() && expr->module != "erlang"))
        return {};
    if (expr->args.size() == 1 && (expr->text == "hd" || expr->text == "tl"))
        return commonField(aggregateSource(expr->args[0], env), expr->text == "hd" ? 0 : 1, env);
    if (expr->args.size() != 2 || (expr->text != "element" && expr->text != "map_get"))
        return {};
    auto& index = expr->args[0]->type;
    if (expr->text == "map_get") {
        auto field = knownMapField(aggregateSource(expr->args[1], env), index).unique();
        return field ? guardedField(field, env) : Node{};
    }
    if (!index || index->kind != K::Integer)
        return {};
    auto source = aggregateSource(expr->args[1], env);
    auto i = *lower(index);
    if (i < 1 || !i.fits_ulong_p())
        return {};
    return commonField(source, i.get_ui() - 1, env);
}

void Checker::rememberAggregate(const Node& pattern, const Node& source, Env& env) {
    if (!source)
        return;
    if (pattern->op == Op::Match) {
        for (auto& part : pattern->args)
            rememberAggregate(part, source, env);
        return;
    }
    auto aggregate = aggregateSource(source, env);
    if ((pattern->op == Op::Tuple || pattern->op == Op::Cons) && aggregate) {
        for (size_t i = 0; i < pattern->args.size(); ++i)
            rememberAggregate(pattern->args[i], commonField(aggregate, i, env), env);
    } else if (pattern->op == Op::Map && aggregate) {
        for (auto& field : pattern->args) {
            auto found = knownMapField(aggregate, field->args[0]->type);
            rememberAggregate(field->args[1], found.unique(), env);
        }
    } else if (pattern->op == Op::Var && pattern->binding) {
        auto& b = env.bindings.at(pattern->text);
        b.aggregate = aggregate;
        rememberValue(b, source, env);
    }
}

Ty Checker::mapMember(const Ty& input, const Ty& matched, const Node& key,
                      const Node& source, const Env& env) const {
    auto k = key->type;
    auto value = mapValueType(matched, k);
    bool literal = !mapKey(k).empty();
    if (!literal && key->op == Op::Var && key->binding) {
        // Only the same evaluated key establishes a definite write.
        // All subsequent overlapping writes remain possible.
        auto field = knownMapField(aggregateSource(source, env), k, key->binding);
        if (field.member) {
            Types values{field.member->type};
            for (auto& later : field.replacements)
                values.push_back(later->type);
            auto written = unionOf(std::move(values));
            if (subtype(written, value))
                value = written;
        }
    }
    // A successful pattern can narrow the value domain. It cannot certify
    // a native record layout missing from one of the incoming alternatives.
    if (!hasNativeRecord(value))
        return value;
    if (!literal)
        return ty(K::Any);
    auto map = base(source && source->type ? source->type : input);
    if (map->kind == K::Map && std::ranges::any_of(map->args, [&](const Ty& field) {
            return equal(field->args[0], k);
        }))
        return value;
    return requiredMapField(map, k) ? value : ty(K::Any);
}

// All operands have already been checked in evaluation order. Walk back
// over the writes to distinguish repeated uses of one binding from two
// independent keys of the same type. A throwing operand still stops the
// constructor, even when a later write would have replaced its value.
Ty Checker::mapResult(const Node& expr, const Env& env, bool hints) const {
    auto typeOf = [&](const Node& x) { return hints ? hintOf(x) : x->type; };
    std::set<unsigned> replaced;
    Types writes;
    Ty source;
    for (auto map = expr; map;) {
        Node input;
        for (auto& field : std::views::reverse(map->args)) {
            if (field->op != Op::Field) {
                input = field;
                break;
            }
            const auto& key = field->args[0];
            auto value = typeOf(field->args[1]);
            if (key->type->kind == K::Bottom || value->kind == K::Bottom)
                return ty(K::Bottom);
            if (key->op == Op::Var && key->binding && !replaced.insert(key->binding).second)
                continue;
            writes.push_back(withArgs(field->type, {key->type, value}));
        }
        if (!input)
            break;
        // Look through an update only while the original constructor
        // still describes the complete input, without any refinement.
        auto prior = replaced.empty() ? Node{} : aggregateSource(input, env);
        if (!prior || prior->op != Op::Map || typeOf(prior) != typeOf(input)) {
            source = typeOf(input);
            break;
        }
        map = prior;
    }
    std::ranges::reverse(writes);
    return mapWithFields(source, writes);
}

Node Checker::tupleField(const Node& expr, size_t index, const Ty& field, const Env& env) {
    if (auto known = commonField(aggregateSource(expr, env), index, env))
        return known;
    // No constructor is visible (e.g. an input parameter). A typed field may
    // still supply a proven singleton or range. This is a proof site only:
    // no projection is emitted and no new evaluation identity is allocated.
    auto selector = node(Op::Int, expr->loc, std::to_string(index + 1));
    selector->type = integer(index + 1);
    auto projection = node(Op::Call, expr->loc, "element", {selector, expr});
    projection->module = "erlang";
    projection->valueId = expr->valueId;
    projection->type = field;
    projection->origin = project(expr->origin, std::to_string(index));
    return projection;
}

// An aggregate kept across a control-flow join must satisfy the requested type
// on every returning arm, with just the evidence available on that path.
// Share each arm's scope between the result and any newly bound variables.
void Checker::rememberAggregates(const Node& control, const Ty& expected,
                                 const std::vector<size_t>& returning, const Env& outer,
                                 std::vector<Env>& exits) {
    if (control->op != Op::Case && control->op != Op::If)
        return;
    std::vector<std::shared_ptr<const Env>> scopes(exits.size());
    auto scope = [&](size_t i) {
        if (!scopes[i])
            scopes[i] = std::make_shared<const Env>(exits[i]);
        return scopes[i];
    };
    if (std::ranges::any_of(returning, [&](size_t i) {
            auto& result = control->clauses[i].body.back()->type;
            return aggregateType(result) || (scopedMatch(control) && subtype(result, natural()));
        })) {
        auto& arms = aggregateArms[control];
        for (size_t i = 0; i < returning.size(); ++i)
            arms.push_back({control->clauses[returning[i]].body.back(), scope(i)});
        if (expected)
            checkedAggregates[control] = expected;
    }
    for (auto& [name, out] : outer.bindings) {
        if (out.aggregate || !aggregateType(out.type))
            continue;
        bool known = std::ranges::all_of(exits, [&](const Env& branch) {
            auto it = branch.bindings.find(name);
            return it != branch.bindings.end() && it->second.id != out.id && it->second.aggregate;
        });
        if (!known)
            continue;
        auto& arms = aggregateJoins[out.id];
        for (size_t i = 0; i < exits.size(); ++i)
            arms.push_back({exits[i].bindings.at(name).aggregate, scope(i)});
    }
}

bool Checker::requireAggregateArms(const Node& expr, const Ty& expected, const Env& env) {
    auto source = aggregateSource(expr, env);
    if (!armSource(source))
        return false;
    if (auto it = checkedAggregates.find(source);
        it != checkedAggregates.end() && equal(it->second, expected))
        return true;
    auto& arms =
        source->op == Op::Var ? aggregateJoins.at(source->binding) : aggregateArms.at(source);
    for (auto& arm : arms) {
        auto scope = *arm.scope;
        // The use can be guarded after the join. Its facts hold on every
        // incoming path, while each arm's own facts remain private to it.
        // Only narrow variables whose binding survived the join unchanged.
        for (auto& fact : env.facts)
            if (std::ranges::find(scope.facts, fact) == scope.facts.end())
                scope.facts.push_back(fact);
        for (auto& [key, domain] : env.refinements)
            if (auto [it, added] = scope.refinements.emplace(key, domain); !added)
                it->second = meet(it->second, domain);
        for (auto& [name, binding] : scope.bindings)
            if (auto it = env.bindings.find(name);
                it != env.bindings.end() && binding.id == it->second.id)
                binding.type = meet(binding.type, it->second.type);
        require(arm.source, arm.source->type, expected, scope);
    }
    return true;
}

// The length of a vector and the shape of a map give no bounds on their
// members. Check each visible constructor, or use only the domain guaranteed
// by a previously checked input. A synthetic site never evaluates a member.
bool Checker::requireContainer(const Node& expr, const Ty& actual, const Ty& expected, Env& env,
                               IndexCheck indexCheck) {
    auto indexed = [](const Ty& t) {
        return contains(t, K::Fin) || contains(t, K::Nat) || contains(t, K::Index) || contains(t, K::Val) ||
               contains(t, K::Vector);
    };
    auto unknown = [&](const Ty& need) {
        if (expr->origin)
            missingEvidence(expr, need);
        fail(expr->loc, "E_INDEX_EVIDENCE: cannot establish element type " + show(need) + " from " +
                            show(actual));
    };
    auto typed = [&](const Ty& given, const Ty& need) {
        if (equal(given, need) || given->kind == K::Bottom)
            return;
        auto site = node(Op::Field, expr->loc);
        site->valueId = expr->valueId;
        site->type = given;
        if (given->kind == K::Fin && need->kind == K::Fin) {
            obligation(site, env, "<=", given->args[0], need->args[0], IndexCheck::Standalone);
            return;
        }
        if (need->kind == K::Fin && !upper(given) && !valueOf(site, env))
            unknown(need);
        require(site, given, need, env, false, IndexCheck::Standalone);
    };
    auto check = [&](const Node& x, const Ty& need) {
        auto field = guardedField(x, env);
        require(field, field->type, need, env, false, IndexCheck::Standalone);
    };
    if (expected->kind == K::List || expected->kind == K::Vector) {
        auto& item = expected->args.back();
        if (!indexed(item))
            return false;
        if (!subtype(actual, list(ty(K::Any))))
            unknown(expected);
        if (expected->kind == K::Vector) {
            Subst unused;
            // A projected field can have a private witness at the enclosing
            // value ID. Preserve the caller's proof scope for its length.
            indices(expected, actual, expr, unused, env, false, indexCheck);
        }
        auto source = aggregateSource(expr, env);
        if (source && source->op == Op::Cons) {
            // A list tail can be an alias or a branch result with its own
            // path facts. Check the length once, on the entire vector.
            while (source->op == Op::Cons) {
                check(source->args[0], item);
                source = source->args[1];
            }
            if (source->op != Op::Nil)
                check(source, list(item));
        } else {
            auto rest = actual;
            while (rest->kind == K::Cons) {
                typed(rest->args[0], item);
                rest = rest->args[1];
            }
            if (rest->kind != K::Nil)
                typed(itemType(rest), item);
        }
        return true;
    }
    if (expected->kind != K::Map || !indexed(expected))
        return false;
    if (actual->kind != K::Map)
        unknown(expected);
    auto source = aggregateSource(expr, env);
    for (auto& wanted : expected->args) {
        auto& key = wanted->args[0];
        auto& need = wanted->args[1];
        auto found = std::ranges::find_if(
            actual->args, [&](const Ty& field) { return equal(field->args[0], key); });
        if (wanted->name == ":=" && (found == actual->args.end() || (*found)->name != ":="))
            unknown(expected);
        if (!indexed(need)) {
            if (!subtype(mapValueType(actual, key), need))
                fail(expr->loc,
                     "type mismatch: expected " + show(expected) + ", got " + show(actual));
            continue;
        }
        if (mapKey(key).empty())
            unknown(need);
        auto field = knownMapField(source, key);
        if (field.member)
            check(field.member, need);
        else if (found != actual->args.end())
            typed((*found)->args[1], need);
        else if (!field.closed)
            unknown(need);
        // No one member is an alias for this field after an overlapping
        // write, but a bound holds if every possible last writer proves it.
        for (auto& replacement : field.replacements)
            check(replacement, need);
    }
    return true;
}

std::string Checker::mapKey(const Ty& key) {
    if (!key)
        return {};
    if (key->kind == K::Integer)
        return "integer:" + key->name;
    if (key->kind == K::Literal)
        return "atom:" + key->name;
    return {};
}

Ty Checker::symbol(const Origin& origin, const std::string& role) {
    auto key = role + std::to_string(origin->valueId);
    for (auto& field : origin->path)
        key += "/" + std::to_string(field.size()) + ":" + field;
    return value(std::move(key));
}

Origin Checker::project(const Origin& origin, const std::string& field) {
    if (!origin || field.empty())
        return {};
    auto it = origin->fields.find(field);
    if (it != origin->fields.end())
        return it->second;
    if (!origin->open)
        return {};
    auto hint = fieldHint(origin->hint, field);
    if (origin->hint && origin->hint->kind == K::Map)
        for (auto& f : origin->hint->args)
            if (mapKey(f->args[0]) == field)
                hint = f->args[1];
    auto path = origin->path;
    path.push_back(field);
    return std::make_shared<const ValueOrigin>(origin->valueId, origin->source, hint,
                                               std::move(path));
}

Ty Checker::refined(Ty type, const Origin& origin, const Env& env) {
    if (origin)
        if (auto it = env.refinements.find(origin->key()); it != env.refinements.end())
            return meet(type, it->second);
    return type;
}

void Checker::refineAliases(Env& env, const Origin& origin, const Ty& type) {
    if (!origin)
        return;
    auto domain = refined(type, origin, env);
    env.refinements[origin->key()] = domain;
    for (auto& [_, binding] : env.bindings) {
        if (!binding.origin || binding.origin->key() != origin->key())
            continue;
        binding.type = meet(binding.type, domain);
        if (binding.type->kind == K::Bottom)
            env.reachable = false;
        if (binding.type->kind == K::Integer && binding.value &&
            std::ranges::any_of(env.facts, [&](const Fact& fact) {
                return fact.op == "=" && equal(fact.lhs, binding.value) &&
                       equal(fact.rhs, binding.type);
            })) {
            // The guard checked this evaluation and all its aliases.
            binding.inferredValue = binding.type;
        } else if (binding.type->kind == K::Integer || binding.type->kind == K::Literal) {
            binding.value = binding.type;
            binding.inferredValue = {};
        }
        if (!binding.length && subtype(binding.type, list(ty(K::Any))))
            binding.length = symbol(origin, "extent");
    }
}

void Checker::missingEvidence(const Node& e, const Ty& needed) {
    fail(e->loc, "E_UNTRUSTED_FACT: cannot establish " + show(needed) +
                     " for this evaluation of an external value from " + e->origin->source.str() +
                     ". Check this value with a pattern or guard before use");
}

// Callees are normally checked before their callers. A back edge has no
// checked result yet. Seed every possibly affected recursive call with term()
// and replace that bound only once we have checked the actual return paths.
void Checker::seedExternalResults() {
    std::map<const Function*, std::vector<const Function*>> users;
    std::vector<const Function*> work;
    for (auto f : program.order)
        for (auto callee : f->calls) {
            users[callee].push_back(f);
            if (callee->external &&
                externalResults.try_emplace(callee, callee->loc, ty(K::Any)).second)
                work.push_back(callee);
        }
    for (size_t i = 0; i < work.size(); ++i) {
        auto f = work[i];
        for (auto user : users[f])
            if (externalResults.emplace(user, externalResults.at(f)).second)
                work.push_back(user);
    }
}

void Checker::recordResult(const Function& f, const Ty& output) {
    externalResults.erase(&f);
    if (auto origin = resultSource(f.clauses)) {
        // Never transfer local inference variables or dependent witnesses to
        // a caller. The signature is usable only if the trusted domain fits.
        auto domain = f.sig->output;
        if (!subtype(output, domain))
            domain = dependent(output) || contains(output, K::Meta) ? ty(K::Any) : output;
        externalResults.emplace(&f, ExternalResult{origin->source, domain});
    } else
        recordForwarding(f);
}

// A forwarding summary is a tree of projections from arguments. In the
// summary only, a nonzero id names a one-based parameter, and zero denotes
// an aggregate constructed by the function. Materialize it at the call
// site using real origins before exposing any identity to the checker.
Origin Checker::forward(const Node& call, const std::vector<Origin>& args, Ty result) {
    auto it = forwardedResults.find(call->target);
    if (it == forwardedResults.end())
        return {};
    std::map<Origin, Origin> cache;
    std::function<Origin(const Origin&)> resolve = [&](const Origin& part) -> Origin {
        if (part->valueId) {
            auto origin = args.at(part->valueId - 1);
            for (auto& field : part->path)
                origin = project(origin, field);
            return origin;
        }
        auto [entry, inserted] = cache.emplace(part, Origin{});
        if (!inserted)
            return entry->second;
        ValueOrigin aggregate{};
        aggregate.open = false;
        if (result) {
            aggregate.valueId = call->valueId;
            if (part == it->second)
                aggregate.hint = result;
            else
                aggregate.path = {"aggregate", std::to_string(cache.size())};
        }
        for (auto& [field, child] : part->fields) {
            if (auto mapped = resolve(child)) {
                aggregate.source = mapped->source;
                aggregate.fields.emplace(field, mapped);
            }
        }
        if (!aggregate.fields.empty())
            entry->second = std::make_shared<const ValueOrigin>(std::move(aggregate));
        return entry->second;
    };
    return resolve(it->second);
}

void Checker::recordForwarding(const Function& f) {
    // Only compose checked, straight-line aliases. A branch, recursive
    // dependency without a summary, or unknown projection supplies no alias.
    if (f.clauses.size() != 1 || f.key.second == 0)
        return;
    auto& clause = f.clauses.front();
    std::map<unsigned, Origin> variables;
    auto key = [](const Node& p, size_t i) {
        if (p->op == Op::Map)
            return mapKey(p->args[i]->args[0]->type);
        if (p->op == Op::Cons)
            return std::string(i == 0 ? "head" : "tail");
        return std::to_string(i);
    };
    std::function<void(const Node&, const Origin&)> bind = [&](const Node& p,
                                                               const Origin& origin) {
        if (!origin)
            return;
        if (p->op == Op::Var && p->binding)
            variables.try_emplace(p->binding, origin);
        else if (p->op == Op::Match) {
            for (auto& part : p->args)
                bind(part, origin);
        } else if (p->op == Op::Tuple || p->op == Op::Cons || p->op == Op::Map) {
            for (size_t i = 0; i < p->args.size(); ++i) {
                auto& child = p->args[i];
                bind(p->op == Op::Map ? child->args[1] : child, project(origin, key(p, i)));
            }
        }
    };
    for (unsigned i = 0; i < clause.patterns.size(); ++i)
        bind(clause.patterns[i], std::make_shared<const ValueOrigin>(i + 1));
    std::function<Origin(const Node&)> visit = [&](const Node& e) -> Origin {
        auto& xs = e->args;
        if (e->op == Op::Var) {
            auto it = variables.find(e->binding);
            return it == variables.end() ? Origin{} : it->second;
        }
        if (e->op == Op::Match) {
            auto source = visit(xs[1]);
            bind(xs[0], source);
            return source;
        }
        if (e->op == Op::Block) {
            Origin last;
            for (auto& x : xs)
                last = visit(x);
            return last;
        }
        if (e->op == Op::Tuple || e->op == Op::Cons || e->op == Op::Map) {
            ValueOrigin aggregate{};
            aggregate.open = false;
            for (size_t i = 0; i < xs.size(); ++i) {
                auto& x = xs[i];
                if (e->op == Op::Map && x->op != Op::Field)
                    return {};
                auto field = key(e, i);
                if (field.empty())
                    return {};
                auto source = visit(e->op == Op::Map ? x->args[1] : x);
                if (source)
                    aggregate.fields[field] = source;
                else
                    aggregate.fields.erase(field);
            }
            if (aggregate.fields.empty())
                return {};
            return std::make_shared<const ValueOrigin>(std::move(aggregate));
        }
        if (e->op != Op::Call)
            return {};
        if (e->target) {
            std::vector<Origin> args;
            for (auto& x : xs)
                args.push_back(visit(x));
            return forward(e, args);
        }
        if (!e->module.empty() && e->module != "erlang")
            return {};
        if (xs.size() == 1 && (e->text == "hd" || e->text == "tl"))
            return project(visit(xs[0]), e->text == "hd" ? "head" : "tail");
        if (xs.size() == 2 && e->text == "map_get")
            return project(visit(xs[1]), mapKey(xs[0]->type));
        if (xs.size() == 2 && e->text == "element" && xs[0]->type &&
            xs[0]->type->kind == K::Integer) {
            mpz_class i = *lower(xs[0]->type) - 1;
            return project(visit(xs[1]), i.get_str());
        }
        return {};
    };
    Origin last;
    for (auto& e : clause.body)
        last = visit(e);
    if (last)
        forwardedResults.emplace(&f, last);
}

Ty Checker::callResult(const Node& e, Ty result, const Subst& subst) {
    if (!e->target)
        return result;
    if (auto it = externalResults.find(e->target); it != externalResults.end()) {
        e->origin = from(e, e->target->external ? e->loc : it->second.source, result);
        return program.reduce(substitute(it->second.domain, subst));
    }
    if (forwardedResults.contains(e->target) &&
        std::ranges::any_of(e->args, [](const Node& arg) { return bool(arg->origin); })) {
        std::vector<Origin> origins;
        for (auto& arg : e->args)
            origins.push_back(arg->origin);
        e->origin = forward(e, origins, result);
    }
    return result;
}

// Expr::type is always the domain usable for narrowing, coverage and proofs.
// Store compatibility hints separately and propagate identities through real
// aliases and immutable fields. No runtime checks or extra calls are emitted.
Ty Checker::recordOrigin(const Node& e, Ty type, const Env& env) {
    if (externalResults.empty())
        return type;
    auto& xs = e->args;
    auto propagate = [&](const Nodes& args) {
        for (auto& x : args)
            if (x->origin) {
                e->origin = from(e, x->origin->source, type);
                break;
            }
    };
    auto branches = [&](const Clauses& cs) {
        if (auto origin = resultSource(cs)) {
            Types hints;
            for (auto& c : cs)
                hints.push_back(hintOf(c.body.back()));
            e->origin = from(e, origin->source, unionOf(hints));
        }
    };
    switch (e->op) {
    case Op::Var:
        e->origin = env.bindings.at(e->text).origin;
        break;
    case Op::Match:
        e->origin = xs[1]->origin;
        break;
    case Op::Block:
        e->origin = xs.back()->origin;
        break;
    case Op::Tuple:
    case Op::Cons:
    case Op::Map: {
        if (type->kind == K::Bottom)
            break;
        ValueOrigin aggregate{e->valueId};
        aggregate.open = false;
        Types hints;
        for (size_t i = 0; i < xs.size(); ++i) {
            auto x = xs[i];
            auto field = std::to_string(i);
            if (e->op == Op::Map) {
                if (x->op == Op::Field) {
                    field = mapKey(x->args[0]->type);
                    if (field.empty()) {
                        // A dynamic key can shadow every earlier field.
                        aggregate.fields.clear();
                        aggregate.open = true;
                        if (x->args[0]->origin)
                            aggregate.source = x->args[0]->origin->source;
                    } else {
                        aggregate.fields.erase(field);
                    }
                    x = x->args[1];
                } else {
                    if (x->origin) {
                        aggregate.source = x->origin->source;
                        aggregate.open = x->origin->open;
                        aggregate.fields = x->origin->fields;
                    }
                    continue;
                }
            } else {
                if (e->op == Op::Cons)
                    field = i == 0 ? "head" : "tail";
                hints.push_back(hintOf(x));
            }
            if (!x->origin)
                continue;
            aggregate.source = x->origin->source;
            if (field.empty())
                aggregate.open = true;
            else
                aggregate.fields[field] = x->origin;
        }
        if (!aggregate.source.file.empty()) {
            aggregate.hint = e->op == Op::Map ? mapResult(e, env, true)
                                              : withArgs(type, std::move(hints));
            e->origin = std::make_shared<const ValueOrigin>(std::move(aggregate));
        }
        break;
    }
    case Op::Call:
        if (e->target) {
            if (!e->origin && contains(type, K::Any))
                propagate(xs);
            break;
        }
        if (!e->module.empty() && e->module != "erlang")
            break;
        if (e->text == "element" && xs.size() == 2 && xs[1]->origin &&
            xs[0]->type->kind == K::Integer) {
            mpz_class index = *lower(xs[0]->type) - 1;
            e->origin = project(xs[1]->origin, index.get_str());
        } else if (e->text == "map_get" && xs.size() == 2 && xs[1]->origin &&
                   !mapKey(xs[0]->type).empty()) {
            e->origin = project(xs[1]->origin, mapKey(xs[0]->type));
        } else if ((e->text == "hd" || e->text == "tl") && xs.size() == 1) {
            e->origin = project(xs[0]->origin, e->text == "hd" ? "head" : "tail");
        } else if ((e->text == "length" || e->text == "tuple_size" || e->text == "map_size" ||
                    e->text == "byte_size" || e->text == "bit_size" || e->text == "size") &&
                   xs.size() == 1 && xs[0]->origin) {
            auto& input = xs[0]->origin;
            auto path = input->path;
            path.push_back(e->text);
            e->origin =
                std::make_shared<const ValueOrigin>(input->valueId, input->source, type, path);
        } else if (e->text == "element" || e->text == "map_get" || e->text == "min" ||
                   e->text == "max" || e->text == "tuple_to_list" || e->text == "list_to_tuple") {
            propagate(xs);
        }
        break;
    case Op::Ref:
        if (auto it = externalResults.find(e->target); it != externalResults.end()) {
            e->origin = from(e, e->target->external ? e->loc : it->second.source, type);
            auto parts = type->args;
            parts.back() = ty(K::Any);
            type = withArgs(type, std::move(parts));
        }
        break;
    case Op::Apply:
        if (xs.front()->origin) {
            auto hint = xs.front()->origin->hint;
            e->origin = from(e, xs.front()->origin->source,
                             hint && hint->kind == K::Fun && !hint->args.empty() ? hint->args.back()
                                                                                 : type);
        } else if (contains(type, K::Any))
            propagate(xs);
        break;
    case Op::Lambda:
        if (auto origin = resultSource(e->clauses))
            e->origin = from(e, origin->source, type);
        break;
    case Op::Case:
    case Op::If:
        branches(e->clauses);
        break;
    case Op::Receive:
        branches(e->clauses);
        if (xs.size() == 2 && xs[1]->origin)
            e->origin = from(e, xs[1]->origin->source, type);
        break;
    case Op::Try:
        if (e->clauses.empty())
            e->origin = xs[0]->origin;
        else
            branches(e->clauses);
        if (auto origin = resultSource(xs[1]->clauses))
            e->origin = from(e, origin->source, type);
        break;
    case Op::BinaryOp:
    case Op::Unary:
        if (e->text == "!")
            e->origin = xs[1]->origin;
        else if (!subtype(type, boolean())) {
            propagate(xs);
            // For ordinary compatibility the header may suggest an integer
            // result. Its bounds must never replace the checked domain.
            if (e->origin && e->text != "/" && std::ranges::all_of(xs, [](const Node& operand) {
                    return subtype(hintOf(operand), range({}, {}));
                })) {
                auto hint =
                    integerResult(e->text, hintOf(xs[0]), xs.size() == 2 ? hintOf(xs[1]) : Ty{});
                e->origin = from(e, e->origin->source, hint);
            }
        }
        break;
    case Op::Comprehension:
    case Op::Catch:
        propagate(xs);
        break;
    default:
        break;
    }
    return refined(type, e->origin, env);
}
} // namespace ebi
