#pragma once

#include "initialization_ranges.hpp"

#include <cstdint>

namespace ebi::initialization {
// The ownership pass assigns resource IDs within a function. Distinguish
// invocations too, so independent results from one factory never alias.
using Owner = std::pair<size_t, ResourceId>;
struct Closure;
struct Value {
    enum Kind { Unknown, Integer, Float, Bytes, Atom, Tuple, Handle, Callback } kind{Unknown};
    Extent size;
    std::string name;
    // Exact equality and state joins must distinguish the two signed zeros.
    uint64_t floatBits{};
    std::optional<std::string> bytes;
    std::vector<Value> fields;
    Owner owner{};
    const Function* target{};
    std::shared_ptr<const Closure> closure;
    std::vector<mpz_class> excluded;
    bool operator==(const Value&) const = default;

    static Value atom(std::string name) {
        Value v;
        v.kind = Atom;
        v.name = std::move(name);
        return v;
    }
    static Value tuple(std::vector<Value> fields) {
        Value v;
        v.kind = Tuple;
        v.fields = std::move(fields);
        return v;
    }
    static Value scalar(Extent n, Kind kind = Integer) {
        Value v;
        v.kind = kind;
        v.size = std::move(n);
        return v;
    }
    static Value literal(const Node& node);
    static Value fromType(const Ty& type);
    template <class F>
    void visitOwners(const F& visit) const {
        if (kind == Handle)
            visit(owner);
        for (auto& field : fields)
            field.visitOwners(visit);
    }
};
using Values = std::vector<Value>;
using Store = std::map<Owner, Buffer>;
struct Closure {
    const Function& definer;
    Node lambda;
    std::map<unsigned, Value> captures;
};
struct State {
    Store buffers;
    Checks checks;
    std::map<size_t, Value> facts;
    std::map<unsigned, Value> bindings;
    Values operands;
    Value result;

    Buffer* buffer(const Value& value) {
        auto it = buffers.find(value.owner);
        return it == buffers.end() ? nullptr : &it->second;
    }
    Value resolved(const Value& v) const;
    Value lookup(const Node& x) const;
    void limit(Value& v, const mpz_class& bound, bool atMost);

    Extent extent(const Extent& v) const;
    Coverage coverage(const Buffer& buffer) const;
    Bounds fit(const Buffer& buffer, const Extent& start, const Extent& count) const;
    void record(const Buffer& buffer, const Extent& start, const Extent& count, Bounds status);

    // A later use of this exact lexical binding must obey the same test.
    // No inference by name, or through a new version of the binding.
    void constrain(Value& v, const Value& constant, bool positive, bool isBoolean = false);
    void constrain(const Node& x, const Value& constant, bool positive);
};

enum class Match { No, Maybe, Yes };
Match both(Match a, Match b);
Match compare(const Value& a, const Value& b, bool strict = true);

// A clause matches all of its parameters at once. An unsuccessful match
// excludes a specific literal only if no other subpattern could have failed.
struct PatternMatch {
    Match outcome{Match::Yes};
    std::optional<std::pair<Value, Value>> alternative;

    void bind(State& path, const Node& pattern, const Value& value);
    void exclude(State& rejected) const;
};

std::optional<Value> scalarBuiltin(const Node& x, const Values& args);
struct ScalarResult {
    Value value;
    Match badarith;
};
ScalarResult scalarOp(const Node& x, const Values& args);
void assume(State& state, const Node& guard, bool positive);
struct GuardMatch {
    Match accepted;
    bool mayFail;
};
GuardMatch guards(const Clause& clause, const State& state);

} // namespace ebi::initialization
