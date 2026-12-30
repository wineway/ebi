#include "ebi/checker.hpp"
#include "ebi/heap.hpp"
#include "ebi/arrays.hpp"
#include "ebi/numbers.hpp"
#include "ebi/contracts.hpp"
#include "ebi/generic_resources.hpp"
#include "permissions.hpp"
#include "ebi/specialize.hpp"
#include "ebi/generics.hpp"
#include "ebi/tuple_expansion.hpp"
#include "contract_types.hpp"
#include "map_types.hpp"
#include "pattern_coverage.hpp"

#include <algorithm>
#include <ranges>

namespace ebi {
namespace {
// Unification discovers the shape a private parameter must have, but
// the permissions demanded by its uses do not authorize those uses.
Ty inferredInput(Ty t) {
    if (!resourceType(t)) return t;
    if (modeType(t) && (t->name == "unique" || t->name == "borrow_mut"))
        return inferredInput(t->args[0]);
    Types fields;
    for (auto& child : t->args) fields.push_back(inferredInput(child));
    return withArgs(t, std::move(fields));
}

Ty number() { return unionOf({range({},{}),ty(K::Float)}); }
bool isList(const Ty& t) {
    return t->kind==K::Cons || t->kind==K::List || t->kind==K::Nil || t->kind==K::Vector;
}
bool integerLike(const Ty& t) {
    return subtype(t,range({},{}));
}
Node resultNode(Node term) {
    while (term && (term->op==Op::Match || term->op==Op::Block) && !term->args.empty())
        term=term->args.back();
    return term;
}

// An ordinary call is a single evaluation. Its checked postcondition
// can supply evidence for that result without replaying the call in Rocq.
Ty observedResult(const Node& call) {
    if (call->op!=Op::Call || !call->target || call->target->pure() ||
        call->target->external || call->origin || !call->type || !call->valueId) return {};
    auto& t=call->type;
    if (t->kind!=K::Nat && t->kind!=K::Index && t->kind!=K::Vector &&
        t->kind!=K::Fin && !finUnion(t) &&
        !(t->kind==K::Integer && subtype(t,natural()))) return {};
    return ty(K::Value,"result"+std::to_string(call->valueId),{},{},call->loc);
}
Subst sequenceDomains(const Function& f) {
    Subst result;
    if (f.sig) {
        for (auto& t : f.sig->inputs)
            if (t->kind==K::Val && t->args[0]->kind==K::Value &&
                (t->args[1]->kind==K::Vector || t->args[1]->kind==K::List))
                result.emplace(t->args[0]->name,t->args[1]);
    }
    return result;
}
bool ordinaryData(const Ty& t) {
    // A declaration alone cannot supply a machine format, a resource or
    // any of the proof-bearing components nested inside an aggregate.
    if (t->kind>=K::Record || t->kind==K::Name || t->module=="ebi" || t->layout)
        return false;
    return std::ranges::all_of(t->args,ordinaryData);
}
// Plain value domains constrain the completed aggregate. Checking a
// branch in isolation would also constrain overwritten values or fields
// of a constructor that never returns. Keep context for type-directed
// expressions (machine formats, references, callbacks and type variables).
Ty memberHint(const Ty& expected) {
    if (expected && ordinaryData(expected) && !contains(expected,K::Fun) &&
        !contains(expected,K::Var) && !contains(expected,K::Meta)) return {};
    return expected;
}
// Use all compatible shapes for contextual typing. The original union
// still constrains the complete value at the argument or result boundary.
Ty constructorHint(const Ty& expected,const auto& accepts) {
    if (!expected || expected->kind!=K::Union) return expected;
    Types candidates;
    for (auto& row : expected->args)
        if (accepts(row)) candidates.push_back(row);
    return candidates.empty() ? Ty{} : unionOf(std::move(candidates));
}
// Project each possible shape before joining the results. Projecting
// the union of all list elements first also mixes heads into tails.
Ty projectAlternatives(const Ty& input,const auto& project) {
    auto t=base(input);
    if (t->kind==K::Difference) return projectAlternatives(t->args[0],project);
    if (t->kind==K::Bottom) return t;
    if (t->kind!=K::Union) return project(t);
    Types results;
    for (auto& arm : t->args) results.push_back(projectAlternatives(arm,project));
    return unionOf(std::move(results));
}
bool pureVariable(const Ty& t) {
    return t->kind==K::Var || t->kind==K::Meta;
}
// A runtime caller has no totality guarantee. Only discard already
// evaluated values and trees of checked total functions applied to them.
// In particular a pure-only call can still throw or diverge, and a match
// can introduce a binding that is read by a later runtime expression.
bool discardableArgument(const Node& e) {
    switch (e->op) {
    case Op::Var: case Op::Int: case Op::Float: case Op::Atom: case Op::String:
    case Op::Nil: case Op::Ref:
        return true;
    case Op::Call:
        if (!e->target || e->target->mode!=Mode::Total || e->target->external) return false;
        [[fallthrough]];
    case Op::Tuple: case Op::Cons:
        return std::ranges::all_of(e->args,discardableArgument);
    default:
        return false;
    }
}
Ty callable(const Ty& t) {
    auto inner = t;
    while (inner && modeType(inner))
        inner = inner->args[0];
    return inner && inner->kind == K::Fun ? inner : t;
}
void freeTypes(const Ty& t,std::set<std::string>& vars) {
    if (t->kind==K::Var) vars.insert(t->name);
    for (auto& a : t->args) freeTypes(a,vars);
}
// Branches check their tails immediately, including branches nested inside
// constructors. Keep the fixed structure, but leave value positions open
// until *all* contributions are known. Callback domains, constructor heads
// and index constraints still use their own contextual typing rules.
Ty valueHint(const Ty& t) {
    if (t->kind==K::Var) return ty(K::Any);
    if (t->kind!=K::Product && t->kind!=K::List && t->kind!=K::Cons &&
        t->kind!=K::Map && t->kind!=K::Union && !modeType(t)) return t;
    auto fields=t->args;
    for (auto& field : fields) field=valueHint(field);
    return withArgs(t,std::move(fields));
}
// A callback can produce another candidate. Only an accumulator must
// already admit its next iteration. Widen its literal seed in the context
// of the lambda, without changing a binding or a narrowed machine format.
Ty lambdaHint(const Ty& formal,Subst& known) {
    if (formal->args.empty()) return formal;
    auto& output=formal->args.back();
    for (size_t i=0;i+1<formal->args.size();++i) {
        if (output->kind!=K::Var || !equal(output,formal->args[i])) continue;
        if (auto it=known.find(output->name);it!=known.end()) {
            auto& seed=it->second;
            if (seed->kind==K::Integer && !numericFormat(seed)) seed=range({},{});
            if (seed->kind==K::Nil) seed=list(ty(K::Any));
        }
        return formal;
    }
    auto fields=formal->args;
    fields.back()=valueHint(output);
    return withArgs(formal,std::move(fields));
}
// A direct decimal literal can take a machine format from a resolved
// context. A closed literal constructor has no bindings or effects, so we
// can type its literals after the independent values, just like callbacks.
bool contextualLiteral(const Node& e) {
    bool decimal=false;
    auto literal=[&](auto&& self,const Node& x) -> bool {
        if (x->sourceConstraint || x->stack || x->gc ||
            (x->op==Op::Map && x->text=="update")) return false;
        switch (x->op) {
        case Op::Float: decimal=true; return x->numericLiteral;
        case Op::Int: return x->numericLiteral;
        case Op::Atom: case Op::String: case Op::Nil: return true;
        case Op::Map: case Op::Field: case Op::Tuple: case Op::Cons:
            return std::ranges::all_of(x->args,[&](const Node& arg){return self(self,arg);});
        default: return false;
        }
    };
    return literal(literal,e) && decimal;
}
bool shapeFits(const Ty& actual,const Ty& formal) {
    if (pureVariable(formal)) return true;
    // A variant payload may itself be a generic callback. Infer from its
    // domain and range before applying the full function subtyping check.
    if (formal->kind==actual->kind &&
        (formal->kind==K::Product || (formal->kind==K::Fun && contains(formal,K::Var)))) {
        if (formal->args.size()!=actual->args.size()) return false;
        for (size_t i=0;i<formal->args.size();++i)
            if (!shapeFits(actual->args[i],formal->args[i])) return false;
        return true;
    }
    if (isList(formal) && isList(actual)) return true;
    // Check the tag and required keys before inferring the payload. An
    // unresolved value parameter cannot rule out the map alternative.
    if (formal->kind==K::Map && contains(formal,K::Var))
        return subtype(actual,valueHint(formal));
    return meet(base(actual),base(formal))->kind!=K::Bottom;
}
} // namespace

Ty tupleSizeType(const Ty& input) {
    return projectAlternatives(input,[](const Ty& t) {
        return t->kind==K::Product ? integer(t->args.size()) : natural();
    });
}

Ty Checker::meta() { return ty(K::Meta,"?"+std::to_string(++fresh)); }
Ty Checker::zonk(const Ty& t) {
    if (!t || solutions.empty()) return t;
    auto x=t;
    for (size_t i=0;i<=solutions.size();++i) {
        auto next=substitute(x,solutions);
        if (equal(x,next)) return next;
        x=next;
    }
    fail(current->loc,"cyclic inference constraint");
}
Ty Checker::instantiate(const Ty& t,const Env& env,Ty* original) {
    if (!t) return {};
    auto cache=program.normalizationCache && dependent(t);
    if (cache) {
        auto it=normalizations.find(t);
        if (it!=normalizations.end() && it->second.wordBits==program.wordBits &&
            it->second.env==env && it->second.solutions==solutions) {
            ++program.normalizationHits;
            if (original) *original=it->second.original;
            return it->second.result;
        }
        ++program.normalizationMisses;
    }
    auto x=zonk(substitute(t,env.indices));
    if (original) *original=x;
    auto result=contains(x,K::App) || (x->kind!=K::Predicate && contains(x,K::Calc))
        ? program.reduce(x) : x;
    if (cache) {
        // Bound retained environments even for a long function with many
        // distinct dependent subterms. Eviction only triggers recomputation.
        if (normalizations.size()>=256 && !normalizations.contains(t)) normalizations.clear();
        normalizations.insert_or_assign(t,Normalization{program.wordBits,env,solutions,x,result});
    }
    return result;
}
Ty Checker::generalize(const Ty& t,Subst& vars) {
    if (t->kind==K::Meta) {
        auto [it,_]=vars.emplace(t->name,ty(K::Var,"T"+std::to_string(vars.size())));
        return it->second;
    }
    Types args;
    for (auto& a : t->args) args.push_back(generalize(a,vars));
    return withArgs(t,args);
}
Ty Checker::originalResult(const Node& expr,const Ty& inferred) const {
    if (expr->type==inferred)
        if (auto it=originalResults.find(expr);it!=originalResults.end()) return it->second;
    return inferred;
}
Ty Checker::valueOf(const Node& x,const Env& env,bool original) {
    if (!x) return {};
    if (auto term=resultNode(x);term!=x) return valueOf(term,env,original);
    if (x->op==Op::Int) return integer(mpz_class(x->text));
    if (x->op==Op::Atom) return atom(x->text);
    if (x->op==Op::Var) {
        if (auto b=env.operand(x))
            return !original && b->inferredValue ? b->inferredValue : b->value;
        if (env.bindings.contains(x->text)) return {};
    }
    if (auto field=tupleProjection(x,env)) return valueOf(field,env,original);
    // Repeated field selection uses the checked external evaluation, even
    // when a successful guard refined its inferred type to a singleton.
    if (original && x->origin && x->type && x->type->kind==K::Integer) {
        auto observed=symbol(x->origin,"external");
        if (std::ranges::any_of(env.facts,[&](const Fact& fact) {
                return fact.op=="=" && equal(fact.lhs,observed) && equal(fact.rhs,x->type);
            })) return observed;
    }
    if (original && !x->origin) {
        if (auto it=joinedTerms.find(x);it!=joinedTerms.end() && it->second.value)
            return it->second.value;
        if (auto result=observedResult(x)) return result;
    }
    // Keep the carrier of a projected vector even when the source binding
    // later leaves this environment. A checked vector call has its own type.
    auto vectorOperand=[&](Node input) -> Ty {
        input=resultNode(input);
        while (auto projected=tupleProjection(input,env)) input=resultNode(projected);
        if (input->origin || !input->type || input->type->kind!=K::Vector) return {};
        if (input->op==Op::Call && input->target && input->target->mode==Mode::Total)
            return valueOf(input,env);
        if (auto result=observedResult(input))
            return ty(K::Val,"val",{result,originalResult(input,input->type)},"ebi",input->loc);
        if (auto it=joinedTerms.find(input);it!=joinedTerms.end() && it->second.value) {
            auto& result=it->second.value;
            if (result->kind==K::App) return result;
            auto carrier=input->type;
            if (it->second.length)
                carrier=withArgs(carrier,{it->second.length,carrier->args[1]});
            return ty(K::Val,"val",{result,carrier},"ebi",input->loc);
        }
        if (input->op!=Op::Var) return {};
        auto binding=env.operand(input);
        if (!binding || binding->origin || !binding->value) return {};
        auto& b=*binding;
        if (b.value->kind==K::App) return b.value;
        if (b.value->kind!=K::Value || !b.length) return {};
        auto carrier=withArgs(input->type,{b.length,input->type->args[1]});
        return ty(K::Val,"val",{b.value,carrier},"ebi",input->loc);
    };
    // Reuse the checked application in the proof, including its subtype
    // projection. A result annotation alone cannot justify explicit rfl.
    // An effectful call or a foreign result is never replayed here.
    if (original && x->op==Op::Call && x->target && x->target->mode==Mode::Total &&
        !x->target->external && !externalResults.contains(x->target) && !x->origin &&
        x->target->sig && (subtype(x->target->sig->output,natural()) ||
                           x->target->sig->output->kind==K::Vector)) {
        auto& inputs=x->target->sig->inputs;
        Types actual;
        for (size_t i=0;i<x->args.size() && i<inputs.size();++i) {
            auto& source=x->args[i];
            auto formal=inputs[i]->kind==K::Val ? inputs[i]->args[1] : inputs[i];
            Ty arg;
            if (formal->kind==K::Predicate && source->op==Op::Call && !source->target &&
                source->module=="ebi" && source->args.empty() && source->type &&
                (source->text=="auto" || source->text=="refl")) {
                // Preserve the supplied tactic and the separately checked
                // proposition, including its caller-side instantiation.
                arg=ty(K::Name,source->text,{source->type},"ebi",source->loc);
            } else if (formal->kind==K::Vector) {
                arg=vectorOperand(source);
            } else if (!ghost(formal) && subtype(formal,natural())) {
                arg=valueOf(source,env);
            } else if (subtype(formal,ty(K::Atom))) {
                arg=valueOf(source,env);
                if (arg && arg->kind==K::Value)
                    arg=ty(K::Val,"val",{arg,formal},"ebi",source->loc);
            }
            // A local Rocq definition still has the actual expression.
            // A standalone theorem must diagnose an unavailable operand,
            // never substitute the function's declared singleton for it.
            if (!arg) arg=ty(K::Meta,"value#"+std::to_string(source->valueId),{},{},source->loc);
            actual.push_back(arg);
        }
        if (actual.size()==inputs.size())
            return ty(K::App,x->target->key.first,std::move(actual),x->target->module,x->loc);
    }
    // A total definition must justify the result of this particular Apply.
    // The callback pass checks the target before Rocq resolves the local ID.
    // Never use the ID as an inference rewrite or a standalone assumption.
    if (original && x->op==Op::Apply && current && current->pure() && x->valueId && !x->origin &&
        x->type && equal(x->type,natural()))
        return ty(K::Meta,"value#"+std::to_string(x->valueId),{},{},x->loc);
    // A call-site substitution is also the source of an explicit proof.
    // Preserve the operation even when its inference view can drop +0.
    if (x->op==Op::BinaryOp && (x->text=="+" || x->text=="-" || x->text=="*") &&
        x->type && subtype(x->type,natural()) &&
        std::ranges::all_of(x->args,[](const Node& arg) {
            return arg->type && subtype(arg->type,natural());
        })) {
        auto a=valueOf(x->args[0],env,original),b=valueOf(x->args[1],env,original);
        if (a && b) {
            auto name=x->text=="+"?"add":x->text=="-"?"sub":"mul";
            return original ? ty(K::Calc,name,{a,b},"ebi",x->loc) : calc(name,{a,b});
        }
    }
    if (x->op==Op::Call && !x->target && x->text=="length" && x->args.size()==1) {
        auto& input=x->args[0];
        // A vector's index is propositionally equal to its measured length.
        // Only the measurement itself may be used for explicit reflexivity.
        if (original)
            if (auto subject=vectorOperand(input))
                return ty(K::Calc,"length",{subject},"ebi",x->loc);
        if (auto size=sizeOf(input,env,original)) return size;
        // A successful length/1 evaluation checked this particular list.
        if (input->origin) return symbol(input->origin,"extent");
    }
    if (x->type && (x->type->kind==K::Integer || x->type->kind==K::Literal)) return x->type;
    if (x->type && x->type->kind==K::Nat)
        return (original?originalResult(x,x->type):x->type)->args[0];
    if (x->origin && x->type && subtype(x->type,natural()))
        return symbol(x->origin,"external");
    return {};
}
Ty Checker::sizeOf(const Node& x,const Env& env,bool original) {
    if (!x) return {};
    if (auto term=resultNode(x);term!=x) return sizeOf(term,env,original);
    if (original && !x->origin)
        if (auto it=joinedTerms.find(x);it!=joinedTerms.end() && it->second.length)
            return it->second.length;
    if (x->op==Op::Var) {
        if (auto b=env.operand(x)) {
            if (!original && b->inferredLength) return b->inferredLength;
            if (b->length) return b->length;
        } else if (env.bindings.contains(x->text)) return {};
    }
    if (auto field=tupleProjection(x,env)) return sizeOf(field,env,original);
    if (x->op==Op::String) return integer(codepoints(x->text,x->loc).size());
    if (x->op==Op::Cons) {
        if (auto n=sizeOf(x->args[1],env,original))
            return original && n->kind!=K::Integer ? ty(K::Calc,"add",{n,integer(1)},"ebi",x->loc)
                                                   : calc("add",{n,integer(1)});
    }
    if (x->op==Op::BinaryOp && x->text=="++") {
        auto a=sizeOf(x->args[0],env,original),b=sizeOf(x->args[1],env,original);
        if (a && b) return original ? ty(K::Calc,"add",{a,b},"ebi",x->loc) : calc("add",{a,b});
    }
    if (x->type)
        if (auto len=lengthOf(original?originalResult(x,x->type):x->type)) return len;
    if (x->origin && x->type && subtype(x->type,list(ty(K::Any))))
        return symbol(x->origin,"extent");
    return {};
}

void Checker::rememberValue(Binding& b,const Node& source,Env& env) {
    if (auto term=valueOf(source,env)) {
        // bind() may have introduced a temporary witness before the actual
        // RHS was known. Its constraints do not describe a second value.
        if (b.value && !equal(term,b.value)) {
            std::erase_if(env.facts,[&](const Fact& fact) {
                return equal(fact.lhs,b.value) && fact.sources.size()==1 &&
                       fact.sources.front().bindingId==b.id;
            });
        }
        b.value=term;
        b.inferredValue=valueOf(source,env,false);
    }
    if (auto length=sizeOf(source,env)) {
        b.length=length;
        b.inferredLength=sizeOf(source,env,false);
    }
}

void Checker::obligation(const Node& e,const Env& env,const std::string& op,Ty lhs,Ty rhs,
                         IndexCheck check) {
    auto linked = current->pure() && check == IndexCheck::InContext;
    if (!linked && (!lhs || !rhs || contains(lhs,K::Meta) || contains(rhs,K::Meta)))
        fail(e->loc,"E_INDEX_EVIDENCE: cannot establish dependent constraint from an unknown value");
    // In a definition Rocq checks the actual term with its local binders,
    // including terms which cannot be named outside their match arm.
    Obligation goal{e->loc,current->name(),env.facts,{op,lhs,rhs},GoalKind::Index,
                    linked?current:nullptr};
    goal.binders=sequenceDomains(*current);
    goal.use=evidenceSite(e);
    program.record(std::move(goal));
}

void Checker::indices(const Ty& formal,const Ty& actual,const Node& x,Subst& subst,Env& env,bool calling,
                      IndexCheck check) {
    if (x->origin) {
        if ((formal->kind==K::Fin || finUnion(formal) || formal->kind==K::Nat || formal->kind==K::Index) &&
            !subtype(actual,natural())) missingEvidence(x,formal);
        if (formal->kind==K::Vector && !subtype(actual,list(ty(K::Any))))
            missingEvidence(x,formal);
        if (formal->kind==K::Val && !contains(formal->args[1],K::Var) &&
            !subtype(actual,formal->args[1])) missingEvidence(x,formal);
    }
    auto bindIndex=[&](const Ty& key,Ty n) {
        if (!n) n=value("unknown"+std::to_string(++fresh));
        if (calling && (key->kind==K::Value || key->kind==K::Var)) {
            auto [it,first]=subst.emplace(key->name,n);
            if (!first)
                obligation(x,env,"=",it->second,n,check);
        } else
            obligation(x,env,"=",substitute(key,subst),n,check);
    };
    switch (formal->kind) {
    case K::Vector: {
        auto n=actual==x->type ? sizeOf(x,env) : lengthOf(actual);
        if (!n && actual!=x->type) n=sizeOf(x,env);
        bindIndex(formal->args[0],n);
        break;
    }
    case K::Nat: case K::Index: case K::Val:
        if (formal->kind==K::Val && ghost(formal->args[1])) break;
        bindIndex(formal->args[0],valueOf(x,env));
        break;
    case K::Union:
        if (!finUnion(formal)) break;
        [[fallthrough]];
    case K::Fin: {
        auto domain=substitute(formal,subst);
        Ty v=valueOf(x,env);
        if (!v && simpleInt(actual) && upper(actual)) v=integer(*upper(actual));
        if (!v && x->origin) missingEvidence(x,formal);
        // An upper guard may precede the non-negative guard. At this point
        // the operand is a natural and its full checked interval is known.
        if (x->origin && v->kind!=K::Integer && upper(actual))
            env.facts.push_back({{"<=",v,integer(*upper(actual))},{evidenceSite(x)}});
        if (!v && current->pure()) v=ty(K::Meta,"value#"+std::to_string(x->valueId),{},{},x->loc);
        auto member=finMembership(v,domain);
        obligation(x,env,member.op,member.lhs,member.rhs,check);
        break;
    }
    case K::Adt: {
        if (actual->kind!=K::Adt || formal->module!=actual->module || formal->name!=actual->name ||
            formal->args.size()!=actual->args.size()) break;
        auto a=program.alias(formal);
        for (size_t i=0;i<a->indices.size();++i)
            if (a->indices[i]) bindIndex(formal->args[i],actual->args[i]);
        break;
    }
    default: break;
    }
}

// A Sigma's witness is local to the pair. Open the two types with the
// same value, keeping the input's refinements in a private scope. A
// forwarded pair need not expose a constructor in the current function.
void Checker::requirePair(const Node& e,const Ty& actual,const Ty& expected,Env& env) {
    if (requireAggregateArms(e,expected,env)) return;
    if (e->origin) missingEvidence(e,expected);
    auto scope=env;
    auto domain=[](const Ty& pair) {
        auto first=pair->args[0];
        if (pair->kind==K::Product) return first;
        return first->kind==K::Val ? first->args[1] : base(first);
    };
    auto field=[&](size_t i,const Ty& type) {
        if (actual->kind==K::Product) return tupleField(e,i,type,scope);
        // Reuse the pattern binder for a typed projection. It preserves
        // fin bounds, singletons and vector lengths without evaluating e.
        auto item=node(Op::Var,e->loc,"sigma"+std::to_string(fresh));
        item->valueId=e->valueId;
        bool linear=true;
        bind(item,type,scope,linear);
        return item;
    };
    auto first=field(0,domain(actual));
    require(first,first->type,domain(expected),scope,false,IndexCheck::Standalone);
    auto witness=valueOf(first,scope);
    if (!witness) witness=value("witness"+std::to_string(++fresh));
    auto body=[&](const Ty& pair) {
        if (pair->kind==K::Product) return pair->args[1];
        return substitute(pair->args[1],{{pair->args[0]->args[0]->name,witness}});
    };
    auto given=body(actual),need=body(expected);
    if (equal(given,need)) return;
    auto second=field(1,given);
    require(second,second->type,need,scope,false,IndexCheck::Standalone);
}

void Checker::require(const Node& e,const Ty& actual,const Ty& expected,Env& env,bool allowHint,
                      IndexCheck check) {
    if (!expected) return;
    Ty originalA,originalB;
    Ty a=instantiate(originalResult(e,actual),env,&originalA), b=instantiate(expected,env,&originalB);
    if (a->kind==K::Bottom || b->kind==K::Any) return;
    // A structural match at a checked argument or result boundary cannot
    // confer the declaration identity required by a native record.
    if (!preservesRecords(a,b) && subtype(a,b))
        fail(e->loc,"E_HEAP_STORAGE: value does not have the declared native record layout");
    auto pair=[](const Ty& type) {
        return type->kind==K::Sigma || (type->kind==K::Product && type->args.size()==2);
    };
    if ((a->kind==K::Sigma || b->kind==K::Sigma) && pair(a) && pair(b)) {
        auto& given=originalA->kind==a->kind?originalA:a;
        auto& need=originalB->kind==b->kind?originalB:b;
        if (!equal(given,need)) requirePair(e,given,need,env);
        return;
    }
    // A selected number can have different source terms on success and
    // mismatch. Check each returning arm with its original facts. A fresh
    // symbol for the joined result would discard both proofs.
    if (check==IndexCheck::InContext && e->type==actual &&
        (originalB->kind==K::Nat || originalB->kind==K::Index ||
         originalB->kind==K::Val || finUnion(originalB)) &&
        scopedMatch(aggregateSource(e,env)) && requireAggregateArms(e,originalB,env)) return;
    // Parameter binders have already been instantiated by apply(). A val
    // required here constrains both the value and the domain of that value.
    if (originalB->kind==K::Val && !ghost(originalB->args[1])) {
        obligation(e,env,"=",originalB->args[0],valueOf(e,env),IndexCheck::Standalone);
        require(e,actual,originalB->args[1],env,false,IndexCheck::Standalone);
        return;
    }
    if (finUnion(originalB) && a->kind!=K::Meta) {
        // Test one evaluated value against the whole declared union. In
        // particular fin(N) and fin(M) can have identical erased shapes.
        if (!subtype(a,natural())) {
            if (e->origin) missingEvidence(e,originalB);
            fail(e->loc,"E_INDEX_EVIDENCE: expected a natural number for "+show(originalB)+
                 ", got "+show(a));
        }
        Subst unused;
        indices(originalB,a,e,unused,env,false,check);
        return;
    }
    if (equal(a,b)) {
        // Equal normalized terms still need a record of their source indices.
        if (originalB->kind==originalA->kind && (b->kind==K::Vector || b->kind==K::Nat ||
            b->kind==K::Fin || b->kind==K::Index) && originalB->kind==b->kind) {
            auto term=originalA->args[0];
            if (e->type==actual && (b->kind==K::Nat || b->kind==K::Index)) {
                if (auto value=valueOf(e,env)) term=value;
            } else if (e->type==actual && b->kind==K::Vector) {
                if (auto length=sizeOf(e,env)) term=length;
            }
            obligation(e,env,"=",originalB->args[0],term,check);
        }
        return;
    }
    if (allowHint && e->origin && e->origin->hint && ordinaryData(b) &&
        subtype(e->origin->hint,b) && meet(a,e->origin->hint)->kind!=K::Bottom)
        return;
    if (b->kind==K::Meta) {
        solutions[b->name]=a;
        return;
    }
    if (a->kind==K::Meta) {
        solutions[a->name]=b;
        return;
    }
    if (current->pure() && (a->kind==K::App || b->kind==K::App || b->kind==K::Predicate ||
                            b->kind==K::Universe || b->kind==K::Prop))
        return;
    if (b->kind==K::Pi && a->kind==K::Pi) {
        auto left=base(a->args[0]), right=base(b->args[0]);
        auto body=substitute(a->args[1],{{a->args[0]->args[0]->name,b->args[0]->args[0]}});
        if (subtype(right,left) && subtype(body,b->args[1])) return;
    }
    bool container=b->kind==K::List || b->kind==K::Vector || b->kind==K::Map;
    bool indexed=(b->kind==K::Product || b->kind==K::Union || container) &&
                 (contains(b,K::Fin) || contains(b,K::Nat) || contains(b,K::Index) || contains(b,K::Val) ||
                  contains(b,K::Vector));
    if (indexed && requireAggregateArms(e,originalB,env)) return;
    if (indexed && container && a->kind!=K::Union &&
        requireContainer(e,originalA->kind==a->kind?originalA:a,
                         originalB->kind==b->kind?originalB:b,env,check)) return;
    if (b->kind==K::Product && a->kind==K::Product && a->args.size()==b->args.size() &&
        (e->op==Op::Tuple || indexed)) {
        auto& fields=originalA->kind==K::Product ? originalA->args : a->args;
        auto& expectedFields=originalB->kind==K::Product ? originalB->args : b->args;
        for (size_t i=0;i<a->args.size();++i) {
            auto field=tupleField(e,i,fields[i],env);
            auto actualField=fields[i];
            if (field->type && !subtype(actualField,field->type) && subtype(field->type,actualField))
                actualField=field->type;
            auto& need=expectedFields[i];
            if (need->kind==K::Fin && !field->origin &&
                actualField->kind!=K::Meta && !subtype(actualField,natural()))
                fail(field->loc,"E_INDEX_EVIDENCE: expected a natural number for "+show(need)+
                     ", got "+show(actualField));
            if (need->kind==K::Fin && !field->origin && field->valueId==e->valueId &&
                !equal(actualField,need)) {
                if (actualField->kind==K::Fin) {
                    obligation(field,env,"<=",actualField->args[0],need->args[0],IndexCheck::Standalone);
                    continue;
                }
                if (subtype(actualField,natural()) && !upper(actualField) && !valueOf(field,env))
                    fail(e->loc,"E_INDEX_EVIDENCE: tuple field "+std::to_string(i+1)+" has type "+
                         show(actualField)+", cannot establish "+show(need));
            }
            require(field,actualField,need,env,allowHint && !dependent(b),IndexCheck::Standalone);
        }
        return;
    }
    if (b->kind==K::Union && dependent(b) && a->kind!=K::Union) {
        auto& alternatives=originalB->kind==K::Union ? originalB->args : b->args;
        for (size_t i=0;i<b->args.size();++i)
            if (shapeFits(a,b->args[i])) {
                require(e,originalA,alternatives[i],env,false,check);
                return;
            }
        // A literal bound may make the payload itself disjoint, e.g.
        // {ok,0} against {ok,fin(0)}. A unique tag still identifies the
        // field to diagnose. Never pick between alternatives sharing a tag.
        if (a->kind==K::Product && !a->args.empty() && a->args[0]->kind==K::Literal) {
            Ty tagged;
            for (size_t i=0;i<b->args.size();++i) {
                auto& arm=b->args[i];
                if (arm->kind!=K::Product || arm->args.size()!=a->args.size() ||
                    !equal(arm->args[0],a->args[0])) continue;
                if (tagged) { tagged={}; break; }
                tagged=alternatives[i];
            }
            if (tagged && contains(tagged,K::Fin)) {
                require(e,originalA,tagged,env,false,check);
                return;
            }
        }
    }
    if (a->kind==K::Union && dependent(b)) {
        for (auto& branch : a->args) require(e,branch,b,env,false,check);
        return;
    }
    if (dependent(b)) {
        Subst unused;
        indices(originalB->kind==b->kind?originalB:b,originalA->kind==a->kind?originalA:a,
                e,unused,env,false,check);
        if (b->kind==K::Vector && isList(a)) {
            auto item=itemType(a);
            if (subtype(item,b->args[1]) || (current->pure() && dependent(b->args[1]))) return;
        } else if (b->kind==K::Fin || b->kind==K::Nat || b->kind==K::Index) {
            if (subtype(a,natural()) || (current->pure() && check==IndexCheck::InContext && integerLike(a))) return;
        } else if (b->kind==K::Val && subtype(a,b->args[1])) return;
        else if (b->kind==K::Adt && a->kind==K::Adt && a->module==b->module && a->name==b->name &&
                 a->args.size()==b->args.size()) {
            auto def=program.alias(b);
            bool ok=true;
            for (size_t i=0;i<b->args.size();++i)
                if (!def->indices[i] && !subtype(a->args[i],b->args[i])) ok=false;
            if (ok) return;
        }
    }
    if (subtype(a,b)) return;
    if (a->kind==K::Var && current->sig && current->sig->constraints.contains(a->name) &&
        !usageConstraint(current->sig->constraints.at(a->name)) &&
        subtype(current->sig->constraints.at(a->name),b)) return;
    if (e->origin) missingEvidence(e,b);
    auto message="type mismatch in "+current->name()+": "+expectedAndActual(b,a);
    if (b->kind==K::Map && subtype(a,ty(K::Map))) {
        for (const auto& field : b->args) {
            auto& key=field->args[0];
            if (field->name==":=" && !mapKey(key).empty() && !requiredMapField(a,key)) {
                message+=" (required key "+contractType(key)+" is not guaranteed)";
                break;
            }
        }
    }
    fail(e->loc,message);
}

void Checker::unify(const Ty& formal,const Ty& actual,const Node& e,Subst& subst,Env& env,
                    Subst* callbackInputs) {
    auto a=zonk(actual);
    if (a->kind==K::Bottom) return;
    if (modeType(formal)) {
        unify(formal->args[0],modeType(a)?a->args[0]:a,e,subst,env,callbackInputs);
        return;
    }
    if (heapCell(formal) && heapCell(base(a))) {
        unify(formal->args.front(),base(a)->args.front(),e,subst,env,callbackInputs);
        return;
    }
    // A variable for the complete argument keeps its mode. Variables
    // inside its shape infer from the payload after removing access modes.
    if (formal->kind != K::Var) {
        while (modeType(a) && a->name != "local" && a->name != "once")
            a = zonk(a->args[0]);
        if (a->kind == K::Bottom)
            return;
    }
    if (formal->kind==K::Var) {
        auto [it,first]=subst.emplace(formal->name,a);
        // Equal value domains can retain different machine formats after
        // narrowing. Let the union operation check that metadata as well.
        if (!first && it->second!=a)
            it->second=unionOf({it->second,a});
        return;
    }
    // A mode on a whole aggregate or callback leaves its shape intact.
    // Inspect that shape only for inference. The original argument still
    // determines ownership, permissions and callback usage.
    if (modeType(a) && (formal->kind==K::Product || formal->kind==K::Cons ||
                        formal->kind==K::List || formal->kind==K::Union || formal->kind==K::Fun)) {
        unify(formal,a->args[0],e,subst,env,callbackInputs);
        return;
    }
    if (formal->kind==K::Hkt && a->kind==K::Hkt) {
        if (formal->name!=a->name || formal->module!=a->module)
            fail(e->loc,"E_HKT_MISMATCH: expected "+show(formal)+", got "+show(a));
        unify(formal->args.at(0),a->args.at(0),e,subst,env,callbackInputs);
        return;
    }
    // A bound is a constraint, never a candidate for inference by shape.
    // Check the complete disjunction once all arguments have been bound.
    if (finUnion(formal)) return;
    if (formal->kind==K::Map) {
        // Look up each literal key across the whole actual union. A field
        // absent on one path cannot infer a parameter on the others. The
        // ordinary argument check still validates all fields after inference.
        for (auto& field : formal->args) {
            auto& key=field->args[0];
            auto& type=field->args[1];
            // The map expression is not evidence for a field's value index.
            if (field->name!=":=" || mapKey(key).empty() || !contains(type,K::Var) ||
                dependent(type)) continue;
            if (auto value=requiredMapField(a,key))
                unify(type,value,e,subst,env,callbackInputs);
        }
        return;
    }
    if (a->kind==K::Union) {
        if (formal->kind==K::Nat || formal->kind==K::Index || formal->kind==K::Val) {
            // The alternatives describe a single evaluation. Bind its
            // index once, even if the expression has no symbolic name.
            indices(formal,a,e,subst,env,true);
            if (formal->kind==K::Val) unify(formal->args[1],a,e,subst,env,callbackInputs);
            return;
        }
        for (auto& branch : a->args) unify(formal,branch,e,subst,env,callbackInputs);
        return;
    }
    if (formal->kind==K::Union) {
        for (auto& branch : formal->args)
            if (shapeFits(a,branch)) {
                unify(branch,a,e,subst,env,callbackInputs);
                break;
            }
        return;
    }
    if (arrayContainer(formal) && arrayContainer(base(a)) && formal->name==base(a)->name) {
        auto data=base(a);
        if (formal->args.size()==2 && formal->args[0]->kind==K::Value) {
            if (data->args.size()!=2)
                fail(e->loc,"E_ARRAY_LENGTH: a dynamic view cannot establish the shared length "+
                            show(formal->args[0]));
            auto [it,first]=subst.emplace(formal->args[0]->name,data->args[0]);
            if (!first && !equal(it->second,data->args[0]))
                fail(e->loc,"E_ARRAY_LENGTH: expected shared length "+show(it->second)+
                            ", got "+show(data->args[0]));
        }
        unify(formal->args.back(),data->args.back(),e,subst,env,callbackInputs);
        return;
    }
    if (dependent(formal) && formal->kind!=K::Fin)
        indices(formal,a,e,subst,env,true);
    if (formal->kind==K::Val) {
        unify(formal->args[1],a,e,subst,env,callbackInputs);
    } else if ((formal->kind==K::List || formal->kind==K::Vector) && isList(a)) {
        unify(formal->args.back(),itemType(a),e,subst,env,callbackInputs);
    } else if (formal->kind==a->kind && formal->args.size()==a->args.size() &&
               (a->kind==K::Product || a->kind==K::Fun || a->kind==K::Adt || a->kind==K::Cons)) {
        auto alias=a->kind==K::Adt?program.alias(formal):nullptr;
        for (size_t i=0;i<a->args.size();++i) {
            if (alias && alias->indices[i]) continue;
            auto child=a->kind==K::Product && dependent(formal->args[i]) ?
                       tupleField(e,i,a->args[i],env) :
                       e->op==Op::Tuple && i<e->args.size() ? e->args[i] : e;
            // An input to a callback limits what it may receive. Keep
            // that information separate from produced values and reverse
            // direction again for a nested callback input.
            if (callbackInputs && a->kind==K::Fun && i+1<a->args.size() &&
                !dependent(formal->args[i]))
                unify(formal->args[i],a->args[i],child,*callbackInputs,env,&subst);
            else
                unify(formal->args[i],a->args[i],child,subst,env,callbackInputs);
        }
    }
}

Ty Checker::apply(const Node& e,const Signature& sig,const Nodes& args,Env& env,Ty hint,
                  const Subst* heads) {
    if (sig.inputs.size()!=args.size()) fail(e->loc,"wrong number of arguments");
    Subst subst,callbackInputs;
    Types actual(args.size());
    std::map<size_t,Env> proofSites;
    std::vector<size_t> order,literals,callbacks;
    // Only the checker visits arguments in phases. Core retains source order.
    for (size_t i=0;i<args.size();++i) {
        auto& formal=sig.inputs[i];
        if (args[i]->op==Op::Lambda || args[i]->op==Op::Ref)
            callbacks.push_back(i);
        else if (contains(formal,K::Var) && !dependent(formal) && contextualLiteral(args[i]))
            literals.push_back(i);
        else order.push_back(i);
    }
    const auto literalBegin=order.size();
    order.insert(order.end(),literals.begin(),literals.end());
    const auto literalEnd=order.size();
    order.insert(order.end(),callbacks.begin(),callbacks.end());
    // Higher-kinded calls solve the shared payload with the selected
    // Behaviour. Ordinary calls infer values independently of input bounds.
    const bool ordinaryTypes=!heads && sig.constructors.empty();
    Subst literalContext;
    for (size_t step=0;step<order.size();++step) {
        auto i=order[step];
        auto formal=callable(sig.inputs[i]);
        auto& arg=args[i];
        bool literal=step>=literalBegin && step<literalEnd;
        // Do not let the first literal choose the next one's format.
        if (literal && step==literalBegin) literalContext=subst;
        auto known=literal ? literalContext : subst;
        auto context=formal;
        if (formal->kind==K::Fun) {
            known.insert(callbackInputs.begin(),callbackInputs.end());
            known=instanceArguments(known);
            if (arg->op==Op::Lambda && !dependent(formal))
                context=lambdaHint(formal,known);
        } else if ((heads || formal->origins.selected) && arg->op==Op::Call && !dependent(formal)) {
            // A nested call can use the named container as a hint. Its
            // missing payload (e.g. an error or none) cannot supply a free
            // type variable from this call as evidence for later callbacks.
            std::set<std::string> elements;
            freeTypes(formal,elements);
            for (auto& name : elements) known.try_emplace(name,ty(K::Bottom));
        } else if (!literal && contains(formal,K::Var) && !dependent(formal)) {
            // A bare variable supplies no result context to a nested call.
            context=formal->kind==K::Var ? Ty{} : valueHint(formal);
        }
        auto expected=substitute(context,known);
        bool branch=arg->op==Op::Case || arg->op==Op::If || arg->op==Op::Block;
        if (branch && (formal->kind==K::Nat || formal->kind==K::Index) &&
            formal->args[0]->kind==K::Value && !known.contains(formal->args[0]->name))
            expected=natural();
        bool proof=ghost(expected);
        if (proof) {
            // Preserve the site until all actual substitutions are known.
            // The kernel checks a pure caller's own definition, or a separate
            // theorem with just the facts in scope for an ordinary caller.
            if (e->target && e->target->pure() && formal->kind==K::Predicate &&
                arg->op==Op::Call && !arg->target && arg->module=="ebi" &&
                arg->args.empty() && (arg->text=="auto" || arg->text=="refl")) {
                arg->erased=true;
                proofSites.emplace(i,env);
                continue;
            }
            if (!current->pure()) fail(arg->loc,"ordinary code cannot supply an erased argument");
            ++inProof;
            arg->erased=true;
        }
        // A binding created inside a static argument has no runtime value.
        // Do not let such bindings or refinements escape its scope.
        Env local;
        if (proof) local=env;
        auto t=infer(arg,proof?local:env,expected);
        if (proof) --inProof;
        actual[i]=t;
        unify(formal,t,arg,subst,env,ordinaryTypes ? &callbackInputs : nullptr);
    }
    // Retain a domain only if no argument or callback result supplied a
    // value. The final function subtype check verifies every input bound.
    subst.merge(callbackInputs);
    std::set<std::string> vars;
    for (auto& input : sig.inputs) freeTypes(input,vars);
    freeTypes(sig.output,vars);
    if (hint && !vars.empty()) {
        Subst resultVars;
        if (!dependent(sig.output))
            unify(sig.output,hint,e,resultVars,env);
        for (auto& [k,t] : resultVars) subst.try_emplace(k,t);
    }
    for (auto& name : vars) subst.try_emplace(name,ty(K::Bottom));
    for (auto& [name,bound] : sig.constraints) {
        if (!subst.contains(name)) continue;
        if (usageConstraint(bound)) {
            requireUsage(e,subst.at(name),bound);
            continue;
        }
        require(e,subst.at(name),substitute(bound,subst),env);
    }
    for (size_t i=0;i<args.size();++i) {
        auto t=substitute(sig.inputs[i],subst);
        if (auto it=proofSites.find(i);it!=proofSites.end()) {
            auto& scope=it->second;
            auto& arg=args[i];
            arg->type=zonk(substitute(t,scope.indices));
            checkSourceConstraints(arg,scope);
            auto binders=sequenceDomains(*current);
            for (size_t j=0;j<sig.inputs.size();++j) {
                auto& input=sig.inputs[j];
                if (input->kind!=K::Val) continue;
                auto actualValue=substitute(input->args[0],subst);
                if (actualValue->kind!=K::Value) continue;
                auto domain=substitute(input->args[1],subst);
                binders.emplace(actualValue->name,domain);
                // The callee quantifies an Int. Carry the argument's
                // checked lower bound across the Nat-to-Int embedding.
                if (actual[j] && integerLike(domain) && !subtype(domain,natural()) &&
                    subtype(actual[j],natural()))
                    scope.facts.push_back({{"<=",integer(0),actualValue},{evidenceSite(args[j])}});
            }
            program.recordProofUse(*current,arg,scope.facts,std::move(binders));
            continue;
        }
        // The binder is a name for the actual value, not a further singleton check.
        if (t->kind==K::Val) t=t->args[1];
        if (t->kind==K::Nat || t->kind==K::Index) t=natural();
        if (t->kind==K::Vector && !sizeOf(args[i],env))
            t=list(t->args[1]);
        // Only a real checked domain may enter a user-defined function.
        // Erlang builtins check their own operands before returning a value.
        bool ordinary=e->op==Op::Call && (e->target ? e->target->external :
                      (e->module.empty() || e->module=="erlang"));
        require(args[i],actual[i],t,env,ordinary);
    }
    constrainHeapUse(*current,e,subst);
    genericUsage.add(current,e,subst);
    if (heads && !heads->empty()) {
        checkSelectedHeads(e,*heads,actual);
        bindInstance(e,sig,subst,*heads);
    }
    // A constructor forwarded by an abstract definition is still symbolic,
    // even when some element types are already concrete. Its enclosing
    // specialization rechecks this call with the selected implementation.
    else if (e->target && e->target->sig->constructors.empty()) {
        auto need=instanceNeed(e,sig,subst);
        if (need==InstanceNeed::Required) bindInstance(e,sig,subst,{});
        else if (need==InstanceNeed::Optional && !subst.empty())
            automaticInstance(e, sig, subst, env);
    }
    auto source=substitute(sig.output,subst);
    // The kernel receives the uncancelled term. Keep the inferred singleton
    // or vector length available for ordinary type and layout computation.
    auto inferred=subst;
    std::set<std::string> bound;
    for (size_t i=0;i<args.size();++i) {
        auto& input=sig.inputs[i];
        if (input->kind!=K::Vector && input->kind!=K::Nat && input->kind!=K::Val &&
            input->kind!=K::Index) continue;
        auto& key=input->args[0];
        if (key->kind!=K::Value || !bound.insert(key->name).second || !inferred.contains(key->name))
            continue;
        auto reduced=input->kind==K::Vector ? sizeOf(args[i],env,false) : valueOf(args[i],env,false);
        if (reduced) inferred[key->name]=reduced;
    }
    auto computed=inferred==subst ? source : substitute(sig.output,inferred);
    auto result=callResult(e,program.reduce(computed),inferred);
    originalResults.erase(e);
    // A header or an untrusted forwarder may only supply a compatibility
    // hint. Never reconstruct dependent evidence from its source signature.
    if (e->target && !externalResults.contains(e->target) &&
        source!=result && source->kind==result->kind &&
        (source->kind==K::Nat || source->kind==K::Vector || source->kind==K::Fin ||
         source->kind==K::Index || finUnion(source)))
        originalResults.emplace(e,source);
    return result;
}

Ty Checker::sequence(const Nodes& body,Env& env,Ty expected) {
    Ty t;
    for (size_t i=0;i<body.size();++i) {
        bool last=i+1==body.size();
        auto& e=body[i];
        bool proof=!last && e->op==Op::Call && e->target && e->target->mode==Mode::Proof;
        if (proof) e->erased=true;
        if (proof && current->pure()) {
            auto local=env;
            ++inProof;
            t=infer(e,local);
            --inProof;
        } else {
            t=infer(e,env,last?instantiate(expected,env):Ty{});
        }
        if (proof)
            for (auto& arg : e->args)
                arg->preserveEvaluation=!current->pure() && !arg->erased && !discardableArgument(arg);
        if (last && maybe && maybe->tail == e && maybe->head)
            checkMaybeResult(e, t);
        if (last) require(e,t,expected,env,!current->pure());
    }
    return t;
}

Ty Checker::lambda(const Node& e,Env& env,Ty hint) {
    hint=callable(hint);
    auto arity=e->clauses.front().patterns.size();
    Types inputs;
    Ty result;
    if (hint && hint->kind==K::Pi) hint=base(hint);
    if (hint && hint->kind==K::Fun && !hint->args.empty()) {
        if (hint->args.size()!=arity+1) fail(e->loc,"callback arity mismatch");
        inputs.assign(hint->args.begin(),hint->args.end()-1);
        // A named constructor can retain an open payload even after its
        // structural context was widened. In particular, a payload-free
        // fail/1 must not fix the successful result of bind/2 to term().
        const auto& output = hint->args.back();
        if (output && !contains(output, K::Var) && !contains(output->origins.selected, K::Var))
            result = output;
    } else
        for (size_t i=0;i<arity;++i) inputs.push_back(domain(e->clauses,i));
    Env scope=env;
    auto savedLimit=captureLimit;
    if (e->continuation) {
        if (maybe && maybe->expected && monadApplication(maybe->expected, e->loc))
            result = maybe->expected;
    } else
        captureLimit = fresh;
    auto output=clauses(e->clauses,inputs,scope,result,true,false,false,{},e);
    captureLimit=savedLimit;
    const bool declared = hint && hint->kind == K::Fun && !hint->args.empty();
    for (auto& input : inputs) input = declared ? zonk(input) : inferredInput(zonk(input));
    inferPayloadModes(e->clauses, inputs, zonk(output));
    return function(inputs,zonk(output));
}

Ty Checker::construct(const Node& e,Env& env,const Ty& hint) {
    if (hint->kind==K::Sigma && e->op==Op::Tuple && e->args.size()==2) {
        auto binder=hint->args[0];
        auto first=binder->kind==K::Val ? binder->args[1] : base(binder);
        auto a=infer(e->args[0],env,first);
        require(e->args[0],a,first,env,false,IndexCheck::Standalone);
        auto v=valueOf(e->args[0],env);
        if (!v) v=value("witness"+std::to_string(++fresh));
        auto second=substitute(hint->args[1],{{binder->args[0]->name,v}});
        auto b=infer(e->args[1],env,second);
        // EVec keeps its length in the translated Sigma type. A plain Nat
        // in the second field does not carry its original refinement.
        auto check=second->kind==K::Vector ? IndexCheck::InContext : IndexCheck::Standalone;
        require(e->args[1],b,second,env,false,check);
        return hint;
    }
    if (hint->kind!=K::Adt) return {};
    auto a=program.alias(hint);
    bool tuple=e->op==Op::Tuple;
    if (tuple && (e->args.empty() || e->args[0]->op!=Op::Atom)) return {};
    auto tag=tuple?e->args[0]->text:e->text;
    for (auto& c : a->constructors) {
        if (c.tag!=tag || c.tuple!=tuple || (tuple && c.fields.size()+1!=e->args.size())) continue;
        Subst sub,context;
        for (size_t i=0;i<a->params.size();++i)
            if (!a->indices[i]) context[a->params[i]->name]=hint->args[i];
        if (tuple) infer(e->args[0],env);
        for (size_t i=0;i<c.fields.size();++i) {
            auto& arg=e->args[i+1];
            auto actual=infer(arg,env,substitute(c.fields[i],context));
            unify(c.fields[i],actual,arg,sub,env);
        }
        for (auto& [name,t] : context) {
            if (!sub.contains(name)) sub[name]=t->kind==K::Var?ty(K::Bottom):t;
            else if (subtype(sub.at(name),t)) sub[name]=t;
        }
        for (size_t i=0;i<c.fields.size();++i) {
            auto& arg=e->args[i+1];
            require(arg,arg->type,substitute(c.fields[i],sub),env,false,IndexCheck::Standalone);
        }
        Types result;
        for (auto& r : c.result) result.push_back(substitute(r,sub));
        return withArgs(hint,result);
    }
    return {};
}

Ty Checker::binary(const Node& e,Env& env,bool pattern) {
    for (auto& part : e->args) {
        auto& value=part->args[0];
        auto& spec=part->text;
        Ty expected=range({},{});
        if (spec.find("binary")!=std::string::npos || spec.find("bytes")!=std::string::npos)
            expected=ty(K::Binary);
        else if (spec.find("bitstring")!=std::string::npos || spec.find("bits")!=std::string::npos)
            expected=ty(K::Bits);
        else if (spec.find("float")!=std::string::npos)
            expected=ty(K::Float);
        if (part->args.size()>1) {
            auto size=infer(part->args[1],env);
            require(part->args[1],size,natural(),env);
        }
        if (pattern) {
            bool linear=true;
            if (spec.empty() && value->op==Op::Var)
                expected=part->args.size()==1 ? range(0,255) : natural();
            bind(value,expected,env,linear);
        } else {
            auto actual=infer(value,env);
            if (value->op!=Op::String) require(value,actual,expected,env);
        }
        part->type=expected;
    }
    return ty(K::Binary,e->args.empty()?"empty":"");
}

Ty Checker::operation(const Node& e,Env& env,const Ty& hint) {
    auto& op=e->text;
    auto& x=e->args[0];
    bool arithmetic=op=="+" || op=="-" || op=="*" || op=="/";
    auto format=arithmetic && hint && hint->kind==K::Float && machineFloat(hint) ? hint : Ty{};
    auto lhs=infer(x,env,format);
    auto integers=range({},{});
    if (e->op==Op::Unary) {
        if (op=="not") {
            require(x,lhs,boolean(),env);
            return boolean();
        }
        require(x,lhs,op=="bnot" ? integers : number(),env,true);
        if (op=="+") return lhs;
        if (integerLike(lhs)) return integerResult(op,lhs);
        return lhs;
    }
    auto& y=e->args[1];
    bool shortCircuit=op=="andalso" || op=="orelse";
    bool logical=shortCircuit || op=="and" || op=="or" || op=="xor";
    // Resolve an inferred boolean before narrowing the path to the right.
    // Both operands still type-check, including a skipped operand.
    if (logical) require(x,lhs,boolean(),env);
    auto right=env;
    if (shortCircuit) narrow(x,right,op=="andalso");
    auto rhs=infer(y,right,format);
    if (op=="!") {
        if (current->pure() || inGuard) fail(e->loc,"sending a message is not pure");
        require(x,lhs,unionOf({ty(K::Pid),ty(K::Port),ty(K::Atom),
                               ty(K::Product,{}, {ty(K::Atom),ty(K::Atom)})}),env);
        return rhs;
    }
    if (logical) {
        require(y,rhs,boolean(),right);
        return boolean();
    }
    if (op=="=:=" || op=="=/=") return boolean();
    if (op=="==" || op=="/=" || op=="<" || op==">" || op=="=<" || op==">=") {
        checkComparison(e,zonk(lhs),zonk(rhs),right);
        return boolean();
    }
    if (op=="++" || op=="--") {
        auto anyList=list(ty(K::Any));
        require(x,lhs,anyList,env);
        require(y,rhs,anyList,env);
        return list(op=="++"?unionOf({itemType(lhs),itemType(rhs)}):itemType(lhs));
    }
    if (op=="/") {
        // Unify an inferred parameter with the other operand. Neither a
        // numeric supertype nor a common ABI width establishes one format.
        lhs=base(zonk(lhs));
        rhs=base(zonk(rhs));
        auto target=lhs->kind==K::Float ? lhs : rhs->kind==K::Float ? rhs : Ty{};
        auto compatible=[&](const Node& arg,const Ty& type,Env& scope) {
            if (type->kind==K::Bottom) return true;
            if (arg->origin && type->kind==K::Any) missingEvidence(arg,ty(K::Float));
            if (type->kind==K::Meta && target) {
                require(arg,type,target,scope);
                return true;
            }
            return equal(type,target);
        };
        if (!compatible(x,lhs,env) || !compatible(y,rhs,right))
            fail(e->loc,"E_NUMERIC_FORMAT: / requires two operands of the same floating-point type, got "+
                 show(lhs)+" and "+show(rhs)+" (use div for integers or convert with ebi_num:checked/2)");
        if (lhs->kind==K::Bottom || rhs->kind==K::Bottom) return ty(K::Bottom);
        return target;
    }
    auto domain=arithmetic ? number() : integers;
    if (arithmetic && (integerLike(lhs) || integerLike(rhs))) {
        if (lhs->kind==K::Meta) solutions[lhs->name]=integers;
        if (rhs->kind==K::Meta) solutions[rhs->name]=integers;
    }
    require(x,lhs,domain,env,true);
    require(y,rhs,domain,env,true);
    lhs=base(zonk(lhs));
    rhs=base(zonk(rhs));
    if (lhs->kind==K::Bottom || rhs->kind==K::Bottom) return ty(K::Bottom);
    if (machineFloat(lhs) || machineFloat(rhs)) {
        if (lhs->kind!=K::Float || !equal(lhs,rhs))
            fail(e->loc,"E_NUMERIC_FORMAT: expected one explicit floating-point format, got "+
                 show(lhs)+" and "+show(rhs)+" (use ebi_num:checked/2)");
        return lhs;
    }
    if (lhs->kind==K::Float || rhs->kind==K::Float) return ty(K::Float);
    if (!integerLike(lhs) || !integerLike(rhs)) return number();
    auto result=integerResult(op,lhs,rhs);
    // A zero divisor still has a proof obligation. Do not discard its
    // enclosing case before the emitter visits the failing operation.
    bool division=op=="div" || op=="rem";
    if (!current->pure() || (!division && op!="-")) return result;
    bool naturalInputs=subtype(lhs,natural()) && subtype(rhs,natural());
    if (result->kind==K::Bottom && division)
        result=naturalInputs ? natural() : integers;
    // Ordinary subtraction may be negative. Only a verified natural target
    // requests the non-underflow proof inserted by the Rocq emitter.
    if (op=="-" && hint && subtype(hint,natural()) && naturalInputs && !subtype(result,natural()))
        result=natural();
    if (naturalInputs && (division || subtype(result,natural()))) {
        // Record the very operands checked by the definition. A callback
        // application has a Core value ID, not a fresh universal quantifier.
        auto operand=[&](auto&& self,const Node& term) -> Ty {
            if (term->op==Op::BinaryOp &&
                (term->text=="+" || term->text=="-" || term->text=="*")) {
                auto name=term->text=="+"?"add":term->text=="-"?"sub":"mul";
                return ty(K::Calc,name,{self(self,term->args[0]),self(self,term->args[1])},
                          "ebi",term->loc);
            }
            if (auto v=valueOf(term,env)) return v;
            return ty(K::Meta,"value#"+std::to_string(term->valueId),{},{},term->loc);
        };
        if (division) obligation(e,env,"<",integer(0),operand(operand,y));
        else obligation(e,env,"<=",operand(operand,y),operand(operand,x));
    }
    return result;
}

Ty Checker::builtin(const Node& e,Env& env,Ty hint) {
    auto& n=e->text;
    auto arity=e->args.size();
    auto& m=e->module;
    auto& xs=e->args;
    auto call=[&](Types params,Ty output) {
        return apply(e,Signature{e->loc,params,output},xs,env,hint);
    };
    auto any=ty(K::Any), ints=range({},{}), allLists=list(any);
    if (m=="ebi_array" || m=="ebi_slice" || m=="ebi_vector") return arrayBuiltin(e,env,hint);
    if (m=="ebi_num" && n=="checked") {
        if (arity!=2 || xs[0]->op!=Op::Atom || !machineName(xs[0]->text))
            fail(e->loc,"E_NUMERIC_FORMAT: expected ebi_num:checked(Format, Value) with a machine format atom");
        if (inGuard || current->pure())
            fail(e->loc,"E_NUMERIC_CONTEXT: checked conversion requires a runtime expression");
        auto& format=xs[0]->text;
        auto dest=program.resolveType(current->module,ty(K::Name,format,{},"ebi",xs[0]->loc));
        auto ok=ty(K::Product,{}, {atom("ok"),dest});
        auto error=ty(K::Product,{}, {atom("error"),atom("overflow")});
        return call({atom(format),dest->kind==K::Float ? number() : ints},unionOf({ok,error}));
    }
    if (m=="ebi" && (n=="tuple_all" || n=="tuple_sequence"))
        return tupleBuiltin(e,env,hint);
    if (m=="ebi") {
        if (!current->pure()) fail(e->loc,"proof and type primitives require verification");
        static const std::map<std::string,size_t> proofs{
            {"refl",0},{"auto",0},{"induction",1},{"rewrite",2},{"symm",1},{"trans",2},
            {"congr",2},{"exact",1}
        };
        if (proofs.contains(n) && proofs.at(n)==arity) {
            if (!inProof && current->mode!=Mode::Proof)
                fail(e->loc,"proof cannot be used as a runtime value");
            for (auto& arg : xs) infer(arg,env,hint);
            e->erased=true;
            return hint && hint->kind==K::Predicate ? hint : ty(K::Predicate,"proof");
        }
        if (!current->erased() && !inProof)
            fail(e->loc,"type expression cannot be used at runtime");
        if ((n=="nat" || n=="binary" || n=="integer" || n=="bool" || n=="type" || n=="prop") &&
            arity==0)
            return ty(K::Universe,"type");
        if ((n=="list" && arity==1) || ((n=="vec" || n=="pair" || n=="fun_type") && arity==2)) {
            for (auto& arg : xs) infer(arg,env);
            return ty(K::Universe,"type");
        }
        if ((n=="eq" || n=="lt" || n=="le") && arity==2) {
            for (auto& arg : xs) infer(arg,env);
            return ty(K::Prop,"prop");
        }
        fail(e->loc,"unknown or forbidden verification primitive ebi:"+n);
    }
    auto unresolved=[&]() -> Ty {
        if (current->pure())
            fail(e->loc,"unverified external or effectful call in "+current->name()+": "+m+":"+n);
        fail(e->loc,"unknown function "+(m.empty()?"":m+":")+label({n,static_cast<int>(arity)})+
             " (supply a .hrl interface for external functions)");
    };
    if (m=="ebi_heap") return heapBuiltin(e,env,hint);
    if (m=="ebi_mem") {
        if (current->pure() || inGuard)
            fail(e->loc,"E_RESOURCE_EFFECT: memory operations are not pure guard expressions");
        if (auto sig=memorySignature(e)) {
            auto result=apply(e,*sig,xs,env,hint);
            if (e->stack && n=="buffer") {
                auto count=base(xs[0]->type);
                if (count->kind!=K::Integer)
                    fail(xs[0]->loc,"E_STACK_SIZE: expected a fixed buffer capacity");
                return ty(K::Name,"buffer",{count},"ebi",*e->stack);
            }
            return result;
        }
        return unresolved();
    }
    if (m=="io" && n=="format" && !current->pure() && !inGuard) {
        auto fmt=unionOf({allLists,ty(K::Binary),ty(K::Atom)});
        if (arity==1) return call({fmt},atom("ok"));
        if (arity==2) return call({fmt,allLists},atom("ok"));
    }
    if (!m.empty() && m!="erlang") return unresolved();
    if (m=="erlang" && n=="yield" && arity==0) {
        if (current->pure() || inGuard)
            fail(e->loc,"E_SUSPEND_EFFECT: erlang:yield/0 requires an effectful body");
        return call({},atom("true"));
    }
    static const std::set<std::string> tests{
        "is_atom","is_binary","is_bitstring","is_boolean","is_float","is_function",
        "is_integer","is_list","is_map","is_number","is_pid","is_port","is_reference","is_tuple"
    };
    if (tests.contains(n) && arity==1) return call({any},boolean());
    if (n=="is_function" && arity==2) return call({any,natural()},boolean());
    if (n=="length" && arity==1) {
        call({allLists},natural());
        auto len=sizeOf(xs[0],env);
        return len && len->kind==K::Integer ? len : natural();
    }
    if ((n=="byte_size" || n=="bit_size") && arity==1)
        return call({ty(K::Bits)},natural());
    if ((n=="tuple_size" || n=="size") && arity==1) {
        auto tuple=ty(K::Tuple);
        call({n=="size" ? unionOf({tuple,ty(K::Bits)}) : tuple},natural());
        return tupleSizeType(xs[0]->type);
    }
    if (n=="element" && arity==2) {
        call({range(1,{}),ty(K::Tuple)},any);
        auto i=base(xs[0]->type), t=base(xs[1]->type);
        if (i->kind==K::Integer && *lower(i)>=1 && t->kind==K::Union &&
            std::ranges::all_of(t->args,[&](const Ty& row) {
                auto tuple=base(row);
                return tuple->kind==K::Product && *lower(i)<=tuple->args.size();
            })) {
            return patternField(t,lower(i)->get_ui()-1);
        }
        if (i->kind==K::Integer && t->kind==K::Product && *lower(i)>=1 && *lower(i)<=t->args.size()) {
            auto field=lower(i)->get_ui()-1;
            auto pair=xs[1]->type;
            if (pair->kind==K::Sigma) {
                // The binder is local to this pair, not to the declaration.
                // Projections of aliases share a witness. Independent evaluations
                // cannot establish equal indices just by sharing its spelling.
                auto source=valueOf(xs[1],env);
                auto identity=source && source->kind==K::Value
                    ? source->name : "fresh"+std::to_string(++fresh);
                auto& name=pair->args[0]->args[0]->name;
                return substitute(pair->args[field],{{name,value("sigma_"+identity)}});
            }
            return t->args[field];
        }
        if (current->pure())
            fail(xs[0]->loc,"E_TUPLE_INDEX: verified element/2 needs a known index within the tuple arity");
        return any;
    }
    if (n=="map_size" && arity==1) return call({ty(K::Map)},natural());
    if (n=="abs" && arity==1) {
        call({number()},number());
        auto t=xs[0]->type;
        if (integerLike(t)) return integerResult("abs",t);
        return t->kind==K::Float ? t : number();
    }
    if (n=="max" || n=="min") {
        if (arity!=2) return unresolved();
        call({any,any},any);
        if (integerLike(xs[0]->type) && integerLike(xs[1]->type))
            return integerResult(n,xs[0]->type,xs[1]->type);
        return unionOf({xs[0]->type,xs[1]->type});
    }
    if (current->pure()) return unresolved();
    if ((n=="hd" || n=="tl") && arity==1) {
        call({allLists},any);
        return projectAlternatives(xs[0]->type,[&](const Ty& t) {
            if (t->kind==K::Nil) return ty(K::Bottom);
            if (t->kind==K::Cons) return t->args[n=="hd"?0:1];
            return n=="hd" ? itemType(t) : list(itemType(t));
        });
    }
    if (n=="map_get" && arity==2) {
        call({any,ty(K::Map)},any);
        return mapMember(xs[1]->type,xs[1]->type,xs[0],xs[1],env);
    }
    if (n=="is_map_key" && arity==2) return call({any,ty(K::Map)},boolean());
    if (n=="self" && !arity) return ty(K::Pid);
    if (n=="node" && !arity) return ty(K::Atom);
    if (n=="round" || n=="trunc" || n=="floor" || n=="ceil")
        return call({number()},ints);
    if (inGuard) fail(e->loc,"function is not allowed in a guard: "+n);
    if ((n=="throw" || n=="exit" || n=="error") && arity==1)
        return call({any},ty(K::Bottom));
    if (n=="error" && arity==2) return call({any,allLists},ty(K::Bottom));
    if (n=="exit" && arity==2) return call({ty(K::Pid),any},atom("true"));
    if (n=="make_ref" && !arity) return ty(K::Reference);
    if ((n=="spawn" || n=="spawn_link") && arity==1)
        return call({function({},any)},ty(K::Pid));
    if ((n=="spawn" || n=="spawn_link") && arity==3)
        return call({ty(K::Atom),ty(K::Atom),allLists},ty(K::Pid));
    if (n=="spawn_monitor" && arity==1)
        return call({function({},any)},ty(K::Product,{}, {ty(K::Pid),ty(K::Reference)}));
    if (n=="register" && arity==2) return call({ty(K::Atom),ty(K::Pid)},atom("true"));
    if (n=="whereis" && arity==1) return call({ty(K::Atom)},unionOf({ty(K::Pid),ty(K::Port),atom("undefined")}));
    if (n=="list_to_binary" || n=="iolist_to_binary") return call({allLists},ty(K::Binary));
    if (n=="binary_to_list") return call({ty(K::Binary)},list(range(0,255)));
    if (n=="integer_to_list") return call({ints},list(range(0,255)));
    if (n=="integer_to_binary") return call({ints},ty(K::Binary));
    if (n=="binary_to_integer") return call({ty(K::Binary)},ints);
    if (n=="list_to_integer") return call({allLists},ints);
    if (n=="tuple_to_list") return call({ty(K::Tuple)},allLists);
    if (n=="list_to_tuple") return call({allLists},ty(K::Tuple));
    if (n=="display") return call({any},atom("true"));
    return unresolved();
}

// Both ordinary expressions and arguments typed directly from a dependent
// signature must satisfy the constraints on the original source use.
void Checker::checkSourceConstraints(const Node& e,Env& env) {
    if (e->sourceConstraint) require(e,e->type,e->sourceConstraint,env);
    if (e->unpredictable) require(e,e->type,boolean(),env);
}

Ty Checker::infer(const Node& e,Env& env,Ty hint) {
    // A maybe input is synthesized once to select the operation. Reuse
    // that judgment when it becomes the first argument of bind/2.
    if (maybe && maybe->checked.erase(e))
        return e->type;
    if (e->gc && (inGuard || inProof || current->pure() || current->erased()))
        fail(*e->gc,"E_GC_SITE: gc:hint/1 requires a runtime expression");
    if (e->stack && (inGuard || current->pure()))
        fail(*e->stack,"E_STACK_SITE: explicit stack allocation requires a runtime expression");
    if (inGuard && (e->op==Op::Match || e->op==Op::Apply || e->op==Op::Lambda || e->op==Op::Case ||
        e->op==Op::Receive || e->op==Op::Try || e->op==Op::Catch || e->op==Op::Comprehension ||
        e->op==Op::If || e->op==Op::Block || e->target))
        fail(e->loc,"expression is not allowed in a guard");
    if (current->pure() && (e->op==Op::Try || e->op==Op::Catch || e->op==Op::Receive))
        fail(e->loc,"effectful expression in verified function "+current->name());
    auto type=inferNode(e,env,instantiate(e->sourceConstraint ? e->sourceConstraint : hint,env));
    e->type=recordOrigin(e,type,env);
    if (auto result=observedResult(e)) {
        auto source=originalResult(e,e->type);
        if (source->kind==K::Fin || finUnion(source))
            env.facts.push_back({finMembership(result,source),{evidenceSite(e)}});
        else if (source->kind!=K::Vector) {
            auto index=source->kind==K::Integer ? source : source->args[0];
            env.facts.push_back({{"=",result,index},{evidenceSite(e)}});
        }
    }
    // Only the new outer object occupies the stack. Destructuring keeps
    // the original field domains, including any fields with their own mode.
    if (e->stack) e->type=ty(K::Name,"local",{e->type},"ebi",*e->stack);
    checkSourceConstraints(e,env);
    return e->type;
}
Ty Checker::inferNode(const Node& e,Env& env,Ty hint) {
    auto& xs=e->args;
    if (hint && (e->op==Op::Tuple || e->op==Op::Atom))
        if (auto t=construct(e,env,hint)) return t;
    switch (e->op) {
    case Op::Var: {
        auto binding = env.operand(e);
        if (!binding)
            fail(e->loc, "unbound variable " + e->text);
        auto& b = *binding;
        if (b.erased && !inProof && !current->erased())
            fail(e->loc,"E_PROOF_RUNTIME: erased parameter "+e->text+" affects runtime behavior");
        e->binding=b.id;
        e->erased=b.erased;
        return instantiate(b.type,env);
    }
    case Op::Int: return integer(mpz_class(e->text));
    case Op::Float: return floatLiteral(e->text,e->loc,hint);
    case Op::Atom: return atom(e->text);
    case Op::String: return e->text.empty()?ty(K::Nil):list(range(0,0x10ffff));
    case Op::Nil: return ty(K::Nil);
    case Op::Cons: {
        hint=constructorHint(hint,[](const Ty& row) {
            return isList(row) && row->kind!=K::Nil;
        });
        Ty head,tail;
        if (hint && hint->kind==K::Vector) {
            head=hint->args[1];
            tail=withArgs(hint,{calc("sub",{hint->args[0],integer(1)}),head});
        } else if (hint && (hint->kind==K::Cons || hint->kind==K::List || hint->kind==K::Union)) {
            head=patternField(hint,0);
            tail=patternField(hint,1);
        }
        auto a=infer(xs[0],env,memberHint(head));
        auto b=infer(xs[1],env,memberHint(tail));
        if (!subtype(b,list(ty(K::Any))))
            fail(xs[1]->loc,"expected a proper list tail, got "+show(b));
        if (a->kind==K::Bottom || b->kind==K::Bottom) return ty(K::Bottom);
        return ty(K::Cons,{}, {a,b});
    }
    case Op::Tuple: {
        Types fields;
        hint=constructorHint(hint,[&](const Ty& row) {
            return row->kind==K::Product && row->args.size()==xs.size() &&
                (xs.empty() || xs[0]->op!=Op::Atom || subtype(atom(xs[0]->text),row->args[0]));
        });
        for (size_t i=0;i<xs.size();++i) {
            Ty expected;
            if (hint && (hint->kind==K::Product || hint->kind==K::Union))
                expected=patternField(hint,i);
            fields.push_back(infer(xs[i],env,memberHint(expected)));
        }
        if (std::ranges::any_of(fields,[](const Ty& t){ return t->kind==K::Bottom; }))
            return ty(K::Bottom);
        if (e->sourceConstraint && hint && hint->kind==K::Product &&
            hint->name.starts_with('#') && e->text==hint->name) {
            // Field projection retains the declared format even if the
            // constructor established a singleton or a narrower interval.
            for (size_t i=1;i<fields.size();++i)
                fields[i]=preserveNumericFormat(hint->args[i],fields[i]);
            return withArgs(hint,std::move(fields));
        }
        return ty(K::Product,{},fields);
    }
    case Op::Map: {
        hint=constructorHint(hint,[](const Ty& row) { return row->kind==K::Map; });
        for (size_t i=0;i<xs.size();++i) {
            auto& x=xs[i];
            if (x->op!=Op::Field) {
                auto b=infer(x,env);
                require(x,b,ty(K::Map),env);
                // Only the outer object is replaced. Retain the existing
                // restrictions on updates that might hide a local field.
                auto source=base(b);
                if (source->kind!=K::Map && containsLocalValue(source))
                    fail(x->loc,"E_LOCAL_ESCAPE: updating this map would hide a local field");
                continue;
            }
            if (x->text==":=" && e->text!="update")
                fail(x->loc,"use '=>' to create a map field");
            auto k=infer(x->args[0],env);
            Ty expected;
            if (hint && (hint->kind==K::Map || hint->kind==K::Union))
                expected=memberHint(mapValueType(hint,k));
            // Look ahead only at static keys. All keys and values are
            // still inferred exactly once in evaluation order.
            bool literal=!mapKey(k).empty();
            auto overwrites=[&](const Node& next) {
                const auto& key=next->args[0];
                if (key->op==Op::Var) {
                    auto binding=env.operand(key);
                    return binding && (binding->id==x->args[0]->binding ||
                                       (literal && equal(binding->type,k)));
                }
                return literal && (key->op==Op::Atom || key->op==Op::Int) && equal(valueOf(key,env),k);
            };
            if (expected && std::ranges::any_of(xs | std::views::drop(i+1),overwrites))
                expected.reset();
            auto v=infer(x->args[1],env,expected);
            x->type=ty(K::Product,":=", {k,v});
        }
        return mapResult(e,env);
    }
    case Op::Binary: return binary(e,env,false);
    case Op::BinaryOp: case Op::Unary: return operation(e,env,hint);
    case Op::Match: {
        if (xs[1]->gc && (e->text!="=" || xs[0]->op!=Op::Var || xs[0]->text=="_" ||
                          env.bindings.contains(xs[0]->text)))
            fail(*xs[1]->gc,"E_GC_SITE: gc:hint/1 requires a fresh named binding");
        if (e->text==":=") {
            auto& name=xs[0]->text;
            auto binding=env.bindings.find(name);
            if (binding==env.bindings.end())
                fail(xs[0]->loc,"E_VERSION_BINDING: unbound variable "+name);
            if (binding->second.erased || binding->second.id<=captureLimit)
                fail(xs[0]->loc,"E_VERSION_BINDING: expected a local runtime binding, got "+name);
            versions[e]=binding->second.id;
        }
        auto t=infer(xs[1],env,hint);
        if (e->text==":=") {
            // The RHS saw the old version. A normal result gets an entirely
            // new binding, with its own type, value identity and provenance.
            auto old=env.bindings.extract(xs[0]->text);
            if (old.empty() || old.mapped().id!=versions.at(e))
                fail(xs[0]->loc,"E_VERSION_BINDING: original binding changed during evaluation");
            env.priorVersions.emplace(versions.at(e),std::move(old.mapped()));
            bool linear=true;
            bind(xs[0],t,env,linear,false,xs[1]->origin);
            privateBindings.insert(xs[0]->binding);
            rememberAggregate(xs[0],xs[1],env);
            return t;
        }
        // badmatch carries the complete RHS. Test the residual domain,
        // including siblings of a nested literal, before narrowing it.
        auto restriction=coverage::failureCode(t,t);
        if (!restriction.empty()) {
            auto failure = subtract(t, shape(xs[0], env, false));
            if (auto code=coverage::failureCode(t,failure); !code.empty())
                fail(xs[0]->loc, code+": badmatch could expose " + show(failure) +
                     "\n" + xs[1]->loc.str() + ": matched value here");
        }
        bool linear=true;
        bind(xs[0],t,env,linear,false,xs[1]->origin,false,xs[1]);
        if (linear) rememberAggregate(xs[0],xs[1],env);
        if (!linear && !restriction.empty() && !(xs[0]->op == Op::Var && xs[1]->op == Op::Var &&
                                               xs[0]->binding == xs[1]->binding))
            fail(xs[0]->loc, restriction+": refutable equality may expose a restricted value"
                 "\n" + xs[1]->loc.str() + ": matched value here");
        return t;
    }
    case Op::Call:
        if (e->moduleVariable) return moduleCall(e,env,hint);
        if (!e->target) return builtin(e,env,hint);
        if (e->target->erased() && !e->erased && !inProof && !current->erased())
            fail(e->loc,"E_PROOF_RUNTIME: erased function cannot affect a runtime result");
        if (!e->target->sig) fail(e->loc,"unresolved signature for "+e->target->name());
        if (isTupleTemplate(*e->target)) return tupleCall(e,env,hint);
        if (!e->target->sig->constructors.empty()) return genericCall(e,env,hint);
        return apply(e,*e->target->sig,xs,env,hint);
    case Op::Ref: {
        hint=callable(hint);
        if (!e->target || !e->target->sig) fail(e->loc,"unknown function reference "+e->text);
        if (isTupleTemplate(*e->target))
            fail(e->loc,"E_TUPLE_SHAPE: use a monomorphic wrapper for "+e->target->name());
        if (e->target->erased() || e->target->key!=e->target->runtimeKey())
            fail(e->loc,"cannot capture a function with erased arguments or result");
        auto& sig=*e->target->sig;
        if (!sig.constructors.empty()) return genericCall(e,env,hint);
        if (hint && hint->kind==K::Pi && sig.inputs.size()==1 && equal(sig.inputs[0],hint->args[0]) &&
            equal(sig.output,hint->args[1])) return hint;
        auto t=function(sig.inputs,sig.output);
        if (hint && hint->kind==K::Fun && hint->args.size()==t->args.size()) {
            Subst sub;
            for (size_t i=0;i<sig.inputs.size();++i)
                unify(sig.inputs[i],hint->args[i],e,sub,env);
            for (auto& [name,bound] : sig.constraints) {
                if (!sub.contains(name)) continue;
                if (usageConstraint(bound)) requireUsage(e,sub.at(name),bound);
                else require(e,sub.at(name),substitute(bound,sub),env);
            }
            constrainHeapUse(*current,e,sub);
            genericUsage.add(current,e,sub);
            if (instanceNeed(e,sig,sub)==InstanceNeed::Required) bindInstance(e,sig,sub,{});
            t = e->target->instanceOf ? function(e->target->sig->inputs, e->target->sig->output)
                                      : substitute(t, instanceArguments(sub));
        }
        return t;
    }
    case Op::Apply: {
        auto f=callable(infer(xs[0],env));
        if (f->kind==K::Pi)
            return apply(e,Signature{e->loc,{f->args[0]},f->args[1]},Nodes(xs.begin()+1,xs.end()),env,hint);
        if (f->kind!=K::Fun || f->args.size()!=xs.size())
            fail(e->loc,"expected a function of arity "+std::to_string(xs.size()-1)+", got "+show(f));
        const bool typeGeneric=contains(f,K::Var);
        if (typeGeneric || contains(f,K::Value)) {
            // A cell may need a distinct instance for each array length.
            // Other value indices belong to the checked callback application.
            if (auto ref=genericReference(*current,xs.front());
                ref && (typeGeneric || !ref->target->cellConstraints.empty())) {
                e->op=Op::Call;
                e->text=ref->text;
                e->module=ref->module;
                e->target=ref->target;
                xs.erase(xs.begin());
                return inferNode(e,env,hint);
            }
        }
        for (size_t i=1;i<xs.size();++i) {
            auto t=infer(xs[i],env,f->args[i-1]);
            require(xs[i],t,f->args[i-1],env);
        }
        return f->args.back();
    }
    case Op::Lambda: return lambda(e,env,hint);
    case Op::Block: return sequence(xs,env,hint);
    case Op::Case: {
        if (scopedMatch(e))
            return maybeBlock(e, env, hint);
        auto input=infer(xs[0],env);
        if (xs[0]->arenaIntrinsic) {
            auto& handle=e->clauses.front().patterns.front()->args[1];
            if (env.bindings.contains(handle->text))
                fail(handle->loc,"E_ARENA_BINDING: arena requires a fresh handle binding");
        }
        return clauses(e->clauses,{input},env,hint,true,true,false,xs[0]->origin,e);
    }
    case Op::If: return clauses(e->clauses,{},env,hint,true,true,true,{},e);
    case Op::Receive: {
        Types outputs;
        if (!e->clauses.empty()) outputs.push_back(clauses(e->clauses,{ty(K::Any)},env,hint,false));
        if (!xs.empty()) {
            auto t=infer(xs[0],env);
            require(xs[0],t,unionOf({natural(),atom("infinity")}),env);
            auto timeout=env;
            outputs.push_back(infer(xs[1],timeout,hint));
        }
        return unionOf(outputs);
    }
    case Op::Try: {
        auto inner=env;
        auto t=infer(xs[0],inner,e->clauses.empty()?hint:Ty{});
        if (!e->clauses.empty()) t=clauses(e->clauses,{t},inner,hint,true,false,false,xs[0]->origin);
        if (!xs[1]->clauses.empty()) {
            auto exception=ty(K::Product,{}, {unionOf({atom("throw"),atom("exit"),atom("error")}),
                                                ty(K::Any),list(ty(K::Any))});
            auto result=clauses(xs[1]->clauses,{exception},env,hint,false);
            t=unionOf({t,result});
        }
        if (xs.size()==3) {
            auto after=env;
            infer(xs[2],after);
        }
        return t;
    }
    case Op::Catch: {
        auto inner=env;
        infer(xs[0],inner);
        return ty(K::Any);
    }
    case Op::Comprehension: {
        auto inner=env;
        for (size_t i=1;i<xs.size();++i) {
            auto& q=xs[i];
            if (q->op==Op::Generate) {
                auto source=infer(q->args[1],inner);
                require(q->args[1],source,list(ty(K::Any)),inner);
                bool linear=true;
                walk(q->args[0],[&](const Node& p){ if (p->op==Op::Var) inner.bindings.erase(p->text); });
                auto item=itemType(source);
                bind(q->args[0],item->kind==K::Bottom?ty(K::Any):item,inner,linear);
                q->type=source;
            } else {
                auto test=infer(q,inner);
                require(q,test,boolean(),inner);
                narrow(q,inner,true);
            }
        }
        return list(infer(xs[0],inner));
    }
    default: fail(e->loc,"invalid expression");
    }
}

namespace {
// A byte root is local to one activation. Check binding identities after
// resolution so shadowing and a user-defined byte_size cannot evade the rule.
void checkGcBindings(const Function& f) {
    std::map<unsigned,Loc> roots;
    std::set<const Expr*> allowed;
    for (auto& row : f.clauses) {
        for (size_t i=0;i+1<row.body.size();++i) {
            auto& stmt=row.body[i];
            if (stmt->op!=Op::Match || !stmt->args[1]->gc) continue;
            auto& name=stmt->args[0];
            if (!name->binding || name->erased) continue;
            roots.emplace(name->binding,*stmt->args[1]->gc);
            allowed.insert(name.get());
            allowed.insert(stmt->args[1].get());
        }
    }
    auto visit=[&](auto&& self,const Node& x,bool runtime,bool direct) -> void {
        if (x->gc && !allowed.contains(x.get()))
            fail(*x->gc,"E_GC_SITE: bind gc:hint/1 in a separate function clause statement");
        if (x->op==Op::Var && !direct && !allowed.contains(x.get()))
            if (auto it=roots.find(x->binding);it!=roots.end())
                fail(x->loc,"E_GC_ESCAPE: byte heap value is limited to byte_size/1 and the "
                            "source of ebi_mem:write/3\n"+it->second.str()+": root created here");
        runtime=runtime && !x->erased && x->op!=Op::Lambda;
        bool builtin=runtime && x->op==Op::Call && !x->target && !x->moduleVariable;
        bool size=builtin && (x->module.empty() || x->module=="erlang") &&
                  x->text=="byte_size" && x->args.size()==1;
        bool write=builtin && x->module=="ebi_mem" && x->text=="write" && x->args.size()==3;
        for (size_t i=0;i<x->args.size();++i) {
            bool pattern=i==0 && (x->op==Op::Match || x->op==Op::Generate);
            self(self,x->args[i],runtime && !pattern,size || (write && i==2));
        }
        for (auto& row : x->clauses) {
            for (auto& p : row.patterns) self(self,p,false,false);
            for (auto& guards : row.guards)
                for (auto& g : guards) self(self,g,false,false);
            for (auto& stmt : row.body) self(self,stmt,runtime,false);
        }
    };
    for (auto& row : f.clauses)
        for (auto& stmt : row.body) visit(visit,stmt,true,false);
}
} // namespace

void Checker::check(Function& f) {
    current=&f;
    for (auto& step : prepareTupleExpansion(program,f))
        bindInstance(step.call,step.signature,step.arguments,{});
    solutions.clear();
    normalizations.clear();
    originalResults.clear();
    joinedTerms.clear();
    Env env;
    Types inputs;
    Ty result;
    if (f.sig) {
        inputs=f.sig->inputs;
        result=f.sig->output;
    } else {
        for (int i=0;i<f.key.second;++i) inputs.push_back(domain(f.clauses,i));
    }
    auto output=clauses(f.clauses,inputs,env,result,true);
    checkGcBindings(f);
    if (!f.sig) {
        Subst vars;
        for (auto& t : inputs) t=inferredInput(generalize(zonk(t),vars));
        output=generalize(zonk(output),vars);
        f.sig=Signature{f.loc,inputs,output};
        f.inferred=true;
        walk(f.clauses,[&](const Node& x){
            if (x->type) x->type=generalize(zonk(x->type),vars);
        });
    }
    if (!f.instanceOf) {
        auto declared = f.sig->inputs;
        inferPayloadModes(f.clauses, f.sig->inputs, f.sig->output, &declared);
    }
    recordResult(f,output);
}
void Checker::run() {
    seedExternalResults();
    validateSpecializations(program);
    auto originals=program.order;
    for (auto f : originals) {
        check(*f);
        explicitInstances(*f);
        // Branch snapshots belong to this definition and its instances.
        // Cross-function projections use the checked forwarding summaries.
        aggregateArms.clear();
        aggregateJoins.clear();
        checkedAggregates.clear();
    }
    checkHeapInstances(program);
    genericUsage.resolve(program);
    sortInstances(program);
    nameVersions();
}
} // namespace ebi
