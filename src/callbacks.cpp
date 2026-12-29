#include "ebi/callbacks.hpp"
#include "ebi/contracts.hpp"
#include "ebi/effects.hpp"
#include "permissions.hpp"
#include "projections.hpp"

#include <algorithm>
#include <deque>
#include <span>
#include <sstream>

namespace ebi {
std::string_view callbackAccessName(CallbackAccess access) {
    switch (access) {
    case CallbackAccess::Transfer:
        return "transfer";
    case CallbackAccess::Exclusive:
        return "exclusive";
    case CallbackAccess::Copy:
        return "copy";
    case CallbackAccess::ReadOnly:
        return "read-only";
    case CallbackAccess::Borrowed:
        return "borrowed";
    }
    std::unreachable();
}

std::string_view callbackEffectName(CallbackEffect effect) {
    switch (effect) {
    case CallbackEffect::Pure:
        return "pure";
    case CallbackEffect::Total:
        return "total";
    default:
        return "runtime";
    }
}

namespace {
using Effect = CallbackEffect;

Effect declared(const Function& f) {
    if (f.pure())
        return Effect::Total;
    if (f.requirements.contains("pure"))
        return Effect::Pure;
    return Effect::Runtime;
}
bool carriesFunctions(const Ty& t) {
    if (!t)
        return false;
    switch (t->kind) {
    case K::Any:
    case K::Fun:
    case K::Pi:
    case K::Var:
    case K::Meta:
    case K::Tuple:
    case K::Map:
    case K::Adt:
    case K::App:
        return true;
    default:
        return std::ranges::any_of(t->args, carriesFunctions);
    }
}

// Abstract values retain the path from each aggregate to its callable
// leaves. Captures are fields of the closure, not of the enclosing tuple.
// Lists have one element slot because a callback may come from any cell.
struct Field {
    enum Kind { Item, Tuple, Map, MapKey, Capture } kind;
    std::string key;
    const Expr* lambda{};
    std::optional<Projection> position;
    unsigned binding{};
    auto operator<=>(const Field&) const = default;
};
Field tupleField(Projection position) {
    return {Field::Tuple, {}, nullptr, std::move(position)};
}
// An untagged projection may select a field in several alternatives.
// Only a known tag or arity can prove two equal offsets disjoint.
bool reaches(const Field& a, const Field& b) {
    if (a.kind != b.kind)
        return false;
    if (a.kind == Field::Tuple)
        return !a.position || !b.position || compatibleProjections(*a.position, *b.position);
    if (a.kind == Field::Map)
        return a.key.empty() || b.key.empty() || a.key == b.key;
    return a == b;
}
Field mapField(const Node& key) {
    if (key->op == Op::Atom)
        return {Field::Map, "atom/" + key->text};
    if (key->op == Op::Int)
        return {Field::Map, "integer/" + key->text};
    return {Field::Map, {}};
}
struct Source {
    enum Kind { Parameter, Ref, Lambda, Unknown } kind;
    Function* owner;
    const Expr* origin;
    size_t parameter{};
    bool onResult{};
    const Expr* argument{};
    std::vector<Field> path;
    bool anyField{};
    // The original parameter slot survives projections, rewrapping, and
    // closure capture. Two once callbacks in a tuple have distinct bounds.
    Ty parameterType;
    std::vector<Field> parameterPath;
    // A stable path for effects. Keep the original slot above unchanged for
    // ownership, callback requirements and once checks.
    std::string symbol;
    Ty symbolType;
    // Latent arguments can feed a function back to itself via term().
    // Retain the expansion sites when a future formal crosses a work item.
    std::vector<const Expr*> expansions;
    // Keep the invocation identity across a return. The old holder,
    // however, ceases to be usable for a non-copyable argument.
    const Expr* holder{};
    // A single argument can deliver the same lambda through disjoint
    // constructors. Keep its arrival position through later projections.
    std::vector<Field> argumentPath;
    auto operator<=>(const Source&) const = default;
};
using Value = std::set<Source>;
using Values = std::vector<Value>;
using Scope = std::map<unsigned, Value>;

size_t typedPrefix(const Ty& type, std::span<const Field> path);

void put(Value& aggregate, Field field, const Value& value, const Ty& container = {}) {
    for (auto s : value) {
        if (!s.anyField || !s.path.empty() || field.kind == Field::Capture)
            s.path.insert(s.path.begin(), field);
        aggregate.insert(std::move(s));
    }
    // A recursive call like loop({X, X}) has exponentially many field
    // paths, but still just one source. Widen positions, never the set of
    // possible targets: any later projection must check all of them.
    constexpr size_t maxDepth = 32, maxPaths = 128;
    if (aggregate.size() > maxPaths ||
        std::ranges::any_of(aggregate, [](const Source& s) { return s.path.size() > maxDepth; })) {
        Value widened;
        for (auto s : aggregate) {
            // These limits bound opaque recursive growth. A callable
            // position fixed by the value type is already finite.
            if (typedPrefix(container, s.path) < s.path.size()) {
                s.path.clear();
                s.anyField = true;
            }
            widened.insert(std::move(s));
        }
        aggregate = std::move(widened);
    }
}
std::string effectPath(std::string path, const std::vector<Field>& fields);
Ty unmode(Ty t);
Ty projectedType(const Ty& parent, const Field& field);
void projectSymbol(Source& source, std::string path) {
    // Static tuple depth is finite and does not consume recursive fuel.
    // Opaque projections widen in get(), repeated result calls in invoke().
    if (path.starts_with("⊤"))
        source.symbol = "⊤";
    else
        source.symbol = std::move(path);
}

Value get(const Value& aggregate, const Field& field) {
    Value result;
    for (auto s : aggregate) {
        if (s.path.empty()) {
            // Another branch may yield a parameter instead of this closure.
            // Only the closure's own fields can supply its captures.
            if (!s.anyField && field.kind == Field::Capture)
                continue;
            if (s.kind == Source::Parameter && field.kind != Field::Capture) {
                if (!s.anyField && s.symbolType && unmode(s.symbolType)->kind == K::Fun)
                    continue;
                // Typed fields retain their full path. An additional projection
                // from an already opaque slot may be a recursive descent over
                // arbitrary terms. Widen before branching creates 2^depth keys.
                if (s.symbolType) {
                    projectSymbol(s, effectPath(s.symbol, {field}));
                    s.symbolType = projectedType(s.symbolType, field);
                } else {
                    s.symbol = "⊤";
                }
            }
            if (s.anyField || s.kind == Source::Parameter || s.kind == Source::Unknown)
                result.insert(std::move(s));
            continue;
        }
        auto& actual = s.path.front();
        if (!reaches(actual, field))
            continue;
        s.path.erase(s.path.begin());
        result.insert(std::move(s));
    }
    return result;
}
void joinInto(Value& to, const Value& from) {
    to.insert(from.begin(), from.end());
}

// Only paths that a caller can name belong in a summary. A closure's captures
// are used when evaluating its body and never turn into extra result fields.
std::string effectPath(std::string path, const std::vector<Field>& fields) {
    for (auto& field : fields) {
        switch (field.kind) {
        case Field::Tuple:
            path += ".field(" + (field.position ? std::to_string(field.position->field + 1) : "*") +
                    ")";
            break;
        case Field::Item:
            path += ".item";
            break;
        case Field::Map:
        case Field::MapKey:
            path += field.kind == Field::Map ? ".map(" : ".key(";
            if (field.key.empty())
                path += "*";
            for (unsigned char c : field.key) {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '/' || c == '_')
                    path += static_cast<char>(c);
                else {
                    constexpr char hex[] = "0123456789abcdef";
                    path += '%';
                    path += hex[c / 16];
                    path += hex[c % 16];
                }
            }
            path += ")";
            break;
        case Field::Capture:
            return {};
        }
    }
    return path;
}

void symbolicCall(EffectCall& edge, const Source& source) {
    if (source.symbol == "⊤")
        edge.unknown = "widened callback path";
    else if (source.kind == Source::Unknown)
        edge.unknown = "unverified callback";
    else
        edge.symbols.try_emplace(source.symbol + ".call",
                                 EffectParameter{source.owner, source.parameter, source.onResult});
}

const Expr* checkedReference(const Value& value) {
    for (auto& s : value)
        if (s.kind == Source::Ref && s.origin->target->checkedExport)
            return s.origin;
    return nullptr;
}
[[noreturn]] void checkedEscape(const Expr& ref, const Expr& at) {
    fail(at.loc, "E_CHECKED_ENTRY: checked-only function " + ref.target->name() +
                     " cannot escape to unchecked code\n" + ref.loc.str() +
                     ": function reference created here");
}

struct Context {
    Function* function;
    const Expr* lambda;
    Effect effect;
    Values arguments;
    Scope captures;
    // The two ends of a demand on an anonymous or indirect call.
    const Expr* supplied{};
    const Expr* called{};
    bool escapes{};
    // A potential application of a returned closure or a child entry is
    // isolated from the checked contexts and their invocation counts.
    bool observing{};
    auto operator<=>(const Context&) const = default;
};

struct Parameter {
    Function* owner;
    size_t index;
    std::vector<Field> field;
    bool single;
    std::optional<CallbackForward> route;
    const Expr* lambda{};
    const Expr* operand{};
    std::optional<CallbackAccess> access;
    const Expr* holder{};
    auto operator<=>(const Parameter&) const = default;
};
using Counts = std::map<Parameter, unsigned>;

CallbackSlot callbackSlot(size_t index, const std::vector<Field>& path) {
    CallbackSlot slot{index};
    for (auto& field : path)
        if (field.kind == Field::Tuple && field.position)
            slot.fields.push_back(*field.position);
    return slot;
}
Parameter closureKey(const Source& s) {
    return {s.owner, 0, s.argumentPath, false, {}, s.origin, s.argument};
}
Parameter accessKey(const Source& s, CallbackAccess access) {
    Parameter key = s.kind == Source::Lambda
                        ? closureKey(s)
                        : Parameter{s.owner, s.parameter, s.parameterPath, false};
    key.access = access;
    if (access == CallbackAccess::Transfer)
        key.holder = s.holder;
    return key;
}
CallbackResult retainedIn(const CallbackSlot& slot, const Source& s) {
    CallbackResult route{slot};
    for (auto& field : s.path) {
        if (field.kind == Field::Capture) {
            route.captured = true;
            break;
        }
        if (field.kind == Field::Tuple && field.position)
            route.fields.push_back(*field.position);
    }
    return route;
}
bool once(Ty t) {
    while (modeType(t)) {
        if (t->name == "once")
            return true;
        t = t->args[0];
    }
    return false;
}
Ty unmode(Ty t) {
    while (modeType(t))
        t = t->args[0];
    return t;
}

Ty projectedType(const Ty& parent, const Field& field) {
    auto type = unmode(parent);
    if (type->kind == K::Product && field.kind == Field::Tuple && field.position) {
        auto index = field.position->field;
        if (index < type->args.size() &&
            compatibleProjections(*field.position, tuplePosition(type, index)))
            return type->args[index];
    }
    if ((type->kind == K::List || type->kind == K::Vector) && field.kind == Field::Item)
        return type->args.back();
    if (type->kind == K::Map && field.kind == Field::Map && !field.key.empty())
        for (auto& entry : type->args) {
            if (entry->args.size() != 2)
                continue;
            auto& k = entry->args[0];
            if ((k->kind == K::Literal && field.key == "atom/" + k->name) ||
                (k->kind == K::Integer && field.key == "integer/" + k->name))
                return entry->args[1];
        }
    return {};
}

// Number of leading projections bounded by the static shape. No
// recursion budget is needed for those fields, even under a union.
size_t typedPrefix(const Ty& type, std::span<const Field> path) {
    auto t = unmode(type);
    if (!t || path.empty())
        return 0;
    if (t->kind == K::Union) {
        size_t n = 0;
        for (auto& arm : t->args)
            n = std::max(n, typedPrefix(arm, path));
        return n;
    }
    auto next = projectedType(t, path.front());
    return next ? 1 + typedPrefix(next, path.subspan(1)) : 0;
}

void parameterSources(Value& out, Source source, const Ty& input) {
    if (!carriesFunctions(input))
        return;
    auto type = unmode(input);
    auto project = [&](Field field, const Ty& child) {
        auto next = source;
        next.path.push_back(std::move(field));
        parameterSources(out, std::move(next), child);
    };
    if (type->kind == K::Union) {
        for (auto& child : type->args)
            parameterSources(out, source, child);
        return;
    }
    if (type->kind == K::Product) {
        for (size_t i = 0; i < type->args.size(); ++i)
            project(tupleField(tuplePosition(type, i)), type->args[i]);
        return;
    }
    if (type->kind == K::List || type->kind == K::Vector) {
        project({Field::Item}, type->args.back());
        return;
    }
    if (type->kind == K::Map) {
        for (auto& entry : type->args) {
            if (entry->args.size() != 2)
                continue;
            auto& key = entry->args[0];
            std::string name;
            if (key->kind == K::Literal)
                name = "atom/" + key->name;
            if (key->kind == K::Integer)
                name = "integer/" + key->name;
            project({Field::Map, name}, entry->args[1]);
        }
        // Open maps may also have fields absent from the declaration.
    }
    source.parameterType = input;
    source.symbolType = input;
    source.parameterPath = source.path;
    if (source.symbol.empty())
        source.symbol = "arg" + std::to_string(source.parameter + 1);
    projectSymbol(source, effectPath(source.symbol, source.path));
    out.insert(std::move(source));
}
bool restricted(const Ty& t) {
    if (!t)
        return false;
    if (resourceType(t) || (modeType(t) && !once(t) && t->name != "borrow"))
        return true;
    if (t->kind == K::Name && t->module == "ebi" && t->name == "slice")
        return true;
    return std::ranges::any_of(t->args, restricted);
}
// Structural subtyping has already checked the values. Compare resource
// conventions on alternatives that can describe the same value, carrying
// enclosing permissions as far as the field that actually holds the handle.
struct CallbackAgreement {
    const Loc& at;
    const Loc& declaration;

    [[noreturn]] void mismatch(const std::string& detail) const {
        fail(at, "E_CALLBACK_PERMISSION: callback " + detail + "\n" + declaration.str() +
                     ": callback declared here");
    }

    void position(Ty want, Ty got, unsigned argument, PositionMode required = {},
                  PositionMode supplied = {}) const {
        auto a = want, b = got;
        required = stripModes(a, required);
        supplied = stripModes(b, supplied);
        if (!a || !b)
            return;
        if (a->kind == K::Union) {
            for (const auto& arm : a->args)
                position(arm, b, argument, required, supplied);
            return;
        }
        if (b->kind == K::Union) {
            for (const auto& arm : b->args)
                position(a, arm, argument, required, supplied);
            return;
        }
        if (a->kind == K::Product && b->kind == K::Product) {
            if (a->args.size() != b->args.size() ||
                !compatibleShapes(tuplePosition(a, 0), tuplePosition(b, 0)))
                return;
            for (size_t i = 0; i < a->args.size(); ++i)
                position(a->args[i], b->args[i], argument, required, supplied);
            return;
        }
        if (a->kind != b->kind && a->kind != K::Var && b->kind != K::Var && a->kind != K::Hkt &&
            b->kind != K::Hkt && meet(a, b)->kind == K::Bottom)
            return;
        if (restricted(want) || restricted(got) || required.local || supplied.local ||
            a->kind == K::Var || b->kind == K::Var) {
            if (required.local != supplied.local)
                mismatch("lifetime does not match the local contract");
            // A function accepting term() could send or retain a hidden
            // handle even if both declarations use a read-only default.
            if (resourceType(a) != resourceType(b) && !contains(a, K::Var) && !contains(b, K::Var))
                mismatch("cannot hide or invent a resource field");
            auto fallback = argument || required.local ? Permission::Read : Permission::Own;
            auto left = required.permission(fallback), right = supplied.permission(fallback);
            if (left != right)
                mismatch((argument ? "argument " + std::to_string(argument) : "result") +
                         " requires " + std::string(permissionName(left)) + ", got " +
                         std::string(permissionName(right)));
        }
        if (a->kind != b->kind || a->args.size() != b->args.size() || equal(a, b))
            return;
        if (a->kind == K::Fun)
            return signature(a, b);
        for (size_t i = 0; i < a->args.size(); ++i)
            position(a->args[i], b->args[i], argument);
    }

    void signature(Ty expected, Ty actual) const {
        expected = unmode(expected);
        actual = unmode(actual);
        if (!expected || !actual || expected->kind != K::Fun || actual->kind != K::Fun ||
            expected->args.size() != actual->args.size() || equal(expected, actual))
            return;
        for (unsigned i = 0; i < expected->args.size(); ++i)
            position(expected->args[i], actual->args[i],
                     i + 1 == expected->args.size() ? 0 : i + 1);
    }
};
void checkCallback(Ty expected, const Value& origins, const Expr& arg) {
    if (origins.empty())
        return;
    expected = unmode(expected);
    if (!expected)
        return;
    if (expected->kind == K::Union) {
        for (auto& arm : expected->args)
            checkCallback(arm, origins, arg);
    } else if (expected->kind == K::Map) {
        for (auto& field : expected->args) {
            if (field->args.size() != 2)
                continue;
            auto& key = field->args[0];
            auto name = key->kind == K::Integer   ? "integer/" + key->name
                        : key->kind == K::Literal ? "atom/" + key->name
                                                  : "";
            checkCallback(field->args[1], get(origins, {Field::Map, name}), arg);
        }
    } else if (expected->kind == K::Product) {
        for (size_t i = 0; i < expected->args.size(); ++i)
            checkCallback(expected->args[i], get(origins, tupleField(tuplePosition(expected, i))),
                          arg);
    } else if (expected->kind == K::List || expected->kind == K::Vector) {
        checkCallback(expected->args.back(), get(origins, {Field::Item}), arg);
    }
    if (expected->kind != K::Fun)
        return;
    for (auto& s : origins) {
        if (!s.path.empty())
            continue;
        if (s.kind == Source::Unknown || (s.kind == Source::Ref && s.origin->target->external)) {
            if (restricted(expected))
                fail(arg.loc,
                     "E_CALLBACK_PERMISSION: unchecked callback cannot receive a resource");
            continue;
        }
        auto actual = s.origin->type;
        auto declaration = s.origin->loc;
        if (s.kind == Source::Ref) {
            auto& sig = *s.origin->target->sig;
            actual = function(sig.inputs, sig.output);
            declaration = sig.loc;
        } else if (s.kind == Source::Parameter) {
            actual = s.onResult ? arg.type : s.parameterType;
        }
        CallbackAgreement{arg.loc, declaration}.signature(expected, actual);
    }
}

// Invocation bounds form a three-element lattice. Mutually exclusive arms
// take the maximum. Sequential evaluations add, saturating at "many".
void accumulate(Counts& to, const Counts& from, const Expr* sequential = nullptr) {
    for (auto& [key, n] : from) {
        auto& count = to[key];
        count = sequential ? std::min(2u, count + n) : std::max(count, n);
        if (sequential && count > 1 && key.single)
            fail(sequential->loc, "E_ONCE: callback parameter " + std::to_string(key.index + 1) +
                                      " of " + key.owner->name() +
                                      " may be invoked more than once");
    }
}

[[noreturn]] void reject(Effect effect, const Expr& argument, const Expr& call,
                         const std::string& reason, const std::string& chain) {
    std::string code = effect == Effect::Total ? "E_TOTAL_CALLBACK" : "E_PURE_CALLBACK";
    fail(argument.loc,
         code + ": " + reason + "\n" + call.loc.str() + ": callback invoked here" + chain);
}

std::string callName(const Expr& call) {
    if (call.op == Op::Apply) {
        auto& target = call.args.front();
        auto name = target->op == Op::Var ? target->text : "callback";
        return name + (call.args.size() == 1 ? "()" : "(...)");
    }
    if (call.target)
        return call.target->name();
    auto module = call.module.empty() ? "erlang" : call.module;
    return module + ":" + label({call.text, static_cast<int>(call.args.size())});
}

// Evaluate callback flow for each distinct set of callable arguments, using
// symbolic parameters for the public summaries. A generic identity thus
// preserves each caller's actual function, including its captured values.
// Revisiting the reachable contexts until no result grows also covers
// recursive groups and higher-order returns. No execution is reordered.
class Analysis {
    Program& program;
    std::map<Function*, CallbackContract> contracts;
    std::map<Context, Value> results;
    std::map<Context, Counts> summaries;
    std::map<const Expr*, std::set<unsigned>> freeVariables;
    Counts uses;
    using Active = std::map<Context, size_t>;
    Active active;
    std::deque<Active::const_iterator> work;
    EffectGraph graph;
    size_t currentId{};
    const Context* current{};
    struct Site {
        const Expr* expr{};
        size_t context{};
    };
    struct Parent {
        size_t caller;
        const Expr* application;
    };
    std::map<size_t, Parent> parents;
    Site unverifiedRef, unresolved;
    const Expr* unknownCaller{};
    const Expr* unknownArgument{};

    bool reenters(const Context& call) const {
        for (auto id = currentId;;) {
            auto& frame = graph.contexts[id];
            if (frame.function == call.function && frame.lambda == call.lambda)
                return true;
            auto it = parents.find(id);
            if (it == parents.end())
                return false;
            id = it->second.caller;
        }
    }

    // Branching recursion can form exponentially many sequences of
    // captures or opaque tuple positions before the path count limit fires.
    // Keep every typed projection, the first opaque binding and all targets
    // below it. Ordinary calls like wrap(wrap(F)) keep their exact paths.
    static void widenRecursive(Value& value, const Ty& input) {
        if (!std::ranges::any_of(value, [](auto& s) { return s.path.size() > 1; }))
            return;
        std::set<Field> nested;
        for (auto& s : value) {
            if (std::ranges::count(s.path, Field::Capture, &Field::kind) > 1)
                nested.insert(*std::ranges::find(s.path, Field::Capture, &Field::kind));
        }
        Value widened;
        for (auto s : value) {
            auto known = typedPrefix(input, s.path);
            if (known < s.path.size()) {
                auto& field = s.path[known];
                if (field.kind == Field::Capture ? nested.contains(field)
                                                 : known + 1 < s.path.size()) {
                    s.path.resize(known + 1);
                    s.anyField = true;
                }
            }
            widened.insert(std::move(s));
        }
        value = std::move(widened);
    }

    Active::const_iterator schedule(Context call, const Expr* site = nullptr,
                                    bool indirect = false) {
        if (site && (!call.arguments.empty() || !call.captures.empty()) && reenters(call)) {
            const auto& inputs =
                call.lambda ? unmode(call.lambda->type)->args : call.function->sig->inputs;
            for (size_t i = 0; i < call.arguments.size(); ++i)
                widenRecursive(call.arguments[i], inputs.at(i));
            for (auto& [_, value] : call.captures)
                widenRecursive(value, {});
        }
        auto [it, inserted] = active.try_emplace(std::move(call), graph.contexts.size());
        if (inserted) {
            work.push_back(it);
            auto& ctx = it->first;
            graph.contexts.push_back({ctx.function, ctx.lambda, ctx.effect != Effect::Runtime,
                                      ctx.effect == Effect::Total, ctx.supplied, ctx.called});
            if (site)
                parents.emplace(it->second, Parent{currentId, indirect ? site : nullptr});
        }
        return it;
    }

    static bool callable(const Source& source) {
        return source.kind == Source::Lambda ||
               (source.kind == Source::Parameter && !source.onResult && source.symbolType &&
                unmode(source.symbolType)->kind == K::Fun);
    }

    // F(G) need not use the worst case of an abstract F once its body is
    // selected. Reuse the solved context, following G through aliases,
    // nested wrappers and returned fields, independently of F's own count.
    void resolvedUses(const Context& call, const Expr& site) {
        using enum CallbackAccess;
        // A callback may itself produce a fresh callable. Its captures
        // belong to that result, independently of the number of times the
        // producing callback can run. A returned argument is accounted for
        // separately below, with the caller's existing identity.
        for (const auto& result : results[call]) {
            if (result.kind != Source::Lambda || result.anyField)
                continue;
            auto route = retainedIn({}, result);
            // A wrapper can capture a newly produced closure. This value
            // has a holder of its own, even when the generic wrapper has
            // no captured resources in its abstract signature.
            if (route.captured && !result.holder)
                continue;
            auto forwarded = [&](const Value& argument) {
                return std::ranges::any_of(argument, [&](const Source& s) {
                    return s.kind == Source::Lambda && s.origin == result.origin;
                });
            };
            if (std::ranges::any_of(call.arguments, forwarded))
                continue;
            auto& contract = contracts[current->function];
            auto& instances = current->lambda || currentId == graph.roots.at(current->function)
                                  ? contract.created
                                  : contract.instantiated[currentId];
            instances[site.valueId].insert(
                {result.owner, result.origin->valueId, std::move(route.fields)});
        }
        const auto& formals =
            call.lambda ? unmode(call.lambda->type)->args : call.function->sig->inputs;
        const auto& counts = summaries[call];
        for (size_t i = 0; i < call.arguments.size(); ++i) {
            for (const auto& s : call.arguments[i]) {
                if (!callable(s) || s.anyField ||
                    std::ranges::any_of(s.path, [](auto& p) { return p.kind != Field::Tuple; }))
                    continue;
                auto slot = callbackSlot(i, s.path);
                CallbackUse* use{};
                if (s.kind == Source::Lambda) {
                    use = &contracts[current->function].sites[site.valueId][slot];
                    if (auto it = counts.find(closureKey(s)); it != counts.end())
                        use->calls = std::max(use->calls, it->second);
                }
                auto record = [&](CallbackAccess access) {
                    uses[accessKey(s, access)] = 1;
                    if (use)
                        use->access.insert(access);
                };
                for (auto access : {Transfer, Exclusive, Copy, ReadOnly, Borrowed})
                    if (counts.contains(accessKey(s, access)))
                        record(access);
                receiverModes(formals.at(i), slot.fields, [&](Permission mode) {
                    if (mode == Permission::Own)
                        record(Transfer);
                    if (mode == Permission::Write) {
                        record(Exclusive);
                        record(Borrowed);
                    }
                    if (mode == Permission::Read)
                        record(ReadOnly);
                });
                for (const auto& result : results[call]) {
                    if (!callable(result) || accessKey(result, Copy) != accessKey(s, Copy))
                        continue;
                    record(Transfer);
                    if (use)
                        use->retained.insert(retainedIn(slot, result));
                }
            }
        }
    }

    static void receiverArguments(Context& call, const Expr& site) {
        const auto& inputs =
            call.lambda ? unmode(call.lambda->type)->args : call.function->sig->inputs;
        for (size_t i = 0; i < call.arguments.size(); ++i) {
            auto& values = call.arguments[i];
            auto tracked = [](const Source& s) {
                return s.kind == Source::Lambda && !s.anyField && !s.path.empty() &&
                       std::ranges::all_of(s.path, [](const Field& f) {
                           return f.kind == Field::Tuple && f.position;
                       });
            };
            if (std::ranges::none_of(values, tracked))
                continue;
            Value resolved;
            for (const auto& source : values) {
                if (!tracked(source)) {
                    resolved.insert(source);
                    continue;
                }
                auto slot = callbackSlot(i, source.path);
                for (auto& path : argumentPositions(inputs.at(i), slot.fields)) {
                    auto item = source;
                    for (size_t j = 0; j < path.size(); ++j)
                        item.path[j].position = path[j];
                    if (item.argumentPath.empty() &&
                        i + (site.op == Op::Apply) < site.args.size() &&
                        site.args[i + (site.op == Op::Apply)].get() == item.argument)
                        item.argumentPath = item.path;
                    resolved.insert(std::move(item));
                }
            }
            values = std::move(resolved);
        }
    }

    Value enqueue(Context call, const Expr* site, const Expr* supplied = nullptr) {
        call.observing = current->observing;
        if (site && !call.observing)
            receiverArguments(call, *site);
        if (call.observing)
            call.effect = Effect::Runtime;
        auto it = schedule(std::move(call), site, supplied != nullptr);
        // A target reached only by escape() is checked as usual, but does
        // not contribute an execution edge to the enclosing expression.
        if (site) {
            graph.contexts[currentId].calls[site].targets.try_emplace(it->second, supplied);
            if (!current->observing) {
                accumulate(uses, summaries[it->first], site);
                resolvedUses(it->first, *site);
                Value output;
                for (auto s : results[it->first]) {
                    if (callable(s))
                        s.holder = site;
                    output.insert(std::move(s));
                }
                return output;
            }
        }
        return results[it->first];
    }

    // An early rejection has no solved effect yet. Follow first-discovery
    // parents, which strictly decrease in ID even across recursive calls.
    std::string chain(Site end, const std::string& last, const Expr* argument = nullptr,
                      bool invocation = false) const {
        std::vector<std::string> steps;
        for (auto id = end.context;;) {
            auto& ctx = graph.contexts.at(id);
            steps.push_back(ctx.lambda ? "anonymous callback" : ctx.function->name());
            auto it = parents.find(id);
            if (it == parents.end())
                break;
            if (auto* apply = it->second.application)
                steps.push_back(callName(*apply));
            id = it->second.caller;
        }
        std::ranges::reverse(steps);
        if (invocation)
            steps.push_back(callName(*end.expr));
        steps.push_back(last);
        std::string location;
        if (argument)
            location = "callback argument at " + argument->loc.str() + ", ";
        location += invocation ? "invocation at " : "source at ";
        return "\n  effect chain " + join(steps, " -> ") + " (" + location + end.expr->loc.str() +
               ")";
    }

    [[noreturn]] void rejectInvocation(Effect effect, const Expr& argument, const Expr& call,
                                       const std::string& reason, const std::string& target) const {
        reject(effect, argument, call, reason, chain({&call, currentId}, target, &argument, true));
    }

    void effectError(const Expr& e, const std::string& reason,
                     const std::string& operation = {}) const {
        if (current->effect == Effect::Runtime)
            return;
        auto trace =
            chain({&e, currentId}, operation.empty() ? reason : operation, current->supplied);
        if (current->called)
            reject(current->effect, *current->supplied, *current->called,
                   reason + " at " + e.loc.str(), trace);
        fail(e.loc, "E_PURE: " + reason + " in " + current->function->name() + trace);
    }

    Value unknown(const Expr& e) const { return {{Source::Unknown, current->function, &e}}; }

    void bind(const Node& pattern, const Value& value, Scope& env) {
        auto& args = pattern->args;
        switch (pattern->op) {
        case Op::Var:
            if (pattern->text != "_") {
                // A disjoint arm at the same tuple offset may carry a
                // function, e.g. {ok,F} beside {error,Reason}. Retain only
                // callback sources that can reach this binding.
                auto& slot = env[pattern->binding];
                if (!pattern->type || carriesFunctions(pattern->type))
                    joinInto(slot, value);
            }
            break;
        case Op::Tuple:
            for (size_t i = 0; i < args.size(); ++i)
                bind(args[i], get(value, tupleField(tuplePosition(*pattern, i))), env);
            break;
        case Op::Cons:
            bind(args[0], get(value, {Field::Item}), env);
            bind(args[1], value, env);
            break;
        case Op::Match:
            for (auto& p : args)
                bind(p, value, env);
            break;
        case Op::Map:
            for (auto& p : args)
                bind(p->args[1], get(value, mapField(p->args[0])), env);
            break;
        default:
            break;
        }
    }
    Value sequence(const Nodes& nodes, Scope& env) {
        Value result;
        for (auto& x : nodes)
            result = eval(x, env);
        return result;
    }
    Value clauses(const Clauses& rows, const Values& inputs, Scope& outer,
                  const Expr* control = nullptr) {
        Scope exits;
        Value result;
        auto before = uses;
        Counts maximum;
        for (size_t n = 0; n < rows.size(); ++n) {
            const auto& row = rows[n];
            uses = before;
            auto env = outer;
            for (size_t i = 0; i < row.patterns.size(); ++i)
                bind(row.patterns[i], inputs.at(i), env);
            for (auto& guard : row.guards)
                sequence(guard, env);
            joinInto(result, sequence(row.body, env));
            accumulate(maximum, uses);
            if (control)
                for (const auto& join : control->merges)
                    if (auto it = join.inputs.find(n); it != join.inputs.end())
                        joinInto(exits[join.binding], env[it->second]);
        }
        if (!rows.empty())
            uses = std::move(maximum);
        for (auto& [binding, sources] : exits)
            joinInto(outer[binding], sources);
        return result;
    }
    Value closure(const Expr& e, const Scope& env) {
        Value value{{Source::Lambda, current->function, &e}};
        // Binding identities distinguish a capture in one clause from
        // both a parameter in another and a shadow inside a nested lambda.
        auto& bindings = freeVariables[&e];
        walk(e.clauses, [&](const Node& x) {
            if (x->op == Op::Var && env.contains(x->binding))
                bindings.insert(x->binding);
        });
        for (auto binding : bindings) {
            auto it = env.find(binding);
            if (it == env.end())
                continue;
            auto& captured = it->second;
            for (auto& s : captured)
                if (!current->observing && s.kind == Source::Parameter)
                    contracts[s.owner].captured.insert(s.parameter);
            put(value, {Field::Capture, {}, &e, {}, binding}, captured);
        }
        return value;
    }
    Scope captures(const Value& value, const Expr& lambda) {
        Scope fields;
        for (auto binding : freeVariables[&lambda])
            fields.emplace(binding, get(value, {Field::Capture, {}, &lambda, {}, binding}));
        return fields;
    }

    // Replay a latent target with its actual captures. New parameter slots
    // belong to the future caller, distinct from enclosing captured inputs.
    const Context* latent(EffectCall& edge, const Source& s, const Value& value,
                          const std::string& path = {},
                          const std::set<const Expr*>& expanding = {}) {
        if (!edge.origin)
            edge.origin = s.origin;
        if (s.anyField) {
            edge.unknown = "widened returned callback path";
            return nullptr;
        }
        if (s.kind == Source::Parameter || s.kind == Source::Unknown) {
            symbolicCall(edge, s);
            return nullptr;
        }
        auto ref = s.kind == Source::Ref;
        auto* f = ref ? s.origin->target : s.owner;
        if (f->external || !graph.roots.contains(f)) {
            edge.unknown = "unverified callback " + f->name();
            return nullptr;
        }
        auto& rows = ref ? f->clauses : s.origin->clauses;
        auto& params = rows.front().patterns;
        if (path.empty() && !params.empty()) {
            edge.unknown = "unknown process entry arity";
            return nullptr;
        }
        if (ref && params.empty() && (path.empty() || !carriesFunctions(f->sig->output))) {
            edge.targets.try_emplace(graph.roots.at(f), s.argument ? s.argument : s.origin);
            return nullptr;
        }
        Context target{f, ref ? nullptr : s.origin, Effect::Runtime};
        target.observing = true;
        if (!ref) {
            auto projected = value;
            for (auto& field : s.path)
                projected = get(projected, field);
            target.captures = captures(projected, *s.origin);
        }
        auto type = unmode(s.origin->type);
        for (size_t i = 0; i < params.size(); ++i) {
            auto& arg = target.arguments.emplace_back();
            auto input = ref ? f->sig->inputs[i] : type->args.at(i);
            Source formal{Source::Parameter, f, params[i].get(), i};
            formal.symbol = path + ".arg" + std::to_string(i + 1);
            formal.expansions.assign(expanding.begin(), expanding.end());
            parameterSources(arg, std::move(formal), input);
        }
        auto it = schedule(std::move(target));
        edge.targets.try_emplace(it->second, s.argument ? s.argument : s.origin);
        return &it->first;
    }

    using Latent = std::map<std::string, EffectCall>;

    // A missing target also lacks evidence for the callable values it
    // might return. Preserve all known paths when joining with a verified
    // alternative, even if that alternative has a pure nested callback.
    void unknownSlots(Latent& out, const Ty& type, const std::string& prefix, const Expr* origin,
                      const std::string& reason, const std::vector<Field>& projection = {}) {
        if (!type || !contains(type, K::Fun))
            return;
        Value slots;
        Source source{Source::Parameter, current->function, origin};
        source.symbol = "⊤";
        parameterSources(slots, std::move(source), type);
        for (auto& slot : slots) {
            if (slot.path.size() < projection.size() ||
                !std::equal(projection.begin(), projection.end(), slot.path.begin(), reaches))
                continue;
            auto fn = unmode(slot.symbolType);
            if (fn->kind != K::Fun)
                continue;
            auto path = effectPath(prefix, slot.path);
            auto& edge = out[path + ".call"];
            edge.origin = origin;
            edge.unknown = reason;
            if (!fn->args.empty())
                unknownSlots(out, fn->args.back(), path + ".result", origin, reason);
        }
    }

    void latentCalls(Latent& out, const Value& value, const Ty& output, const std::string& prefix,
                     std::set<const Expr*>& expanding) {
        if (!carriesFunctions(output))
            return;
        for (auto& s : value) {
            auto path = effectPath(prefix, s.path);
            if (path.empty())
                continue;
            // Clause joins can also carry the unmatched aggregate. A
            // function-valued result cannot expose fields of that aggregate.
            if (!s.path.empty() && unmode(output)->kind == K::Fun)
                continue;
            // The open-map fallback is for projections. Only its fields can
            // be invoked, never the map itself.
            if (!s.anyField && s.symbolType &&
                (!carriesFunctions(s.symbolType) || unmode(s.symbolType)->kind == K::Map))
                continue;
            if ((s.anyField || (s.kind == Source::Unknown && s.path.empty())) &&
                contains(output, K::Fun)) {
                unknownSlots(out, output, prefix, s.origin,
                             s.anyField ? "widened returned callback path" : "unverified callback");
                continue;
            }
            auto& edge = out[path + ".call"];
            bool concrete = s.kind == Source::Ref || s.kind == Source::Lambda;
            if (concrete && !expanding.insert(s.origin).second) {
                edge.origin = s.origin;
                edge.unknown = "recursive callback path";
                unknownSlots(out, output, prefix, s.origin, edge.unknown, s.path);
                continue;
            }
            auto* ctx = latent(edge, s, value, path, expanding);
            if (ctx) {
                auto result = ctx->lambda ? unmode(ctx->lambda->type)->args.back()
                                          : ctx->function->sig->output;
                latentCalls(out, results[*ctx], result, path + ".result", expanding);
            } else if (s.kind == Source::Parameter && !s.anyField) {
                auto type = unmode(s.symbolType);
                if (!type || type->kind != K::Fun || type->args.empty() ||
                    !contains(type->args.back(), K::Fun))
                    continue;
                Source next{Source::Parameter, s.owner, s.origin, s.parameter, true};
                next.symbol = s.symbol + ".result";
                Value slots;
                parameterSources(slots, std::move(next), type->args.back());
                latentCalls(out, slots, type->args.back(), path + ".result", expanding);
            } else if (!edge.unknown.empty()) {
                // The external reference's own result may have been
                // weakened to term(). Use the enclosing result shape to
                // locate the paths, never to claim trust in this target.
                unknownSlots(out, output, prefix, s.origin, edge.unknown, s.path);
            }
            if (concrete)
                expanding.erase(s.origin);
        }
    }

    void returnedCalls(const Value& value) {
        // A saved callable may have zero current calls. Preserve which
        // returned field (or captured field) carries the future obligation.
        for (auto& s : value) {
            if (s.kind == Source::Lambda)
                contracts[s.owner].escapingLambdas.insert(s.origin->valueId);
            if (s.kind != Source::Parameter || s.owner != current->function || s.onResult ||
                !s.symbolType)
                continue;
            // A fallback clause can carry alternatives already removed
            // by a preceding tuple pattern. Match the returned callable's
            // shape, keeping captures of that callable.
            auto output = unmode(current->function->sig->output);
            if (output->kind == K::Fun && !s.path.empty() && s.path.front().kind != Field::Capture)
                continue;
            contracts[s.owner].results.insert(
                retainedIn(callbackSlot(s.parameter, s.parameterPath), s));
            if (unmode(s.symbolType)->kind != K::Fun)
                continue;
            uses[accessKey(s, CallbackAccess::Transfer)] = 1;
            std::string path = "result";
            for (auto& field : s.path)
                path = field.kind == Field::Capture ? path + ".capture" : effectPath(path, {field});
            contracts[s.owner].forwards[{s.symbol, "return", path, once(s.symbolType)}] = 1;
        }
        Latent returned;
        std::set<const Expr*> expanding;
        auto output = current->function->sig->output;
        latentCalls(returned, value, output, "result", expanding);
        if (returned.empty())
            unknownSlots(returned, output, "result",
                         current->function->clauses.front().body.back().get(),
                         "unresolved returned function");
        graph.contexts[currentId].returned = std::move(returned);
    }

    // G(fun work/0) applies G. Only G decides whether work executes. Keep
    // work's latent effect in the interface even when G is still symbolic.
    void suppliedCalls(const Source& receiver, const Values& args, const Expr& call) {
        if (receiver.symbol == "⊤")
            return;
        auto type = unmode(receiver.symbolType);
        for (size_t i = 0; i < args.size(); ++i) {
            if (args[i].empty())
                continue;
            auto input = call.op == Op::Apply ? call.args.at(i + 1)->type
                         : type && type->kind == K::Fun && type->args.size() > i + 1 ? type->args[i]
                                                                                     : Ty{};
            if (!carriesFunctions(input))
                continue;
            // schedule() can reallocate graph.contexts.
            auto supplied = std::move(graph.contexts[currentId].arguments[&call]);
            auto path = receiver.symbol + ".call.arg" + std::to_string(i + 1);
            std::set<const Expr*> expanding(receiver.expansions.begin(), receiver.expansions.end());
            latentCalls(supplied, args[i], input, path, expanding);
            graph.contexts[currentId].arguments[&call] = std::move(supplied);
        }
    }

    void childCalls(const Expr& e, const Values& args) {
        EffectCall child;
        if (args.size() == 1) {
            for (auto& s : args.front())
                if (s.path.empty())
                    latent(child, s, args.front());
        } else if (e.args[0]->op == Op::Atom && e.args[1]->op == Op::Atom) {
            auto list = e.args[2];
            int arity = 0;
            while (list->op == Op::Cons) {
                ++arity;
                list = list->args[1];
            }
            auto* f = program.lookup(e.args[0]->text, {e.args[1]->text, arity});
            if (list->op == Op::Nil && f && f->exported && graph.roots.contains(f)) {
                // List elements share one slot. Each formal can conservatively
                // receive any of the supplied callback values.
                Context target{f, nullptr, Effect::Runtime,
                               Values(arity, get(args[2], {Field::Item}))};
                target.observing = true;
                child.targets.emplace(schedule(std::move(target))->second, nullptr);
            }
        }
        if (child.targets.empty() && child.symbols.empty() && child.unknown.empty())
            child.unknown = "unresolved process entry";
        graph.contexts[currentId].spawned.emplace(&e, std::move(child));
    }

    void require(const Source& s, Effect effect, const Expr& call) {
        if (!s.onResult)
            accumulate(uses, {{{s.owner, s.parameter, s.parameterPath, once(s.parameterType)}, 1}},
                       &call);
        auto& list = contracts[s.owner].requirements;
        auto duplicate = [&](const CallbackRequirement& r) {
            return r.parameter == s.parameter && r.onResult == s.onResult && r.effect == effect &&
                   r.call.str() == call.loc.str();
        };
        if (!std::ranges::any_of(list, duplicate))
            list.push_back({s.parameter, effect, call.loc, current->function->name(), s.onResult});
    }
    void evidence(const Source& s, Effect effect, const Expr& call, const std::string& target) {
        auto& list = contracts[s.owner].evidence;
        auto& arg = s.argument ? s.argument->loc : s.origin->loc;
        auto duplicate = [&](const CallbackEvidence& r) {
            return r.effect == effect && r.target == target && r.argument.str() == arg.str() &&
                   r.call.str() == call.loc.str();
        };
        if (!std::ranges::any_of(list, duplicate))
            list.push_back({arg, call.loc, effect, target});
    }

    // Simulate an unchecked caller at an escape boundary. This catches
    // returning fun diff/1 or hiding it in a closure or aggregate even when
    // diff/1 itself is private.
    void escape(const Value& value, const Expr& at) {
        if (current->observing)
            return;
        if (auto ref = checkedReference(value))
            checkedEscape(*ref, at);
        for (auto s : value) {
            if (s.kind == Source::Lambda)
                contracts[s.owner].uncheckedLambdas.insert(s.origin->valueId);
            if (s.kind == Source::Parameter && !s.onResult && once(s.parameterType))
                fail(at.loc, "E_ONCE: unchecked code may invoke this callback more than once");
            if (std::ranges::any_of(s.path, [](auto& p) { return p.kind == Field::Capture; }))
                continue;
            auto t = unmode(s.kind == Source::Parameter && !s.onResult ? s.parameterType
                                                                       : s.origin->type);
            if (t && t->kind == K::Fun && restricted(t))
                fail(at.loc,
                     "E_CALLBACK_PERMISSION: resource callback cannot escape to unchecked code");
            if (s.kind != Source::Ref && s.kind != Source::Lambda)
                continue;
            auto item = value;
            for (auto& field : s.path)
                item = get(item, field);
            auto arity = s.kind == Source::Ref ? s.origin->target->sig->inputs.size()
                                               : s.origin->clauses.front().patterns.size();
            invoke(s, item, Values(arity, unknown(at)), at, Effect::Runtime, true);
        }
    }

    // An operation may be abstract while the callback source is known.
    // Keep the dependency in the interface and use its guaranteed bound
    // when checking this definition. A concrete clone follows the actual
    // checked clauses through call() and enqueue() instead.
    void forward(const Expr& call, const Value& value, Ty formal, size_t argument,
                 const std::string& operation) {
        if (current->observing)
            return;
        std::map<std::string, Counts> choices;
        for (const auto& s : value) {
            auto slot = formal;
            auto path = "arg" + std::to_string(argument + 1);
            bool capture = false;
            for (const auto& field : s.path) {
                if (field.kind == Field::Capture) {
                    capture = true;
                    break;
                }
                path = effectPath(path, {field});
                if (slot)
                    slot = projectedType(slot, field);
            }
            bool single = !s.anyField && slot && once(slot);
            if (s.kind == Source::Parameter) {
                auto t = unmode(s.symbolType);
                if (!t || t->kind != K::Fun)
                    continue;
                CallbackForward route{s.symbol, operation, path + (capture ? ".capture" : ""),
                                      single};
                // Count forwarding separately. One unresolved transfer and
                // two sequential transfers can have the same call bound.
                Parameter sent{s.owner, s.parameter, s.parameterPath, false, route};
                accumulate(choices[path], {{sent, 1}});
                if (s.onResult || capture)
                    continue;
                Parameter key{s.owner, s.parameter, s.parameterPath, once(s.parameterType)};
                accumulate(choices[path], {{key, single ? 1u : 2u}});
            } else if (!capture && s.kind == Source::Lambda) {
                accumulate(choices[path], {{closureKey(s), single ? 1u : 2u}});
                // Invocation can enter a wrapper that calls its captures
                // several times. Count the wrapper body, without adding a
                // speculative current-effect edge for a latent argument.
                auto item = value;
                for (auto& field : s.path)
                    item = get(item, field);
                auto arity = s.origin->clauses.front().patterns.size();
                Context wrapper{s.owner, s.origin, Effect::Runtime, Values(arity, unknown(call)),
                                captures(item, *s.origin)};
                auto it = schedule(std::move(wrapper));
                auto counts = summaries[it->first];
                if (!single)
                    for (auto& [_, count] : counts)
                        if (count)
                            count = 2;
                accumulate(choices[path], counts);
            }
        }
        // Different arguments and fields can carry aliases of one source.
        // Alternative targets in a single field are mutually exclusive.
        for (auto& [_, counts] : choices)
            accumulate(uses, counts, &call);
    }

    Value invoke(const Source& s, const Value& value, const Values& args, const Expr& call,
                 Effect effect, bool escapes = false) {
        auto& supplied = s.argument ? *s.argument : *s.origin;
        // Widening aggregate positions retains all callable identities.
        // Applying the union still checks each target, including recursive
        // closure captures. Only an untraceable target is unknown here.
        if (!escapes && (s.kind == Source::Parameter || s.kind == Source::Unknown))
            symbolicCall(graph.contexts[currentId].calls[&call], s);
        if (s.kind == Source::Parameter || s.kind == Source::Unknown) {
            if (!escapes && s.kind == Source::Parameter)
                suppliedCalls(s, args, call);
            if (s.kind == Source::Parameter && !current->observing) {
                require(s, effect, call);
                auto receiver = unmode(s.parameterType);
                if (!s.onResult && receiver && receiver->kind == K::Fun &&
                    receiver->args.size() == args.size() + 1) {
                    for (size_t i = 0; i < args.size(); ++i)
                        forward(call, args[i], receiver->args[i], i, s.symbol + ".call");
                }
            } else if (effect != Effect::Runtime)
                rejectInvocation(effect, supplied, call,
                                 "unverified function value cannot establish callback evidence",
                                 "unverified callback");
            if (s.kind == Source::Unknown || s.owner->exported)
                for (auto& arg : args)
                    escape(arg, call);
            if (!carriesFunctions(call.type))
                return {};
            auto returned = s;
            returned.onResult = true;
            if (s.kind == Source::Parameter) {
                // Descend the original formal type for each higher-order
                // result. An open value without a callable domain cannot
                // justify unbounded chains of inferred result projections.
                auto type = unmode(s.symbolType);
                if (type && type->kind == K::Fun && !type->args.empty()) {
                    projectSymbol(returned, s.symbol + ".result");
                    // Decompose the result before pattern matching. In a
                    // union each arm has its own callable slots, possibly
                    // at different depths. Reuse the checked type nodes so
                    // repeated passes produce identical context keys.
                    Value fields;
                    parameterSources(fields, std::move(returned), type->args.back());
                    return fields;
                } else {
                    returned.symbol = "⊤";
                    returned.symbolType.reset();
                }
            }
            return {returned};
        }
        bool ref = s.kind == Source::Ref;
        if (!ref && !escapes && !current->observing)
            accumulate(uses, {{closureKey(s), 1}}, &call);
        auto* f = ref ? s.origin->target : s.owner;
        auto arity = ref ? f->sig->inputs.size() : s.origin->clauses.front().patterns.size();
        if (arity != args.size()) {
            // A candidate at a different arity cannot enter this body.
            if (effect != Effect::Runtime)
                rejectInvocation(effect, supplied, call, "cannot establish callback arity",
                                 ref ? f->name() : "anonymous callback");
            if (!escapes)
                graph.contexts[currentId].calls[&call].unknown = "unknown callback arity";
            return {};
        }
        if (s.anyField && !ref && effect == Effect::Total && !freeVariables[s.origin].empty())
            rejectInvocation(effect, supplied, call,
                             "cannot establish termination of a recursive closure",
                             "anonymous callback");
        if (ref && (f->external || (effect == Effect::Total && f->mode != Mode::Total))) {
            if (effect != Effect::Runtime)
                rejectInvocation(effect, supplied, call,
                                 "callback " + f->name() + " lacks checked " +
                                     std::string(callbackEffectName(effect)) + " evidence",
                                 f->name());
            for (auto& arg : args)
                escape(arg, call);
            if (!escapes)
                graph.contexts[currentId].calls[&call].unknown = "unverified callback " + f->name();
            return carriesFunctions(call.type) ? unknown(call) : Value{};
        }
        auto target = ref ? f->name() : "anonymous function at " + s.origin->loc.str();
        if (!current->observing)
            evidence(s, effect, call, target);
        Context callee{f, ref ? nullptr : s.origin, ref ? std::max(effect, declared(*f)) : effect,
                       args};
        if (!ref)
            callee.captures = captures(value, *s.origin);
        if (effect != Effect::Runtime && (!ref || declared(*f) == Effect::Runtime)) {
            callee.supplied = &supplied;
            callee.called = &call;
        }
        callee.escapes = escapes;
        return enqueue(std::move(callee), escapes ? nullptr : &call, &supplied);
    }

    Values arguments(const Nodes& xs, size_t start, Scope& env) {
        Values args;
        for (size_t i = start; i < xs.size(); ++i) {
            Value value;
            for (auto s : eval(xs[i], env)) {
                if (!s.argument)
                    s.argument = xs[i].get();
                value.insert(std::move(s));
            }
            args.push_back(std::move(value));
        }
        return args;
    }
    // Keep both the formal slot and the actual environments. Whether a
    // projection requires this evidence depends on the owner's lifetime.
    void recordProjection(const Expr& e, const Value& value) {
        auto& proof = contracts[current->function].projections[e.valueId];
        for (const auto& source : value) {
            if (source.anyField || source.kind == Source::Unknown) {
                proof.unknown = true;
            } else if (source.kind == Source::Lambda) {
                proof.closures.insert({source.owner, source.origin->valueId});
            } else if (source.kind == Source::Parameter) {
                auto slot = callbackSlot(source.parameter, source.parameterPath);
                if (source.onResult || slot.fields.size() != source.parameterPath.size())
                    proof.unknown = true;
                else
                    proof.inputs[source.owner].insert(std::move(slot));
            }
        }
    }

    Value call(const Expr& e, const Values& args) {
        if (e.target && !e.target->external) {
            for (size_t i = 0; !current->observing && i < args.size(); ++i) {
                if (e.target->exported && !e.module.empty())
                    if (auto ref = checkedReference(args[i]))
                        checkedEscape(*ref, *e.args[i]);
                checkCallback(e.target->sig->inputs[i], args[i], *e.args[i]);
            }
            auto effect = declared(*e.target);
            if (current->effect == Effect::Total && effect != Effect::Total)
                effectError(e, "unverified call to " + e.target->name(), e.target->name());
            Context callee{e.target, nullptr, std::max(effect, current->effect), args};
            if (effect == Effect::Runtime && current->called) {
                callee.called = current->called;
                callee.supplied = current->supplied;
            }
            return enqueue(std::move(callee), &e);
        }
        if (!e.target && e.module == "ebi")
            return {};
        if (e.abstractCall) {
            const auto operation = callName(e);
            if (current->effect != Effect::Runtime)
                effectError(e, "unverified call to " + operation, operation);
            for (size_t i = 0; i < args.size(); ++i) {
                auto& formal = e.abstractCall->inputs.at(i);
                if (!current->observing)
                    checkCallback(formal, args[i], *e.args[i]);
                forward(e, args[i], formal, i, operation);
            }
            return carriesFunctions(e.type) ? unknown(e) : Value{};
        }
        auto primitive = builtinEffect(e);
        if (primitive == BuiltinEffect::RuntimeData) {
            if (current->effect == Effect::Total)
                effectError(e, "operation lacks a total model: " + e.module + ":" + e.text);
            Value out;
            if (e.text == "map" || e.text == "filter") {
                // Every reached element executes the callback. Count at most
                // two applications because the upper-bound lattice saturates.
                auto data = unmode(e.args[1]->type);
                auto limit = data->args.size() == 2 ? upper(data->args[0]) : std::nullopt;
                Values items{get(args[1], {Field::Item})};
                Value transformed;
                if (limit && *limit == 0)
                    graph.contexts[currentId].calls.try_emplace(&e);
                for (unsigned i = 0; i < 2 && (!limit || i < *limit); ++i) {
                    auto before = uses;
                    Counts maximum;
                    for (auto& fn : args[0]) {
                        if (!fn.path.empty())
                            continue;
                        uses = before;
                        joinInto(transformed, invoke(fn, args[0], items, e, current->effect));
                        accumulate(maximum, uses);
                    }
                    accumulate(uses, maximum);
                }
                if (e.text == "filter")
                    return args[1];
                put(out, {Field::Item}, transformed, e.type);
            }
            if (e.text == "fill")
                put(out, {Field::Item}, args[1], e.type);
            if (e.text == "from_tuple")
                put(out, {Field::Item}, get(args[0], {Field::Tuple}), e.type);
            if (e.text == "get")
                return get(args[0], {Field::Item});
            if (e.text == "at")
                put(out, tupleField({1}), get(args[0], {Field::Item}), e.type);
            if (e.text == "sub")
                return args[0];
            if (e.text == "checked_sub")
                put(out, tupleField({1}), args[0], e.type);
            if (!out.empty())
                return out;
            return carriesFunctions(e.type) ? unknown(e) : Value{};
        }
        auto& n = e.text;
        if (primitive != BuiltinEffect::Pure) {
            if (current->effect != Effect::Runtime)
                effectError(e,
                            "effectful or unverified call to " +
                                (e.module.empty() ? "" : e.module + ":") + n,
                            callName(e));
            for (auto& arg : args)
                escape(arg, e);
            if (primitive == BuiltinEffect::Spawn)
                childCalls(e, args);
            return carriesFunctions(e.type) ? unknown(e) : Value{};
        }
        if (current->lambda && current->effect == Effect::Total && !current->function->pure() &&
            !n.starts_with("is_") && n != "length" && n != "byte_size" && n != "abs" &&
            n != "max" && n != "min")
            effectError(e, "callback operation cannot be proved total: " + n);
        if (n == "hd")
            return get(args[0], {Field::Item});
        if (n == "tl")
            return args[0];
        if (n == "map_get")
            return get(args[1], mapField(e.args[0]));
        if (n == "throw" || n == "error")
            for (auto& arg : args)
                escape(arg, e);
        if (n == "tuple_to_list" || n == "list_to_tuple") {
            Value result;
            if (n == "tuple_to_list")
                put(result, {Field::Item}, get(args[0], {Field::Tuple}), e.type);
            else
                put(result, {Field::Tuple}, get(args[0], {Field::Item}), e.type);
            return result;
        }
        if (n == "element" && e.args[0]->type->kind == K::Integer) {
            auto i = lower(e.args[0]->type);
            if (i && *i > 0 && i->fits_uint_p()) {
                auto value = get(args[1], tupleField({static_cast<unsigned>(i->get_ui() - 1)}));
                if (e.recordField && contains(e.type, K::Fun))
                    recordProjection(e, value);
                return value;
            }
        }
        if (n == "element")
            return get(args[1], {Field::Tuple});
        if (n == "max" || n == "min") {
            auto result = args[0];
            joinInto(result, args[1]);
            return result;
        }
        return carriesFunctions(e.type) ? unknown(e) : Value{};
    }

    // Anonymous callbacks defined in runtime functions are not sent to
    // Rocq. Establish totality locally only for operations whose safety
    // follows from the checked types. A pure-only callback may still throw.
    void checkLambdaOperation(const Expr& e, const Scope& env) {
        if (!current->lambda || current->effect != Effect::Total || current->function->pure())
            return;
        switch (e.op) {
        case Op::Match:
            if (e.args[0]->op != Op::Var || env.contains(e.args[0]->binding))
                effectError(e, "possibly failing pattern in callback");
            break;
        case Op::BinaryOp:
            if (e.text == "div" || e.text == "rem") {
                auto t = base(e.args[1]->type);
                if ((!lower(t) || *lower(t) <= 0) && (!upper(t) || *upper(t) >= 0))
                    effectError(e, "callback may divide by zero");
            }
            if (e.text == "/" || e.text == "bsl" || e.text == "bsr" || contains(e.type, K::Float))
                effectError(e, "callback arithmetic lacks a total model");
            break;
        case Op::Float:
        case Op::Map:
        case Op::Binary:
        case Op::Try:
        case Op::Catch:
        case Op::Comprehension:
            effectError(e, "callback outside the total fragment");
            break;
        default:
            break;
        }
    }

    Value eval(const Node& x, Scope& env) {
        auto& e = *x;
        auto& xs = e.args;
        checkLambdaOperation(e, env);
        if (e.stack)
            effectError(e, "explicit stack allocation");
        switch (e.op) {
        case Op::Var: {
            auto it = env.find(e.binding);
            if (it != env.end()) {
                Value result;
                for (auto source : it->second) {
                    // Refine only the current aggregate path. The original
                    // input and invocation identities must survive a match.
                    if (!source.anyField && !source.path.empty()) {
                        Path prefix;
                        for (const auto& field : source.path) {
                            if (field.kind != Field::Tuple || !field.position)
                                break;
                            prefix.push_back(*field.position);
                        }
                        if (!refinePath(e.type, prefix))
                            continue;
                        for (size_t i = 0; i < prefix.size(); ++i)
                            source.path[i].position = std::move(prefix[i]);
                    }
                    if (callable(source) &&
                        uses.contains(accessKey(source, CallbackAccess::Transfer)))
                        uses[accessKey(source, CallbackAccess::Copy)] = 1;
                    result.insert(std::move(source));
                }
                return result;
            }
            return carriesFunctions(e.type) ? unknown(e) : Value{};
        }
        case Op::Ref:
            if (!current->observing && current->function->pure() && !e.target->pure())
                unverifiedRef = {&e, currentId};
            return {{Source::Ref, current->function, &e}};
        case Op::Lambda:
            return closure(e, env);
        case Op::Apply: {
            auto f = eval(xs[0], env);
            auto args = arguments(xs, 1, env);
            auto type = unmode(xs[0]->type);
            if (!current->observing)
                checkCallback(type, f, *xs[0]);
            if (!current->observing && type && type->kind == K::Fun &&
                type->args.size() == args.size() + 1)
                for (size_t i = 0; i < args.size(); ++i)
                    checkCallback(type->args[i], args[i], *xs[i + 1]);
            Value result;
            bool found = false;
            auto before = uses;
            Counts maximum;
            for (auto& s : f) {
                if (!s.path.empty())
                    continue;
                found = true;
                uses = before;
                joinInto(result, invoke(s, f, args, e, current->effect));
                accumulate(maximum, uses);
            }
            if (found)
                uses = std::move(maximum);
            if (!found && current->effect != Effect::Runtime)
                unresolved = {&e, currentId};
            // A callee's return set can still be empty in early iterations.
            // Diagnose a missing target only after reaching the fixed point.
            if (!found)
                graph.contexts[currentId].calls[&e].unknown = "unresolved callback";
            if (!current->observing && !found)
                for (auto& arg : args)
                    if (auto ref = checkedReference(arg)) {
                        unknownArgument = ref;
                        unknownCaller = &e;
                    }
            return result;
        }
        case Op::Call:
            return call(e, arguments(xs, 0, env));
        case Op::Match: {
            auto result = eval(xs[1], env);
            bind(xs[0], result, env);
            return result;
        }
        case Op::Tuple: {
            Value result;
            for (size_t i = 0; i < xs.size(); ++i)
                put(result, tupleField(tuplePosition(e, i)), eval(xs[i], env), e.type);
            return result;
        }
        case Op::Cons: {
            Value result;
            put(result, {Field::Item}, eval(xs[0], env), e.type);
            joinInto(result, eval(xs[1], env));
            return result;
        }
        case Op::Map: {
            Value result;
            for (auto& field : xs) {
                if (field->op != Op::Field)
                    result = eval(field, env);
                else {
                    put(result, {Field::MapKey}, eval(field->args[0], env), e.type);
                    put(result, mapField(field->args[0]), eval(field->args[1], env), e.type);
                }
            }
            return result;
        }
        case Op::Case:
            return clauses(e.clauses, {eval(xs[0], env)}, env, &e);
        case Op::If:
            return clauses(e.clauses, {}, env, &e);
        case Op::Block:
            return sequence(xs, env);
        case Op::Receive: {
            effectError(e, "message receive", "receive");
            auto before = uses;
            auto result = clauses(e.clauses, {unknown(e)}, env);
            if (!xs.empty()) {
                auto received = std::move(uses);
                uses = std::move(before);
                joinInto(result, sequence(xs, env));
                accumulate(uses, received);
            }
            return result;
        }
        case Op::Try: {
            auto scope = env;
            auto result = eval(xs[0], scope);
            if (!e.clauses.empty())
                result = clauses(e.clauses, {result}, scope);
            joinInto(result, clauses(xs[1]->clauses, {unknown(e)}, env));
            if (xs.size() == 3)
                eval(xs[2], env);
            return result;
        }
        case Op::Catch: {
            auto scope = env;
            auto result = eval(xs[0], scope);
            if (carriesFunctions(e.type))
                joinInto(result, unknown(e));
            return result;
        }
        case Op::Comprehension: {
            auto scope = env;
            Counts before;
            for (size_t i = 1; i < xs.size(); ++i) {
                auto& q = xs[i];
                if (q->op != Op::Generate)
                    eval(q, scope);
                else {
                    auto items = eval(q->args[1], scope);
                    if (i == 1)
                        before = std::exchange(uses, {});
                    bind(q->args[0], get(items, {Field::Item}), scope);
                }
            }
            Value result;
            put(result, {Field::Item}, eval(xs[0], scope), e.type);
            auto repeated = uses;
            accumulate(uses, repeated, &e);
            accumulate(uses, before, &e);
            return result;
        }
        case Op::BinaryOp: {
            auto lhs = eval(xs[0], env);
            auto rhs = eval(xs[1], env);
            if (e.text == "!") {
                effectError(e, "message send", "send");
                escape(rhs, e);
                return rhs;
            }
            if (e.text == "++")
                joinInto(lhs, rhs);
            if (e.text == "++" || e.text == "--")
                return lhs;
            return {};
        }
        default:
            sequence(xs, env);
            return {};
        }
    }

    bool iterate() {
        active.clear();
        work.clear();
        // During discovery a previously unseen callee has no result yet.
        // Only the last iteration may publish edges or unknowns.
        graph = {};
        parents.clear();
        contracts.clear();
        unresolved = unverifiedRef = {};
        unknownArgument = unknownCaller = nullptr;
        for (auto f : program.order) {
            Context root{f, nullptr, declared(*f)};
            for (size_t i = 0; i < f->sig->inputs.size(); ++i) {
                auto& arg = root.arguments.emplace_back();
                parameterSources(arg,
                                 {Source::Parameter, f, f->clauses.front().patterns[i].get(), i},
                                 f->sig->inputs[i]);
                if (contains(f->sig->inputs[i], K::Fun))
                    contracts[f].maximumCalls.try_emplace(i, 0);
            }
            root.escapes = f->exported;
            contracts[f].pure = root.effect != Effect::Runtime;
            graph.roots.emplace(f, schedule(std::move(root))->second);
        }
        bool changed = false;
        while (!work.empty()) {
            current = &work.front()->first;
            currentId = work.front()->second;
            work.pop_front();
            auto& f = *current->function;
            auto& rows = current->lambda ? current->lambda->clauses : f.clauses;
            if (current->effect == Effect::Pure && !current->lambda &&
                (resourceType(f.sig->output) || std::ranges::any_of(f.sig->inputs, resourceType)))
                effectError(*rows.front().body.back(),
                            "manual resource operation or implicit cleanup");
            auto env = current->captures;
            uses.clear();
            auto returned = clauses(rows, current->arguments, env);
            auto& result = results[*current];
            auto old = result.size();
            joinInto(result, returned);
            changed |= old != result.size();
            if (current->lambda)
                for (const auto& item : result)
                    if (item.kind == Source::Lambda && item.owner == &f)
                        contracts[&f].returnedByLambda.insert(item.origin->valueId);
            if (current->observing)
                continue;
            if (currentId == graph.roots.at(&f))
                returnedCalls(result);
            if (!current->lambda)
                checkCallback(f.sig->output, returned, *rows.front().body.back());
            for (auto& s : returned)
                if (s.kind == Source::Parameter && s.owner == &f && !current->lambda)
                    contracts[&f].returned.insert(s.parameter);
            if (current->escapes)
                escape(returned, *rows.front().body.back());
            auto& summary = summaries[*current];
            auto prev = summary;
            accumulate(summary, uses);
            changed |= prev != summary;
            if (!current->lambda) {
                auto& max = contracts[&f].maximumCalls;
                for (auto& [key, n] : summary) {
                    if (key.lambda || key.owner != &f)
                        continue;
                    if (key.access) {
                        contracts[&f].access[callbackSlot(key.index, key.field)].insert(
                            *key.access);
                        continue;
                    }
                    if (!key.route) {
                        auto& slot = contracts[&f].calls[callbackSlot(key.index, key.field)];
                        slot = std::max(slot, n);
                    }
                    auto& count = key.route ? contracts[&f].forwards[*key.route] : max[key.index];
                    count = std::max(count, n);
                }
            }
        }
        return changed;
    }

public:
    explicit Analysis(Program& p) : program(p) {}
    EffectGraph run() {
        size_t iterations = 1;
        while (iterate()) {
            ++iterations;
        }
        graph.iterations = iterations;
        if (unknownArgument)
            checkedEscape(*unknownArgument, *unknownCaller);
        if (unresolved.expr)
            reject(Effect::Total, *unresolved.expr, *unresolved.expr,
                   "missing evidence for an indirect callback",
                   chain(unresolved, "unresolved callback", nullptr, true));
        if (auto* ref = unverifiedRef.expr)
            fail(ref->loc, "E_TOTAL_CALLBACK: cannot model unverified function value " +
                               ref->target->name() +
                               chain(unverifiedRef, "reference to " + ref->target->name()));
        for (auto f : program.order) {
            auto& contract = contracts[f];
            for (const auto& [slot, access] : contract.access) {
                using enum CallbackAccess;
                receiverModes(f->sig->inputs.at(slot.parameter), slot.fields, [&](Permission mode) {
                    if ((access.contains(Transfer) && mode != Permission::Own) ||
                        (access.contains(Exclusive) && mode == Permission::Read))
                        fail(f->sig->loc,
                             "E_PERMISSION: callback " + std::to_string(slot.parameter + 1) +
                                 " requires more than its declared borrow in " + f->name());
                });
            }
            for (auto& r : contract.requirements)
                if (f->exported && r.effect != Effect::Runtime)
                    fail(f->loc, "E_CALLBACK_EXPORT: " + f->name() + " requires a checked " +
                                     std::string(callbackEffectName(r.effect)) +
                                     " callback at argument " + std::to_string(r.parameter + 1) +
                                     "; use -export_ebi\n" + r.call.str() +
                                     ": callback invoked here");
            f->callbacks = std::make_shared<CallbackContract>(std::move(contract));
        }
        return std::move(graph);
    }
};
} // namespace

std::optional<CallbackUse> CallbackContract::use(unsigned site, const CallbackSlot& slot,
                                                 const CallbackContract* receiver) const {
    auto matches = [&](const CallbackSlot& candidate) {
        return candidate.parameter == slot.parameter &&
               compatiblePaths(candidate.fields, slot.fields);
    };
    // Counts already include sequential calls in each possible execution.
    // Paths with different known discriminators are mutually exclusive.
    CallbackUse result;
    if (auto it = sites.find(site); it != sites.end()) {
        bool found = false;
        for (const auto& [source, value] : it->second) {
            if (!matches(source))
                continue;
            found = true;
            result.calls = std::max(result.calls, value.calls);
            result.access.insert(value.access.begin(), value.access.end());
            result.retained.insert(value.retained.begin(), value.retained.end());
        }
        if (found)
            return result;
    }
    if (!receiver)
        return {};
    for (const auto& [source, count] : receiver->calls)
        if (matches(source))
            result.calls = std::max(result.calls, count);
    for (const auto& [source, modes] : receiver->access)
        if (matches(source))
            result.access.insert(modes.begin(), modes.end());
    for (const auto& route : receiver->results)
        if (matches(route.source))
            result.retained.insert(route);
    return result;
}

EffectGraph checkCallbacks(Program& program) {
    return Analysis(program).run();
}

std::string dumpCallbacks(const Function& f) {
    if (!f.callbacks)
        return {};
    auto& c = *f.callbacks;
    std::ostringstream out;
    for (auto& r : c.requirements)
        out << "  callback parameter " << r.parameter + 1 << (r.onResult ? " result" : "")
            << " requires " << callbackEffectName(r.effect) << " called in " << r.owner << " at "
            << r.call.str() << '\n';
    for (auto& e : c.evidence)
        out << "  callback argument " << e.argument.str() << " -> " << e.target << " evidence "
            << callbackEffectName(e.effect) << " invoked at " << e.call.str() << '\n';
    for (auto& [i, n] : c.maximumCalls)
        out << "  callback parameter " << i + 1 << " maximum calls "
            << (n > 1 ? "many"
                : n   ? "1"
                      : "0")
            << '\n';
    for (auto i : c.returned)
        out << "  callback source parameter " << i + 1 << " returned\n";
    for (auto i : c.captured)
        out << "  callback source parameter " << i + 1 << " captured\n";
    for (auto& [route, count] : c.forwards)
        out << "  callback forward " << route.source << " -> " << route.operation << " "
            << route.argument << " bound=" << (route.single ? "one" : "dependent")
            << " transfers=" << (count > 1 ? "many" : "one") << '\n';
    return out.str();
}
} // namespace ebi
