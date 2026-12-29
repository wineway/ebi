#include "ebi/types.hpp"
#include "ebi/arrays.hpp"
#include "ebi/core.hpp"
#include "ebi/generic_resources.hpp"
#include "contract_types.hpp"
#include "map_types.hpp"

#include <algorithm>
#include <ranges>

namespace ebi {

Ty ty(K kind, std::string name, Types args, std::string module, Loc loc) {
    return std::make_shared<const Type>(kind,std::move(name),std::move(args),std::move(module),
                                        std::move(loc));
}

Ty withArgs(const Ty& t, Types args) {
    if (args == t->args)
        return t;
    return std::make_shared<const Type>(t->kind,t->name,std::move(args),t->module,t->loc,
                                        t->layout,t->origins,t->numericFormat,t->usageLimit);
}

Ty withLayout(const Ty& t, std::shared_ptr<const LayoutSpec> layout) {
    if (layout == t->layout) return t;
    // An outer alias may prescribe a different representation, while the
    // concrete argument still supplies the fields or constructor payloads.
    if (layout && t->layout && layout->fieldNames.empty() && layout->constructors.empty() &&
        (!t->layout->fieldNames.empty() || !t->layout->constructors.empty())) {
        auto applied=std::make_shared<LayoutSpec>(*layout);
        applied->fieldNames=t->layout->fieldNames;
        applied->fieldStorage=t->layout->fieldStorage;
        applied->parameters=t->layout->parameters;
        applied->constructors=t->layout->constructors;
        layout=std::move(applied);
    }
    return std::make_shared<const Type>(t->kind,t->name,t->args,t->module,t->loc,
                                        std::move(layout),t->origins,t->numericFormat,t->usageLimit);
}

Ty withOrigins(const Ty& t, ConstructorOrigins origins) {
    if (origins==t->origins) return t;
    return std::make_shared<const Type>(t->kind,t->name,t->args,t->module,t->loc,
                                        t->layout,std::move(origins),t->numericFormat,t->usageLimit);
}

Ty constructorApplication(const Ty& t) {
    if (!t) return {};
    if (t->origins) return t->origins.selected;
    return t->kind==K::Hkt ? t : Ty{};
}

Ty restrictUsage(const Ty& t, UsageLimit limit) {
    if (!t || limit<=t->usageLimit) return t;
    if (t->kind==K::Union) {
        // A later join can flatten a union. Keep the limit on each arm.
        auto fields=t->args;
        for (auto& arm : fields) arm=restrictUsage(arm,limit);
        return withArgs(t,std::move(fields));
    }
    auto result=std::make_shared<Type>(*t);
    result->usageLimit=limit;
    return result;
}

Ty numericFormat(const Ty& t) {
    if (t->numericFormat) return t->numericFormat;
    if ((t->kind==K::Range || t->kind==K::Float) && t->module=="ebi") return t;
    return {};
}

Ty preserveNumericFormat(const Ty& source,const Ty& refined) {
    if (source==refined || (!simpleInt(source) && source->kind!=K::Float &&
                            source->kind!=K::Union)) return refined;
    if (refined->kind==K::Union) {
        Types arms;
        for (auto& arm : refined->args)
            arms.push_back(preserveNumericFormat(source,arm));
        return unionOf(std::move(arms));
    }
    if (!simpleInt(refined) && refined->kind!=K::Float) return refined;
    if (source->kind==K::Union) {
        // Exact tests can establish a value shared by several machine
        // formats. They cannot choose a representation for that value.
        Types arms;
        for (auto& arm : source->args)
            arms.push_back(preserveNumericFormat(arm,meet(arm,refined)));
        return unionOf(std::move(arms));
    }
    // Matching an already bound ordinary value against a machine value
    // restricts its domain, but cannot give it the other binding's format.
    if (source->kind==K::Float && refined->kind==K::Float) return source;
    if (!simpleInt(source) || !simpleInt(refined)) return refined;
    auto format=numericFormat(source);
    if (format==numericFormat(refined)) return refined;
    if (!format) return range(lower(refined),upper(refined));
    auto copy=std::make_shared<Type>(*refined);
    copy->numericFormat=format;
    return copy;
}

Ty atom(const std::string& name) { return ty(K::Literal, name); }
Ty integer(const mpz_class& n) { return ty(K::Integer, n.get_str()); }
Ty value(std::string name) { return ty(K::Value, std::move(name)); }
Ty range(std::optional<mpz_class> lo, std::optional<mpz_class> hi) {
    if (lo && hi) {
        if (*lo > *hi) return ty(K::Bottom);
        if (*lo == *hi) return integer(*lo);
    }
    // Infinite endpoints are closed constants. Only real value indices can
    // participate in substitution, specialization or proof quantification.
    return ty(K::Range, {}, {lo ? integer(*lo) : ty(K::Unbounded, "-inf"),
                             hi ? integer(*hi) : ty(K::Unbounded, "+inf")});
}
Ty natural() { return range(0,{}); }
Ty boolean() { return ty(K::Union,{}, {atom("true"), atom("false")}); }
Ty list(const Ty& item) {
    return item->kind == K::Bottom ? ty(K::Nil) : ty(K::List,{}, {item});
}
Ty function(Types inputs, Ty result) {
    inputs.push_back(std::move(result));
    return ty(K::Fun, {}, std::move(inputs));
}
namespace {
// Explicit layouts have declaration identity. Structural subtyping remains
// a comparison of the corresponding logical value domains.
bool sameLayout(const Ty& a, const Ty& b) {
    auto& x=a->layout;
    auto& y=b->layout;
    if (x==y || ((!x || x->mode.empty()) && (!y || y->mode.empty()))) return true;
    return x && y && x->module==y->module && x->key==y->key &&
           x->mode==y->mode && x->alignment==y->alignment;
}
} // namespace
bool sameTypeHead(const Ty& a, const Ty& b) {
    return a && b && a->kind == b->kind && a->name == b->name && a->module == b->module &&
           a->args.size() == b->args.size() && sameLayout(a, b);
}
bool equal(const Ty& a, const Ty& b) {
    if (a == b) return true;
    if (!sameTypeHead(a, b))
        return false;
    for (size_t i = 0; i < a->args.size(); ++i)
        if (!equal(a->args[i],b->args[i]))
            return false;
    return true;
}

Ty calc(const std::string& op, Types xs) {
    if (op == "succ" && xs.size() == 1)
        return calc("add",{xs[0], integer(1)});
    if (xs.size() == 2) {
        auto a = xs[0], b = xs[1];
        if (a->kind == K::Integer && b->kind == K::Integer) {
            mpz_class x(a->name), y(b->name);
            if (op == "add") return integer(x+y);
            if (op == "sub" && x>=y) return integer(x-y);
            if (op == "mul") return integer(x*y);
        }
        if (equal(b,integer(0)) && (op == "add" || op == "sub")) return a;
        if (equal(a,integer(0)) && op == "add") return b;
        if (equal(b,integer(1)) && op == "mul") return a;
    }
    return ty(K::Calc,op,std::move(xs),"ebi");
}

namespace {
bool hasVariable(const Ty& t,const std::string& name) {
    if (!t) return false;
    if ((t->kind==K::Var || t->kind==K::Value || t->kind==K::Meta || t->kind==K::Level) &&
        t->name==name) return true;
    return std::ranges::any_of(t->args,[&](const Ty& arg) {return hasVariable(arg,name);});
}
// The expanded value domain and the constructor identity share arguments.
// Memoize the substitution of an alias only within this substitution map.
// A Pi or Sigma binder creates a new scope and therefore a fresh memo table.
struct Substitution {
    const Subst& map;
    std::map<const Type*,Ty> aliases;

    Ty apply(const Ty& t) {
        if (!t) return {};
        if (!t->origins) return rewrite(t);
        if (auto it=aliases.find(t.get()); it!=aliases.end()) return it->second;
        auto result=withOrigins(rewrite(t),t->origins.map([&](const Ty& app){return apply(app);}));
        aliases.emplace(t.get(),result);
        return result;
    }

    Ty rewrite(const Ty& t) {
        if (t->kind==K::Var || t->kind==K::Value || t->kind==K::Meta || t->kind==K::Level) {
            if (auto it=map.find(t->name); it!=map.end()) {
                auto actual=restrictUsage(it->second,t->usageLimit);
                return t->layout ? withLayout(actual,t->layout) : actual;
            }
        }
        if (t->args.empty()) return t;
        if (t->kind==K::Pi || t->kind==K::Sigma) {
            auto& binder=t->args[0];
            auto& body=t->args[1];
            auto& variable=binder->args[0];
            if (variable->kind==K::Var || variable->kind==K::Value) {
                auto local=map;
                local.erase(variable->name);
                Types params=binder->args;
                // The domain is in the outer scope. Within the body the binder
                // shadows its namesake, and must not capture a free replacement.
                if (binder->kind==K::Val) params[1]=apply(params[1]);
                for (auto& [key,arg] : local) {
                    if (!hasVariable(arg,variable->name) || !hasVariable(body,key)) continue;
                    auto fresh=variable->name+"$";
                    while (hasVariable(body,fresh) || local.contains(fresh) ||
                           std::ranges::any_of(local,[&](auto& p) {return hasVariable(p.second,fresh);}))
                        fresh+="$";
                    params[0]=ty(variable->kind,fresh,{},{},variable->loc);
                    local.emplace(variable->name,params[0]);
                    break;
                }
                return withArgs(t,{withArgs(binder,std::move(params)),substitute(body,local)});
            }
        }
        Types args;
        for (auto& arg : t->args) {
            auto replacement=apply(arg);
            // either(A, either(B,C)) can acquire the inner union only at
            // substitution. Keep all of its alternatives in source order.
            // Do not deduplicate call-site bounds that happen to coincide.
            if (t->kind==K::Union && replacement->kind==K::Union && dependent(replacement))
                args.insert(args.end(),replacement->args.begin(),replacement->args.end());
            else
                args.push_back(std::move(replacement));
        }
        // Substitution also instantiates raw proof goals and alias bodies.
        // Simplification belongs to the separate inference view in Program::reduce.
        return withArgs(t,std::move(args));
    }
};
} // namespace

Ty substitute(const Ty& t, const Subst& map) {
    if (!t || map.empty()) return t;
    return Substitution{map}.apply(t);
}

bool contains(const Ty& t, K kind) {
    return t && (t->kind == kind || std::ranges::any_of(t->args, [&](const Ty& x) {
        return contains(x,kind);
    }));
}
bool dependent(const Ty& t) {
    if (!t) return false;
    return t->kind >= K::Adt || std::ranges::any_of(t->args, dependent);
}
bool ghost(const Ty& t) {
    if (!t) return false;
    if (t->kind == K::Val) return ghost(t->args[1]);
    return t->kind == K::Universe || t->kind == K::Prop || t->kind == K::Predicate ||
           t->kind == K::Index;
}
Ty base(const Ty& t) {
    switch (t->kind) {
    case K::Name:
        // The mode stays in the signature and contract. Ordinary structural
        // checks and pattern matching inspect the underlying value.
        if (t->module=="ebi" && t->args.size()==1 &&
            (t->name=="unique" || t->name=="borrow" || t->name=="borrow_mut" ||
             t->name=="local" || t->name=="once"))
            return base(t->args[0]);
        return t;
    case K::Val: return base(t->args[1]);
    case K::Nat: case K::Index:
        return t->args[0]->kind == K::Integer ? t->args[0] : natural();
    case K::Fin:
        if (t->args[0]->kind == K::Integer)
            return range(0,mpz_class(t->args[0]->name)-1);
        return natural();
    case K::Vector:
        if (equal(t->args[0], integer(0))) return ty(K::Nil);
        if (t->args[0]->kind == K::Integer)
            return ty(K::Cons,{}, {t->args[1],list(t->args[1])});
        return list(t->args[1]);
    case K::Pi: return function({base(t->args[0])},t->args[1]);
    case K::Sigma: return ty(K::Product,{}, {base(t->args[0]),t->args[1]});
    default: return t;
    }
}
Ty erasedType(const Ty& t) {
    if (t->kind == K::Hkt) return ty(K::Any);
    if (t->kind == K::Vector)
        return list(erasedType(t->args[1]));
    if (t->kind == K::Nat || t->kind == K::Fin || t->kind == K::Index)
        return natural();
    if (t->kind == K::Val || t->kind == K::Pi || t->kind == K::Sigma)
        return erasedType(base(t));
    Types args;
    for (auto& a : t->args)
        args.push_back(erasedType(a));
    return withArgs(t,std::move(args));
}

bool simpleInt(const Ty& t) { return t->kind == K::Integer || t->kind == K::Range; }
bool integerDomain(const Ty& t) {
    return t && (simpleInt(t) || (t->kind == K::Union && !t->args.empty() &&
                                  std::ranges::all_of(t->args, integerDomain)));
}
std::optional<mpz_class> lower(const Ty& t) {
    if (t->kind == K::Integer) return mpz_class(t->name);
    if (t->kind == K::Range && t->args[0]->kind == K::Integer)
        return mpz_class(t->args[0]->name);
    return {};
}
std::optional<mpz_class> upper(const Ty& t) {
    if (t->kind == K::Integer) return mpz_class(t->name);
    if (t->kind == K::Range && t->args[1]->kind == K::Integer)
        return mpz_class(t->args[1]->name);
    return {};
}

Ty itemType(const Ty& t) {
    if (t->kind == K::Name && t->module == "ebi" && t->name == "local" && t->args.size() == 1)
        return itemType(t->args[0]);
    if (t->kind == K::Vector) return t->args[1];
    if (t->kind == K::List) return t->args[0];
    if (t->kind == K::Cons) return unionOf({t->args[0], itemType(t->args[1])});
    if (t->kind == K::Nil) return ty(K::Bottom);
    if (t->kind == K::Union) {
        Types items;
        for (auto& a : t->args) items.push_back(itemType(a));
        return unionOf(items);
    }
    return ty(K::Any);
}
Ty lengthOf(const Ty& t) {
    if (t->kind == K::Vector) return t->args[0];
    if (t->kind == K::Nil) return integer(0);
    if (t->kind == K::Cons) {
        auto n = lengthOf(t->args[1]);
        if (n) return calc("add",{n,integer(1)});
    }
    if (t->kind == K::Union) {
        auto n = lengthOf(t->args[0]);
        for (auto& a : t->args)
            if (!equal(lengthOf(a),n))
                return {};
        return n;
    }
    return {};
}

namespace {
bool allSub(const Types& args, const Ty& b) {
    return std::ranges::all_of(args,[&](const Ty& a){return subtype(a,b);});
}
bool productKind(K kind) {
    return kind == K::Product || kind == K::Cons;
}
Ty product(K kind, Types fields) {
    for (auto& field : fields)
        if (field->kind == K::Bottom)
            return field;
    return ty(kind,{},std::move(fields));
}
Ty pairOf(const Ty& l) {
    return ty(K::Cons,{}, {l->args[0], l});
}
std::optional<mpz_class> maxLo(std::optional<mpz_class> a, std::optional<mpz_class> b) {
    return (!a || (b && *b > *a)) ? b : a;
}
std::optional<mpz_class> minHi(std::optional<mpz_class> a, std::optional<mpz_class> b) {
    return (!a || (b && *b < *a)) ? b : a;
}
} // namespace

bool subtype(const Ty& a, const Ty& b) {
    if (equal(a,b) || b->kind == K::Any || a->kind == K::Bottom)
        return true;
    // A mode can cover the whole union. Compare its individual alternatives
    // before attempting to select a single target branch. Ownership is
    // checked independently against the unchanged declared parameter type.
    if (a->kind==K::Name && b->kind==K::Union) {
        auto domain=base(a);
        if (domain->kind==K::Union) return allSub(domain->args,b);
    }
    if (a->kind == K::Union) return allSub(a->args,b);
    if (b->kind == K::Union) {
        if (std::ranges::any_of(b->args,[&](const Ty& x){return subtype(a,x);}))
            return true;
        if (a->kind == K::Map) return mapUnionCovers(a,b->args);
        if (simpleInt(a) || productKind(a->kind) || a->kind == K::List) {
            Ty rest = a;
            for (auto& x : b->args) rest = subtract(rest,x);
            return rest->kind == K::Bottom;
        }
        return false;
    }
    if (a->kind == K::Difference) return subtype(a->args[0],b);
    if (b->kind == K::Difference)
        return subtype(a,b->args[0]) && meet(a,b->args[1])->kind == K::Bottom;
    if (a->kind == K::Vector && b->kind == K::Vector)
        return equal(a->args[0],b->args[0]) && subtype(a->args[1],b->args[1]);
    if (a->kind == K::Vector && b->kind == K::List)
        return subtype(a->args[1],b->args[0]);
    if (b->kind == K::Vector)
        return equal(lengthOf(a),b->args[0]) && subtype(itemType(a),b->args[1]);
    if (auto x = base(a); x != a) return subtype(x,b);
    if (auto y = base(b); y != b) return subtype(a,y);
    // A checked capacity can be forgotten when borrowing a byte buffer.
    // Forgetting it cannot establish a capacity at any later use.
    if (a->kind==K::Name && a->module=="ebi" && a->name=="buffer" && a->args.size()==1 &&
        b->kind==K::Name && b->module=="ebi_mem" && b->name=="buffer") return true;
    if (arrayContainer(a) && arrayContainer(b)) return arraySubtype(a,b);
    if (a->kind == K::Literal && b->kind == K::Atom)
        return true;
    if (a->kind==K::Float && b->kind==K::Float && (b->name.empty() || a->name==b->name)) return true;
    if (simpleInt(a) && simpleInt(b))
        return (!lower(b) || (lower(a) && *lower(a) >= *lower(b))) &&
               (!upper(b) || (upper(a) && *upper(a) <= *upper(b)));
    if (a->kind == K::Product && b->kind == K::Tuple) return true;
    if (a->kind == K::Binary && b->kind == K::Bits) return true;
    if (a->kind == K::Binary && b->kind == K::Binary) return b->name.empty();
    if (b->kind == K::List) {
        if (a->kind == K::Nil) return true;
        if (a->kind == K::Cons)
            return subtype(a->args[0],b->args[0]) && subtype(a->args[1],b);
        if (a->kind == K::List)
            return subtype(a->args[0],b->args[0]);
    }
    if (a->kind != b->kind)
        return false;
    if (a->kind == K::Map) return mapSubtype(a,b);
    if (a->kind == K::Fun && b->args.empty()) return true;
    if (a->args.size() != b->args.size())
        return false;
    if (productKind(a->kind) || a->kind == K::Fun || a->kind == K::Adt) {
        if (a->kind == K::Adt && (a->module != b->module || a->name != b->name)) return false;
        for (size_t i = 0; i < a->args.size(); ++i) {
            bool contravariant = a->kind == K::Fun && i+1 != a->args.size();
            if (!(contravariant ? subtype(b->args[i],a->args[i]) : subtype(a->args[i],b->args[i])))
                return false;
        }
        return true;
    }
    return false;
}

namespace {
bool nativeDeclaration(const Ty& t) {
    return t->kind==K::Product && t->name.starts_with('#') && t->layout &&
           t->layout->key.second==-1 && t->layout->mode=="native";
}
} // namespace

bool hasNativeRecord(const Ty& t) {
    return t && (nativeDeclaration(t) || std::ranges::any_of(t->args,hasNativeRecord));
}

Ty requiredMapField(const Ty& map, const Ty& key) {
    auto domain=base(map);
    // Removing earlier pattern matches preserves every required input key.
    if (domain->kind==K::Difference) return requiredMapField(domain->args[0],key);
    if (domain->kind==K::Union) {
        Types values;
        for (auto& arm : domain->args) {
            auto value=requiredMapField(arm,key);
            if (!value) return {};
            values.push_back(value);
        }
        return unionOf(std::move(values));
    }
    if (domain->kind!=K::Map) return {};
    Ty value;
    for (auto& field : domain->args) {
        if (!equal(field->args[0],key)) continue;
        if (value || field->name!=":=") return {};
        value=field->args[1];
    }
    return value;
}

// A wider structural domain can cover another value without establishing
// that the latter was constructed from the same record declaration. Check
// nested positions too, since a later projection may flow into a cell.
bool preservesRecords(const Ty& actual, const Ty& required) {
    if (actual==required || actual->kind==K::Bottom || required->kind==K::Any) return true;
    if (!hasNativeRecord(required) &&
        (!hasNativeRecord(actual) || !contains(actual,K::Fun))) return true;
    auto a=base(actual), b=base(required);
    if (a->kind==K::Difference) return preservesRecords(a->args[0],b);
    if (b->kind==K::Difference) return preservesRecords(a,b->args[0]);
    if (a->kind==K::Union)
        return std::ranges::all_of(a->args,[&](auto& arm){return preservesRecords(arm,b);});
    if (b->kind==K::Union) {
        // Several alternatives may jointly cover a value. For example
        // {Flag, R} need not have a statically known boolean tag.
        Types possible;
        for (auto& arm : b->args)
            if (preservesRecords(a,arm)) possible.push_back(arm);
        return possible.size()==b->args.size() ||
               (!possible.empty() && subtype(a,ty(K::Union,{},std::move(possible))));
    }
    if (nativeDeclaration(b) && (a->name!=b->name || a->module!=b->module ||
                                 !sameLayout(a,b))) return false;
    if (a->kind==K::Map && b->kind==K::Map) {
        for (auto& field : b->args)
            if (!preservesRecords(mapValueType(a,field->args[0]),field->args[1])) return false;
        return true;
    }
    if (a->kind==K::Cons && b->kind==K::List)
        return preservesRecords(a->args[0],b->args[0]) && preservesRecords(a->args[1],b);
    if (a->kind!=b->kind || a->args.size()!=b->args.size())
        return a->kind==K::Nil || b->args.empty();
    for (size_t i=0;i<b->args.size();++i) {
        // A function will be called with the caller's promised inputs.
        // Its own input requirements must therefore accept those values.
        bool input=b->kind==K::Fun && i+1<b->args.size();
        if (input ? !preservesRecords(b->args[i],a->args[i])
                  : !preservesRecords(a->args[i],b->args[i])) return false;
    }
    return true;
}

namespace {
// Preserve numeric formats and capability restrictions across a join.
// Either can still affect a checked use after projecting a nested field.
bool sameValueMetadata(const Ty& a,const Ty& b) {
    if (a==b) return true;
    // A field may already be a join when its enclosing aggregate joins.
    // Every source alternative needs a covering arm with its own format.
    if (a->kind==K::Union)
        return std::ranges::all_of(a->args,[&](const Ty& arm){return sameValueMetadata(arm,b);});
    if (b->kind==K::Union)
        return std::ranges::any_of(b->args,[&](const Ty& arm){
            return subtype(a,arm) && sameValueMetadata(a,arm);
        });
    if (a->usageLimit!=b->usageLimit) return false;
    if ((simpleInt(a) && simpleInt(b)) || (a->kind==K::Float && b->kind==K::Float))
        return equal(numericFormat(a),numericFormat(b));
    if (a->kind==K::Cons && b->kind==K::List)
        return sameValueMetadata(a->args[0],b->args[0]) && sameValueMetadata(a->args[1],b);
    if (a->kind==K::Map && b->kind==K::Map) {
        if (equal(a,b)) {
            for (size_t i=0;i<a->args.size();++i)
                if (!sameValueMetadata(a->args[i]->args[1],b->args[i]->args[1])) return false;
            return true;
        }
        // Compare with each declared constraint. The format of one
        // literal field cannot stand in for the rest of a key domain.
        for (auto& field : b->args)
            if (!sameValueMetadata(mapValueType(a,field->args[0]),field->args[1])) return false;
        return true;
    }
    if (a->kind!=b->kind || a->args.size()!=b->args.size()) return true;
    for (size_t i=0;i<a->args.size();++i)
        if (!sameValueMetadata(a->args[i],b->args[i])) return false;
    return true;
}

// A larger structural domain can hide a mode or a resource in a nested
// field. Keep the alternatives until ownership and usage checks see them.
bool coveredBy(const Ty& a,const Ty& b) {
    if (!sameValueMetadata(a,b)) return false;
    // base(fin(N)) and base(fin(M)) both denote non-negative integers.
    // This is a representation fact. Removing a branch would change the
    // domain that a declaration assumes and a caller must prove. Recurse
    // through the field types as well so that projections keep their bounds.
    if (dependent(a) || dependent(b) || containsRestrictedValue(a) || containsRestrictedValue(b))
        return equal(a,b);
    return subtype(a,b) && preservesRecords(a,b);
}

// Simplifying an ordinary union can flatten all of its named alternatives.
// Preserve the common constructor separately. Different named constructors
// remain a valid structural union, but cannot select one Behaviour instance.
Ty joinedApplications(const Types& items,const Ty& result) {
    Types heads;
    bool unanimous=true;
    for (auto& item : items) {
        if (item->kind==K::Bottom) continue;
        if (auto app=constructorApplication(item)) heads.push_back(app);
        else {
            unanimous=false;
            auto& options=item->origins.possible;
            heads.insert(heads.end(),options.begin(),options.end());
        }
    }
    if (heads.empty()) return result;
    auto& first=heads.front();
    auto sameHead=[](const Ty& a,const Ty& b) {
        return a->name==b->name && a->module==b->module;
    };
    // A structural path prevents selection, but must not erase a named
    // path that could conflict with a later input of an enclosing join.
    if (!unanimous || !std::ranges::all_of(heads,[&](auto& h){return sameHead(h,first);})) {
        std::ranges::stable_sort(heads,[](const Ty& a,const Ty& b) {
            return std::tie(a->module,a->name)<std::tie(b->module,b->name);
        });
        heads.erase(std::ranges::unique(heads,sameHead).begin(),heads.end());
        return withOrigins(result,{{},std::move(heads)});
    }
    // An abstract application already represents itself.
    if (result->kind==K::Hkt && !result->origins) return result;
    if (std::ranges::all_of(heads,[&](const Ty& head){ return head==first; }))
        return withOrigins(result,{first});
    Types elements;
    for (auto& head : heads) elements.push_back(head->args.at(0));
    return withOrigins(result,{withArgs(first,{unionOf(std::move(elements))})});
}
// A structural subtype may be discarded by union simplification. Its
// projections can still supply a different named constructor. Never
// rebuild the logical union here, especially inside an invariant cell.
Ty mergeFields(Ty wider,const Ty& narrower,bool metadata) {
    if (wider==narrower || narrower->kind==K::Bottom) return wider;
    auto a=wider->origins.selected;
    auto b=narrower->origins.selected;
    if (a && b) {
        if (a->module!=b->module || a->name!=b->name)
            wider=joinedApplications({wider,narrower},wider);
        else if (a!=b) {
            auto arg=mergeFields(a->args.at(0),b->args.at(0),true);
            wider=withOrigins(wider,{withArgs(a,{arg})});
        }
        // The application and its expansion typically share a subtree.
        // Follow only named arguments while already on the named spine.
        if (metadata) return wider;
    } else if (wider->origins || narrower->origins ||
               (wider->kind==K::Hkt)!=(narrower->kind==K::Hkt)) {
        wider=joinedApplications({wider,narrower},wider);
    }

    auto fields=wider->args;
    if (wider->kind==K::Map && narrower->kind==K::Map) {
        for (auto& field : fields) {
            const auto& key=field->args[0];
            auto value=mapValueType(narrower,key);
            field=withArgs(field,{key,mergeFields(field->args[1],value,metadata)});
        }
    } else if (wider->kind==K::Union) {
        // Branch order and the number of refinements can differ. Only
        // a covering arm receives evidence from the narrower alternative.
        auto add=[&](const Ty& arm) {
            for (auto& target : fields)
                if (coveredBy(arm,target))
                    target=mergeFields(target,arm,metadata);
        };
        if (narrower->kind==K::Union)
            std::ranges::for_each(narrower->args,add);
        else
            add(narrower);
    } else if (wider->kind==K::List && narrower->kind==K::Cons) {
        fields[0]=mergeFields(fields[0],itemType(narrower),metadata);
    } else {
        if (wider->kind!=narrower->kind || fields.size()!=narrower->args.size()) return wider;
        if (wider->kind!=K::Product && wider->kind!=K::Cons && wider->kind!=K::List &&
            wider->kind!=K::Fun && !sameTypeHead(wider,narrower)) return wider;
        for (size_t i=0;i<fields.size();++i)
            fields[i]=mergeFields(fields[i],narrower->args[i],metadata);
    }
    return withArgs(wider,std::move(fields));
}
} // namespace

Ty mergeConstructorEvidence(const Ty& domain,const Ty& source) {
    return mergeFields(domain,source,false);
}

Ty unionOf(Types items, Loc loc) {
    Types out;
    for (auto& x : items) {
        if (x->kind == K::Union)
            out.insert(out.end(),x->args.begin(),x->args.end());
        else if (x->kind != K::Bottom)
            out.push_back(x);
    }
    Types kept;
    for (auto& item : out) {
        auto existing=std::ranges::find_if(kept,[&](const Ty& b){ return coveredBy(item,b); });
        if (existing!=kept.end()) {
            *existing=mergeConstructorEvidence(*existing,item);
            continue;
        }
        std::erase_if(kept,[&](const Ty& a){
            if (!coveredBy(a,item)) return false;
            item=mergeConstructorEvidence(item,a);
            return true;
        });
        kept.push_back(item);
    }
    if (kept.empty()) return ty(K::Bottom);
    auto result=kept.size()==1 ? kept.front() : ty(K::Union,{},std::move(kept),{},std::move(loc));
    return joinedApplications(items,result);
}

Ty meet(const Ty& a, const Ty& b) {
    if (subtype(a,b)) return a;
    if (subtype(b,a)) return b;
    if (a->kind == K::Union) {
        Types xs;
        for (auto& x : a->args)
            xs.push_back(meet(x,b));
        return unionOf(xs);
    }
    if (b->kind == K::Union) return meet(b,a);
    if (a->kind == K::Difference) return subtract(meet(a->args[0],b),a->args[1]);
    if (b->kind == K::Difference) return meet(b,a);
    if (auto x = base(a); x != a) return meet(x,base(b));
    if (auto x = base(b); x != b) return meet(a,x);
    if (simpleInt(a) && simpleInt(b))
        return range(maxLo(lower(a),lower(b)),minHi(upper(a),upper(b)));
    if (a->kind == K::List && b->kind == K::List)
        return list(meet(a->args[0],b->args[0]));
    if (a->kind == K::List && b->kind == K::Cons) return meet(pairOf(a),b);
    if (a->kind == K::Cons && b->kind == K::List) return meet(a,pairOf(b));
    if (productKind(a->kind) && a->kind == b->kind && a->args.size() == b->args.size()) {
        Types fields;
        for (size_t i = 0; i < a->args.size(); ++i)
            fields.push_back(meet(a->args[i],b->args[i]));
        return product(a->kind,fields);
    }
    if (a->kind == K::Map && b->kind == K::Map) return intersectMaps(a,b);
    return ty(K::Bottom);
}

// Distribute a product difference one coordinate at a time. Earlier
// coordinates must match the removed product. Later ones are unconstrained.
Ty subtract(const Ty& a, const Ty& b) {
    if (b->kind == K::Bottom) return a;
    if (a->kind == K::Union) {
        Types items;
        for (auto& x : a->args)
            items.push_back(subtract(x,b));
        return unionOf(items);
    }
    if (b->kind == K::Union) {
        Ty rest = a;
        for (auto& x : b->args)
            rest = subtract(rest,x);
        return rest;
    }
    if (subtype(a,b)) return ty(K::Bottom);
    if (a->kind == K::Difference)
        return ty(K::Difference,{}, {a->args[0],unionOf({a->args[1],b})});
    if (b->kind == K::Difference)
        return unionOf({subtract(a,b->args[0]),meet(a,b->args[1])});
    if (auto x = base(a); x != a) return subtract(x,base(b));
    if (auto x = base(b); x != b) return subtract(a,x);
    if (meet(a,b)->kind == K::Bottom) return a;
    if (simpleInt(a) && simpleInt(b)) {
        Types intervals;
        if (auto lo = lower(b)) intervals.push_back(range(lower(a),*lo-1));
        if (auto hi = upper(b)) intervals.push_back(range(*hi+1,upper(a)));
        return unionOf(intervals);
    }
    if (a->kind == K::List) {
        if (b->kind == K::Nil)
            return pairOf(a);
        if (b->kind == K::Cons)
            return unionOf({ty(K::Nil),subtract(pairOf(a),b)});
    }
    if (a->kind == K::Cons && b->kind == K::List)
        return subtract(a,pairOf(b));
    if (productKind(a->kind) && a->kind == b->kind && a->args.size() == b->args.size()) {
        Types result;
        auto prefix = a->args;
        for (size_t i = 0; i < prefix.size(); ++i) {
            auto row = prefix;
            row[i] = subtract(prefix[i],b->args[i]);
            result.push_back(product(a->kind,row));
            prefix[i] = meet(prefix[i],b->args[i]);
            if (prefix[i]->kind == K::Bottom) break;
        }
        return unionOf(result);
    }
    return ty(K::Difference,{}, {a,b});
}

std::string contractAtom(const std::string& value) {
    if (!value.empty() && value[0]>='a' && value[0]<='z' &&
        std::ranges::all_of(value,[](unsigned char c) {
            return (c>='a' && c<='z') || (c>='A' && c<='Z') ||
                   (c>='0' && c<='9') || c=='_' || c=='@';
        }))
        return value;
    std::string text="'";
    for (unsigned char c : value) {
        if (c<32 || c==127) {
            constexpr char hex[]="0123456789abcdef";
            text+="\\x";
            text+=hex[c>>4];
            text+=hex[c&15];
        } else {
            if (c=='\'' || c=='\\') text+='\\';
            text+=static_cast<char>(c);
        }
    }
    return text+"'";
}

namespace {
struct TypeText {
    bool contract;
    bool namedArgument{};
    std::string display(const Types& args,std::string_view sep=", ") const;
    std::string show(const Ty& t) const;
    std::string represented(const Ty& t) const;
    std::string body(const Ty& t) const;
    std::string name(const std::string& value) const {
        return contract ? contractAtom(value) : value;
    }
};

std::string TypeText::display(const Types& args,std::string_view sep) const {
    std::vector<std::string> results;
    for (const auto& x : args) results.push_back(show(x));
    return join(results,sep);
}
std::string TypeText::show(const Ty& t) const {
    if (!contract || !t) return body(t);
    if (!t->origins.possible.empty()) {
        auto heads=TypeText{true,true}.display(t->origins.possible);
        auto origins="possible_applications[" + heads + "]";
        return namedArgument ? origins : origins + "(" + represented(t) + ")";
    }
    if (!t->origins.selected) return represented(t);
    // The expansion alone loses the receiver of a static operation and
    // can even omit its argument. Follow the named spine in that argument
    // without expanding the same nested alias tree along both edges.
    auto head = TypeText{true, true}.show(t->origins.selected);
    if (namedArgument) return head;
    return "application[" + head + "](" + represented(t) + ")";
}
std::string TypeText::represented(const Ty& t) const {
    if (!t->layout || t->layout->mode.empty()) return body(t);
    // The same logical product can have several native representations. A
    // field refinement changes the read type but leaves storage unchanged.
    const auto& layout = *t->layout;
    auto id = name(layout.module) + ":";
    if (layout.key.second == -1) id += "#" + name(layout.key.first);
    else id += name(layout.key.first) + "/" + std::to_string(layout.key.second);
    std::vector<std::string> fields;
    for (size_t i = 0; i < layout.fieldNames.size(); ++i) {
        auto field = name(layout.fieldNames[i]);
        if (i < layout.fieldStorage.size() &&
            (i+1 >= t->args.size() || !equal(layout.fieldStorage[i],t->args[i+1])))
            field += " :: " + show(layout.fieldStorage[i]);
        fields.push_back(std::move(field));
    }
    return "layout(" + id + ", " + layout.mode + ", align=" + std::to_string(layout.alignment)
        + ", " + body(t) + ", fields=[" + join(fields,", ") + "])";
}
std::string TypeText::body(const Ty& t) const {
    if (!t) return "?";
    auto& xs = t->args;
    auto call = [&](const std::string& name){return name + "(" + display(xs) + ")";};
    switch (t->kind) {
    case K::Any: return "term()";
    case K::Bottom: return "none()";
    case K::Atom: return "atom()";
    case K::Literal: return name(t->name);
    case K::Integer: case K::Unbounded: case K::Var: case K::Value: case K::Meta: case K::Level:
        return t->name;
    case K::Float: return t->module=="ebi" ? "ebi:" + t->name + "()" : "float()";
    case K::Pid: return "pid()";
    case K::Port: return "port()";
    case K::Reference: return "reference()";
    case K::Map: {
        if (xs.empty() && t->name.empty()) return "map()";
        if (!contract) return "#{" + display(xs) + "}";
        // A map declaration constrains keys independently of their order.
        // Do not sort literal writes or fields of a positional product.
        using Field = std::pair<std::string,std::string>;
        std::vector<Field> fields;
        for (auto& f : xs)
            fields.emplace_back(show(f->args[0])," " + f->name + " " + show(f->args[1]));
        if (t->name.empty()) std::ranges::stable_sort(fields,{},&Field::first);
        std::vector<std::string> parts;
        for (auto& [key,value] : fields) parts.push_back(key+value);
        return "#{" + join(parts,", ") + "}";
    }
    case K::Tuple: return "tuple()";
    case K::Product: return "{" + display(xs) + "}";
    case K::Record: {
        std::vector<std::string> fields;
        for (auto& f : xs) fields.push_back(name(f->name)+" :: "+show(f->args[0]));
        return "#"+name(t->name)+"{"+join(fields,", ")+"}";
    }
    case K::Binary: return t->name == "empty" ? "<<>>" : "binary()";
    case K::Bits: return "bitstring()";
    case K::Range:
        if (t->module=="ebi") return "ebi:" + t->name + "()";
        if (!lower(t) && !upper(t)) return "integer()";
        if (equal(t,natural())) return "non_neg_integer()";
        if (equal(t,range(1,{}))) return "pos_integer()";
        return display(xs,"..");
    case K::List: return "[" + show(xs[0]) + "]";
    case K::Nil: return "[]";
    case K::Cons:
        // A nonempty spine and a list of a union can both print [A | [A]].
        return contract ? call("cons") : "[" + display(xs," | ") + "]";
    case K::Fun:
        if (xs.empty()) return "fun()";
        return "fun((" + display(Types(xs.begin(),xs.end()-1)) + ") -> " + show(xs.back()) + ")";
    case K::Difference: return "(" + display(xs," \\ ") + ")";
    case K::Union: return display(xs," | ");
    case K::Hkt: case K::Name: case K::Adt:
        return call((t->module.empty() ? "" : name(t->module)+":") + name(t->name));
    case K::App:
        return "ebi:app(" + name(t->module) + ":" + name(t->name) + (xs.empty() ? "" : ", "+display(xs)) + ")";
    default: return call("ebi:" + t->name);
    }
}

} // namespace

std::string display(const Types& args,std::string_view sep) {
    return TypeText{false}.display(args,sep);
}
std::string show(const Ty& t) { return TypeText{false}.show(t); }
std::string contractType(const Ty& t) { return TypeText{true}.show(t); }
std::string contractTypes(const Types& args) { return TypeText{true}.display(args); }

std::string expectedAndActual(const Ty& expected, const Ty& actual) {
    auto want = show(expected), got = show(actual);
    // The compact runtime form can show two different contracts identically.
    if (want == got || contains(expected,K::Map) || contains(actual,K::Map)) {
        want = contractType(expected);
        got = contractType(actual);
    }
    return "expected " + want + ", got " + got;
}

std::string witness(const Ty& t) {
    if (t->kind == K::Union) return witness(t->args.front());
    if (t->kind == K::Product) {
        std::vector<std::string> xs;
        for (auto& a : t->args) xs.push_back(witness(a));
        return "{" + join(xs,", ") + "}";
    }
    if (t->kind == K::Cons) return "[" + witness(t->args[0]) + " | " + witness(t->args[1]) + "]";
    if (t->kind == K::List) return "[]";
    if (t->kind == K::Range)
        return lower(t).value_or(upper(t).value_or(0)).get_str();
    return show(t);
}
} // namespace ebi
