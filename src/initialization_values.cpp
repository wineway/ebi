#include "initialization_values.hpp"

#include "ebi/numbers.hpp"

#include <bit>
#include <cmath>
#include <cstdlib>

namespace ebi::initialization {
Value Value::literal(const Node& node) {
    if (node->op == Op::Float) {
        Value value;
        // floatLiteral has already rounded f32 spellings in the checker.
        const auto number = std::strtod(node->text.c_str(), nullptr);
        if (std::isfinite(number)) {
            value.kind = Float;
            value.floatBits = std::bit_cast<uint64_t>(number);
        }
        return value;
    }
    Value value = scalar(Extent::known(literalBytes(node)), Bytes);
    std::string data;
    for (auto& segment : node->args) {
        if (segment->args.size() != 1 || !segment->text.empty() ||
            segment->args.front()->op != Op::Int)
            return value;
        mpz_class byte(segment->args.front()->text);
        if (byte < 0 || byte > 255)
            return value;
        data.push_back(static_cast<char>(byte.get_ui()));
    }
    value.bytes = std::move(data);
    return value;
}

Value Value::fromType(const Ty& type) {
    if (type) {
        auto t = base(type);
        if (t->kind == K::Literal)
            return atom(t->name);
        if (t->kind == K::Integer || t->kind == K::Range)
            return scalar({lower(t), upper(t)});
        if (t->kind == K::Binary)
            return scalar({0, {}}, Bytes);
    }
    return {};
}

Value State::resolved(const Value& value) const {
    if (auto fact = facts.find(value.size.symbol); fact != facts.end()) {
        // byte_size(B) shares the extent of B, never its value kind.
        if (value.kind == Value::Bytes && fact->second.kind == Value::Integer)
            return Value::scalar(fact->second.size, Value::Bytes);
        return fact->second;
    }
    return value;
}

Value State::lookup(const Node& x) const {
    auto it = bindings.find(x->binding);
    if (it != bindings.end() && (it->second.kind != Value::Unknown || it->second.size.symbol))
        return resolved(it->second);
    if (x->op == Op::Atom)
        return Value::atom(x->text);
    if (x->op == Op::Int)
        return Value::scalar(Extent::known(mpz_class(x->text)));
    if (x->op == Op::Float || x->op == Op::Binary)
        return Value::literal(x);
    return Value::fromType(x->type);
}

void State::limit(Value& v, const mpz_class& bound, bool atMost) {
    auto& endpoint = atMost ? v.size.hi : v.size.lo;
    if (!endpoint || (atMost ? bound < *endpoint : bound > *endpoint))
        endpoint = bound;
    if (v.size.symbol)
        facts.insert_or_assign(v.size.symbol, v);
}

Extent State::extent(const Extent& v) const {
    auto it = facts.find(v.symbol);
    if (it == facts.end() || it->second.kind != Value::Integer)
        return v;
    return it->second.size;
}

Coverage State::coverage(const Buffer& buffer) const {
    Coverage coverage(extent(buffer.capacity), buffer.origin, buffer.raw);
    for (auto& [start, count] : buffer.writes)
        coverage.write(extent(start), extent(count));
    return coverage;
}

Bounds State::fit(const Buffer& buffer, const Extent& start, const Extent& count) const {
    auto cap = extent(buffer.capacity);
    auto outcome = bounds(cap, start, count);
    if (outcome == Bounds::Unknown)
        for (auto& test : checks)
            if (test.matches(cap, start, count))
                return test.outcome;
    return outcome;
}

void State::record(const Buffer& buffer, const Extent& start, const Extent& count, Bounds status) {
    auto cap = extent(buffer.capacity);
    if (cap.identified() && start.identified() && count.identified())
        checks.push_back({cap, start, count, status});
    if (auto capacity = cap.exact()) {
        auto restrict = [&](const Extent& variable, const Extent& fixed) {
            if (!variable.symbol || !fixed.exact() || variable.exact())
                return;
            Value v = Value::scalar(variable);
            if (auto it = facts.find(variable.symbol); it != facts.end())
                v = it->second;
            limit(v, *capacity - *fixed.lo + (status == Bounds::Out), status == Bounds::In);
        };
        restrict(start, count);
        restrict(count, start);
    }
}

void State::constrain(Value& v, const Value& constant, bool positive, bool isBoolean) {
    const auto symbol = v.size.symbol;
    if (positive)
        v = constant;
    else if (constant.kind == Value::Atom && (isBoolean || (v.kind == Value::Unknown && symbol))) {
        // Only a boolean input may have a symbol without a numeric extent.
        if (constant.name == "true" || constant.name == "false")
            v = Value::atom(constant.name == "false" ? "true" : "false");
    } else if (constant.kind == Value::Integer && constant.size.exact() &&
               v.kind == Value::Integer) {
        if (v.size.lo == constant.size.lo)
            ++*v.size.lo;
        if (v.size.hi == constant.size.hi)
            --*v.size.hi;
        if ((!v.size.lo || *v.size.lo < *constant.size.lo) &&
            (!v.size.hi || *v.size.hi > *constant.size.hi))
            v.excluded.push_back(*constant.size.lo);
    }
    if (symbol)
        facts.insert_or_assign(symbol, v);
}

void State::constrain(const Node& x, const Value& constant, bool positive) {
    if (x->op != Op::Var || !x->binding || !x->type)
        return;
    auto value = lookup(x);
    constrain(value, constant, positive, subtype(base(x->type), boolean()));
    bindings.insert_or_assign(x->binding, std::move(value));
}

Match both(Match a, Match b) {
    return std::min(a, b);
}
Match compare(const Value& a, const Value& b, bool strict) {
    if (a.kind == Value::Unknown && b.kind == Value::Unknown && a.size.symbol &&
        a.size.symbol == b.size.symbol)
        return Match::Yes;
    if (a.kind == Value::Unknown || b.kind == Value::Unknown)
        return Match::Maybe;
    if (a.kind != b.kind) {
        // An opaque value may only reveal its category during analysis.
        // Never use an implicit numeric conversion to discard a path.
        if (!strict && ((a.kind == Value::Float && b.kind == Value::Integer) ||
                        (a.kind == Value::Integer && b.kind == Value::Float)))
            return Match::Maybe;
        return Match::No;
    }
    if (a.kind == Value::Float) {
        bool same = strict
                        ? a.floatBits == b.floatBits
                        : std::bit_cast<double>(a.floatBits) == std::bit_cast<double>(b.floatBits);
        return same ? Match::Yes : Match::No;
    }
    if (a.kind == Value::Bytes && a.bytes && b.bytes)
        return *a.bytes == *b.bytes ? Match::Yes : Match::No;
    if (a.kind == Value::Atom)
        return a.name == b.name ? Match::Yes : Match::No;
    if (a.kind == Value::Handle)
        return a.owner == b.owner ? Match::Yes : Match::No;
    if (a.kind == Value::Integer || a.kind == Value::Bytes) {
        if ((a.size.hi && b.size.lo && *a.size.hi < *b.size.lo) ||
            (b.size.hi && a.size.lo && *b.size.hi < *a.size.lo))
            return Match::No;
        if ((a.size.exact() && std::ranges::find(b.excluded, *a.size.lo) != b.excluded.end()) ||
            (b.size.exact() && std::ranges::find(a.excluded, *b.size.lo) != a.excluded.end()))
            return Match::No;
        if (a.kind == Value::Integer && a.size.same(b.size))
            return Match::Yes;
    }
    if (a.kind == Value::Tuple) {
        if (a.fields.size() != b.fields.size())
            return Match::No;
        Match result = Match::Yes;
        for (size_t i = 0; i < a.fields.size(); ++i)
            result = both(result, compare(a.fields[i], b.fields[i], strict));
        return result;
    }
    return Match::Maybe;
}

void PatternMatch::exclude(State& rejected) const {
    if (outcome == Match::Maybe && alternative) {
        auto [input, literal] = *alternative;
        rejected.constrain(input, literal, false);
    }
}

void PatternMatch::bind(State& path, const Node& pattern, const Value& input) {
    if (outcome == Match::No)
        return;
    auto value = path.resolved(input);
    auto combine = [&](Match part, const Value* literal = nullptr) {
        if (part == Match::Maybe) {
            if (outcome == Match::Yes && literal && value.size.symbol)
                alternative.emplace(value, *literal);
            else
                alternative.reset();
        }
        outcome = both(outcome, part);
    };
    switch (pattern->op) {
    case Op::Var:
        if (pattern->binding && pattern->text != "_") {
            auto [it, fresh] = path.bindings.emplace(pattern->binding, value);
            if (!fresh)
                combine(compare(path.resolved(it->second), value));
        }
        break;
    case Op::Match:
        bind(path, pattern->args[0], input);
        bind(path, pattern->args[1], input);
        break;
    case Op::Atom:
    case Op::Int: {
        auto literal = path.lookup(pattern);
        combine(compare(literal, value), &literal);
        if (value.size.symbol && outcome != Match::No)
            path.constrain(value, literal, true);
        break;
    }
    case Op::Float:
        combine(compare(path.lookup(pattern), value));
        break;
    case Op::Binary: {
        auto literal = Value::literal(pattern);
        // A segment which binds a variable is not a byte literal.
        combine(literal.bytes ? compare(literal, value) : Match::Maybe);
        break;
    }
    case Op::Tuple:
        if (value.kind != Value::Unknown &&
            (value.kind != Value::Tuple || value.fields.size() != pattern->args.size())) {
            outcome = Match::No;
            break;
        }
        if (value.kind == Value::Unknown)
            combine(Match::Maybe);
        for (size_t i = 0; i < pattern->args.size(); ++i)
            bind(path, pattern->args[i], value.kind == Value::Tuple ? value.fields[i] : Value{});
        break;
    default:
        combine(Match::Maybe);
        break;
    }
}

std::optional<Value> scalarBuiltin(const Node& x, const Values& args) {
    if (x->target || (!x->module.empty() && x->module != "erlang"))
        return {};
    if (x->text == "element" && args.size() == 2 && args[1].kind == Value::Tuple) {
        auto i = args[0].size.exact();
        if (i && *i > 0 && *i <= args[1].fields.size())
            return args[1].fields[i->get_ui() - 1];
    }
    if (args.size() == 1) {
        auto& arg = args.front();
        if (x->text == "byte_size" && arg.kind == Value::Bytes)
            return Value::scalar(arg.size);
        if (x->text == "tuple_size" && arg.kind == Value::Tuple)
            return Value::scalar(Extent::known(arg.fields.size()));
        if (x->text == "abs" && arg.kind == Value::Integer && arg.size.exact())
            return Value::fromType(integerResult("abs", integer(*arg.size.lo)));
    }
    return {};
}

namespace {
// Use the type checker's mathematical integer operations for exact arguments.
// Keep the same bounded shift rule and avoid growing arbitrarily large products.
Value scalarValue(const Node& x, const Values& args) {
    auto& op = x->text;
    if (args.size() == 1 && op == "not" && args[0].kind == Value::Atom)
        return Value::atom(args[0].name == "true" ? "false" : "true");
    if (args.size() == 1 && args[0].kind == Value::Float && (op == "-" || op == "+")) {
        auto result = args[0];
        if (op == "-")
            result.floatBits = std::bit_cast<uint64_t>(-std::bit_cast<double>(result.floatBits));
        return result;
    }
    if (args.size() == 1 && args[0].kind == Value::Integer && args[0].size.exact() &&
        (op == "-" || op == "+" || op == "bnot"))
        return Value::fromType(integerResult(op, integer(*args[0].size.lo)));
    if (args.size() == 2) {
        if (op == "orelse" || op == "andalso") {
            auto neutral = op == "orelse" ? "false" : "true";
            if (args[0].kind == Value::Atom)
                return args[0].name == neutral ? args[1] : args[0];
            if (args[1].kind == Value::Atom)
                return args[1].name == neutral ? args[0] : args[1];
        }
        if (op == "=:=" || op == "=/=" || op == "==" || op == "/=") {
            auto cmp = compare(args[0], args[1], op == "=:=" || op == "=/=");
            if (cmp != Match::Maybe)
                return Value::atom((cmp == Match::Yes) == (op == "=:=" || op == "==") ? "true"
                                                                                      : "false");
        }
        auto a = args[0].size.exact(), b = args[1].size.exact();
        if (args[0].kind == Value::Integer && args[1].kind == Value::Integer &&
            (op == "<" || op == ">" || op == "=<" || op == ">=")) {
            const bool reversed = op == ">" || op == ">=";
            auto& l = args[reversed].size;
            auto& r = args[!reversed].size;
            int strict = op == "<" || op == ">";
            if (l.hi && r.lo && *l.hi + strict <= *r.lo)
                return Value::atom("true");
            if (l.lo && r.hi && *l.lo + strict > *r.hi)
                return Value::atom("false");
        }
        if (a && b && args[0].kind == Value::Integer && args[1].kind == Value::Integer &&
            (op == "+" || op == "-" || op == "*" || op == "div" || op == "rem" || op == "band" ||
             op == "bor" || op == "bxor" || op == "bsl" || op == "bsr")) {
            if (op != "*" ||
                mpz_sizeinbase(a->get_mpz_t(), 2) + mpz_sizeinbase(b->get_mpz_t(), 2) <= 4096)
                return Value::fromType(integerResult(op, integer(*a), integer(*b)));
        }
    }
    return Value::fromType(x->type);
}
} // namespace

ScalarResult scalarOp(const Node& x, const Values& args) {
    if (x->text == "/") {
        // An unknown divisor may be either signed zero. Even a known
        // nonzero divisor smaller than one in magnitude can cause overflow.
        if (args[1].kind != Value::Float)
            return {{}, Match::Maybe};
        auto divisor = std::bit_cast<double>(args[1].floatBits);
        if (divisor == 0.0)
            return {{}, Match::Yes};
        if (args[0].kind != Value::Float)
            return {{}, std::abs(divisor) < 1.0 ? Match::Maybe : Match::No};
        auto dividend = std::bit_cast<double>(args[0].floatBits);
        // Divide at the declared precision before storing the exact result
        // in the analysis's binary64 representation.
        double quotient =
            x->type->name == "f32" ? float(dividend) / float(divisor) : dividend / divisor;
        if (!std::isfinite(quotient))
            return {{}, Match::Yes};
        Value result;
        result.kind = Value::Float;
        result.floatBits = std::bit_cast<uint64_t>(quotient);
        return {result, Match::No};
    }
    Match failure = Match::No;
    if (x->text == "div" || x->text == "rem") {
        failure = compare(args.back(), Value::scalar(Extent::known(0)), false);
        if (failure == Match::Yes)
            return {{}, failure};
    }
    return {scalarValue(x, args), failure};
}

namespace {
// A definite exception rejects this guard alternative even inside "not".
// An unknown value still permits either branch.
std::optional<Value> guardValue(const Node& x, const State& state, bool& mayFail) {
    if (x->op != Op::Unary && x->op != Op::BinaryOp && x->op != Op::Call && x->op != Op::Tuple)
        return state.lookup(x);
    Values args;
    for (const auto& operand : x->args) {
        if (args.size() == 1 && x->op == Op::BinaryOp &&
            ((x->text == "orelse" && args[0].name == "true") ||
             (x->text == "andalso" && args[0].name == "false")))
            return args[0];
        auto arg = guardValue(operand, state, mayFail);
        if (!arg) {
            if (args.size() == 1 && x->op == Op::BinaryOp &&
                (x->text == "orelse" || x->text == "andalso") && args[0].kind == Value::Unknown) {
                mayFail = true;
                return Value{};
            }
            return {};
        }
        args.push_back(std::move(*arg));
    }
    if (x->op == Op::Tuple)
        return Value::tuple(std::move(args));
    if (x->op == Op::Unary || x->op == Op::BinaryOp) {
        auto [value, failure] = scalarOp(x, args);
        if (failure == Match::Yes)
            return {};
        mayFail |= failure == Match::Maybe;
        return value;
    }
    if (auto value = scalarBuiltin(x, args))
        return value;
    return state.lookup(x);
}
} // namespace

void assume(State& state, const Node& guard, bool positive) {
    if (guard->op == Op::Var) {
        if (guard->type && subtype(base(guard->type), boolean()))
            state.constrain(guard, Value::atom("true"), positive);
    } else if (guard->op == Op::Unary && guard->text == "not")
        assume(state, guard->args[0], !positive);
    else if (guard->op == Op::BinaryOp && (guard->text == "=:=" || guard->text == "=/=")) {
        for (size_t i = 0; i < 2; ++i) {
            auto& literal = guard->args[i];
            if (literal->op == Op::Atom || literal->op == Op::Int)
                state.constrain(guard->args[1 - i], state.lookup(literal),
                                positive == (guard->text == "=:="));
        }
    } else if (guard->op == Op::BinaryOp && (guard->text == "andalso" || guard->text == "orelse")) {
        bool conjunction = guard->text == "andalso";
        for (size_t i = 0; i < 2; ++i) {
            bool mayFail = false;
            if (conjunction == positive ||
                (guardValue(guard->args[1 - i], state, mayFail).value_or(Value{}).name ==
                     (conjunction ? "true" : "false") &&
                 !mayFail))
                assume(state, guard->args[i], positive);
        }
    } else if (guard->op == Op::BinaryOp && (guard->text == "<" || guard->text == "=<" ||
                                             guard->text == ">" || guard->text == ">=")) {
        bool reversed = guard->text == ">" || guard->text == ">=";
        int strict = guard->text == "<" || guard->text == ">";
        for (size_t i = 0; i < 2; ++i) {
            auto& variable = guard->args[i];
            auto n = state.lookup(guard->args[1 - i]);
            auto v = state.lookup(variable);
            if (variable->op != Op::Var || v.kind != Value::Integer || n.kind != Value::Integer ||
                !n.size.exact())
                continue;
            bool left = i == reversed;
            int adjustment = positive ? -strict : 1 - strict;
            state.limit(v, *n.size.lo + (left ? adjustment : -adjustment), left == positive);
            state.bindings.insert_or_assign(variable->binding, v);
        }
    }
}

GuardMatch guards(const Clause& clause, const State& state) {
    if (clause.guards.empty())
        return {Match::Yes, false};
    auto result = Match::No;
    bool possibleFailure = false;
    for (auto& row : clause.guards) {
        auto accepted = Match::Yes;
        for (auto& cond : row) {
            bool mayFail = false;
            auto value = guardValue(cond, state, mayFail);
            accepted = value ? both(accepted, compare(*value, Value::atom("true"))) : Match::No;
            // Even an expression ending in "orelse true" can fail earlier.
            if (mayFail) {
                possibleFailure = true;
                accepted = both(accepted, Match::Maybe);
            }
            if (accepted == Match::No)
                break;
        }
        result = std::max(result, accepted);
    }
    return {result, possibleFailure};
}

} // namespace ebi::initialization
