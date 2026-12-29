#pragma once

#include "ebi/source.hpp"

#include <gmpxx.h>
#include <map>
#include <memory>
#include <optional>
#include <set>

namespace ebi {
// Syntax types and resolved types share their tree shape. Names are resolved
// before checking. Value variables and computations remain explicit in Core.
enum class K {
    Name, Var, Meta, Value, Level, Any, Bottom, Atom, Literal, Integer, Unbounded, Range,
    Float, Binary, Bits, Pid, Port, Reference, Map, Tuple, Product, Nil, List,
    Cons, Fun, Union, Difference, Hkt, Record, Adt, Vector, Fin, Val, Nat, Index, App, Calc,
    Universe, Prop, Predicate, Pi, Sigma, Constructor
};
struct Type;
struct LayoutSpec;
// A data argument can retain restrictions after removing the caller's
// ownership mode. These limits never authorize writing or consumption.
enum class UsageLimit { None, NoSend, NoCopyOrSend };
using Ty = std::shared_ptr<const Type>;
using Types = std::vector<Ty>;
using Subst = std::map<std::string, Ty>;
// Only a unanimous application is evidence for static dispatch. Otherwise
// keep every possible named origin. A single possibility means some paths
// were unnamed. The structural domain is independent of this information.
struct ConstructorOrigins {
    Ty selected;
    Types possible;
    explicit operator bool() const { return selected || !possible.empty(); }
    bool operator==(const ConstructorOrigins&) const = default;

    ConstructorOrigins map(auto rewrite) const {
        if (selected) return {rewrite(selected)};
        Types heads;
        for (auto& app : possible)
            if (auto head=rewrite(app)) heads.push_back(std::move(head));
        return {{},std::move(heads)};
    }
};

struct Type {
    K kind;
    std::string name;
    Types args;
    std::string module;
    Loc loc;
    std::shared_ptr<const LayoutSpec> layout;
    ConstructorOrigins origins;
    // Narrowing may produce an anonymous interval or a singleton. The
    // original machine format still determines how this value compares.
    Ty numericFormat;
    UsageLimit usageLimit{};
};
Ty ty(K kind, std::string name = {}, Types args = {}, std::string module = {}, Loc loc = {});
Ty withArgs(const Ty& type, Types args);
Ty withLayout(const Ty& type, std::shared_ptr<const LayoutSpec> layout);
Ty withOrigins(const Ty& type, ConstructorOrigins origins);
// Includes unexpanded constructor parameters, e.g. M(A).
Ty constructorApplication(const Ty& type);
Ty restrictUsage(const Ty& type, UsageLimit limit);
Ty numericFormat(const Ty& type);
Ty preserveNumericFormat(const Ty& source, const Ty& refined);
Ty atom(const std::string& value);
Ty integer(const mpz_class& value);
Ty range(std::optional<mpz_class> lo, std::optional<mpz_class> hi);
Ty natural();
Ty boolean();
Ty list(const Ty& item);
Ty function(Types inputs, Ty result);
Ty value(std::string name);
Ty calc(const std::string& op, Types args);
Ty substitute(const Ty& t, const Subst& map);
Ty erasedType(const Ty& t);
Ty base(const Ty& t);
Ty itemType(const Ty& t);
Ty lengthOf(const Ty& t);
Ty unionOf(Types items, Loc loc = {});
// Keep the chosen domain and representation, combining only dispatch
// evidence from a value already known to be covered by that domain.
Ty mergeConstructorEvidence(const Ty& domain, const Ty& source);
Ty meet(const Ty& a, const Ty& b);
Ty subtract(const Ty& a, const Ty& b);
bool subtype(const Ty& a, const Ty& b);
// Compare the constructor, name, declaration and arity at one level.
// Field domains and machine formats require separate checks.
bool sameTypeHead(const Ty& a, const Ty& b);
bool equal(const Ty& a, const Ty& b);
// Additional representation checks at explicit native record boundaries.
bool hasNativeRecord(const Ty& t);
bool preservesRecords(const Ty& actual, const Ty& required);
Ty requiredMapField(const Ty& map, const Ty& key);
bool contains(const Ty& t, K kind);
bool dependent(const Ty& t);
bool ghost(const Ty& t);
bool simpleInt(const Ty& t);
// One integer value, possibly restricted to several disjoint intervals.
// lower() and upper() still refer to a single interval.
bool integerDomain(const Ty& type);
std::optional<mpz_class> lower(const Ty& t);
std::optional<mpz_class> upper(const Ty& t);
std::string show(const Ty& t);
std::string display(const Types& types, std::string_view sep = ", ");
std::string witness(const Ty& t);
}
