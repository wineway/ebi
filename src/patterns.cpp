#include "ebi/checker.hpp"
#include "ebi/contracts.hpp"
#include "ebi/specialize.hpp"
#include "parameter_names.hpp"
#include "pattern_coverage.hpp"
#include "projections.hpp"

#include <algorithm>
#include <iostream>

namespace ebi {
bool openPatternType(const Ty& type) {
    return contains(type,K::Var) || contains(type,K::Meta) || contains(type,K::Hkt);
}

Ty patternField(const Ty& input,size_t i) {
    if (input->kind==K::Name) {
        auto item=base(input);
        if (item!=input) return patternField(item,i);
    }
    if (input->kind == K::Union) {
        Types fields;
        for (auto& row : input->args)
            fields.push_back(patternField(row,i));
        return unionOf(fields);
    }
    if (input->kind == K::Difference)
        return patternField(input->args[0],i);
    if (input->kind==K::List)
        return i==0 ? input->args[0] : input;
    if ((input->kind==K::Product || input->kind==K::Cons) && i<input->args.size())
        return input->args[i];
    return ty(K::Any);
}

namespace {
// Intersection for coverage can strip modes. Preserve the declared arms
// when narrowing a resource-bearing subject to its matched constructors.
// This does not make the subject a guard premise for exhaustiveness.
Ty resourceAlternatives(const Ty& input, const Ty& matched) {
    if (!resourceType(input))
        return input;
    if (modeType(input))
        return withArgs(input, {resourceAlternatives(input->args.front(), matched)});
    if (input->kind == K::Union) {
        Types kept;
        for (auto& arm : input->args)
            if (meet(arm, matched)->kind != K::Bottom)
                kept.push_back(resourceAlternatives(arm, matched));
        if (kept.empty())
            return input;
        if (kept.size() == 1 && !input->layout) {
            auto arm = restrictUsage(kept.front(), input->usageLimit);
            return input->origins ? withOrigins(arm, input->origins) : arm;
        }
        return withArgs(input, std::move(kept));
    }
    if (input->kind == K::Product) {
        auto fields = input->args;
        // A computed tag may still be represented as a union inside the
        // first field. Keep the original resource modes on the payload.
        if (!fields.empty() && !headTags(fields.front()).empty()) {
            auto head = meet(fields.front(), patternField(matched, 0));
            if (!headTags(head).empty())
                fields.front() = preserveUsage(fields.front(), head);
        }
        for (size_t i = 0; i < fields.size(); ++i)
            if (resourceType(fields[i]))
                fields[i] = resourceAlternatives(fields[i], patternField(matched, i));
        return withArgs(input, std::move(fields));
    }
    return input;
}

Ty patternTypes(const Ty& subject,const Ty& matched);

// Pattern intersection can rebuild a product from its narrowed fields.
// Keep the subject's format and preserve records when all matching arms agree.
Ty patternShape(const Ty& subject,const Ty& matched) {
    if (subject==matched) return matched;
    if (simpleInt(subject) || simpleInt(matched) || subject->kind==K::Float ||
        matched->kind==K::Float) return preserveNumericFormat(subject,matched);
    if (!hasNativeRecord(subject) && !contains(subject,K::Range) && !contains(subject,K::Float) &&
        !containsRestrictedValue(subject))
        return matched;
    if (matched->kind==K::Union) {
        Types arms;
        for (auto& arm : matched->args) arms.push_back(patternTypes(subject,arm));
        return withArgs(matched,std::move(arms));
    }
    if (matched->kind==K::Map) {
        auto fields=matched->args;
        for (auto& field : fields) {
            auto key=field->args[0];
            if (field->name!=":=" || (key->kind!=K::Literal && key->kind!=K::Integer)) continue;
            if (auto input=requiredMapField(subject,key))
                field=withArgs(field,{key,patternTypes(input,field->args[1])});
        }
        return withArgs(matched,std::move(fields));
    }
    auto source=base(subject);
    if (source->kind==K::Union) {
        Ty common;
        for (auto& arm : source->args) {
            if (meet(arm,matched)->kind==K::Bottom) continue;
            auto candidate=patternTypes(arm,matched);
            if (common && !equal(common,candidate)) return matched;
            common=candidate;
        }
        return common ? common : matched;
    }
    if (source->kind==K::List && matched->kind==K::Cons)
        return withArgs(matched,{patternTypes(source->args[0],matched->args[0]),
                                 patternTypes(source,matched->args[1])});
    if ((source->kind!=K::Product && source->kind!=K::Cons && source->kind!=K::List) ||
        source->kind!=matched->kind || source->args.size()!=matched->args.size()) return matched;
    auto fields=matched->args;
    for (size_t i=0;i<fields.size();++i)
        fields[i]=patternTypes(source->args[i],fields[i]);
    bool record=source->layout && source->layout->key.second==-1 && source->layout->mode=="native";
    return withArgs(record ? source : matched,std::move(fields));
}

Ty patternTypes(const Ty& subject,const Ty& matched) {
    return preserveUsage(subject,patternShape(subject,matched));
}

Ty literal(const Node& p) {
    switch (p->op) {
    case Op::Atom: return atom(p->text);
    case Op::Int: return integer(mpz_class(p->text));
    case Op::Float: return ty(K::Float);
    case Op::Nil: return ty(K::Nil);
    case Op::String: return p->text.empty() ? ty(K::Nil) : list(range(0,0x10ffff));
    default: return {};
    }
}
Ty testDomain(const std::string& name) {
    if (name=="is_atom") return ty(K::Atom);
    if (name=="is_boolean") return boolean();
    if (name=="is_float") return ty(K::Float);
    if (name=="is_binary") return ty(K::Binary);
    if (name=="is_bitstring") return ty(K::Bits);
    if (name=="is_integer") return range({},{});
    if (name=="is_list") return list(ty(K::Any));
    if (name=="is_tuple") return ty(K::Tuple);
    if (name=="is_map") return ty(K::Map);
    if (name=="is_number") return unionOf({range({},{}),ty(K::Float)});
    if (name=="is_pid") return ty(K::Pid);
    if (name=="is_port") return ty(K::Port);
    if (name=="is_reference") return ty(K::Reference);
    if (name=="is_function") return ty(K::Fun);
    return {};
}
std::string reversed(const std::string& op) {
    if (op=="<") return ">";
    if (op==">") return "<";
    if (op=="=<") return ">=";
    if (op==">=") return "=<";
    return op;
}
std::string negated(const std::string& op) {
    if (op=="<") return ">=";
    if (op==">") return "=<";
    if (op=="=<") return ">";
    if (op==">=") return "<";
    if (op=="=:=") return "=/=";
    if (op=="=/=") return "=:=";
    if (op=="==") return "/=";
    if (op=="/=") return "==";
    return {};
}
} // namespace

Ty Checker::adtSpace(const Ty& t,const Node& pat) {
    if (t->kind!=K::Adt) return t;
    auto a = program.alias(t);
    Types branches;
    for (auto& c : a->constructors) {
        Subst subst;
        bool possible = true;
        for (size_t i=0;i<t->args.size();++i) {
            if (!a->indices[i]) {
                subst[a->params[i]->name]=t->args[i];
                continue;
            }
            auto n = t->args[i], result=c.result[i];
            if (result->kind==K::Calc && result->name=="succ")
                result=calc("add",{result->args[0],integer(1)});
            if (result->kind==K::Value) subst[result->name]=n;
            else if (result->kind==K::Integer && n->kind==K::Integer && !equal(n,result))
                possible=false;
            else if (result->kind==K::Calc && result->name=="add" &&
                     result->args[0]->kind==K::Value && result->args[1]->kind==K::Integer) {
                if (n->kind==K::Integer && *lower(n)<*lower(result->args[1])) possible=false;
                subst[result->args[0]->name]=calc("sub",{n,result->args[1]});
            }
        }
        if (!possible) continue;
        if (!c.tuple) {
            branches.push_back(atom(c.tag));
            continue;
        }
        Types fields{atom(c.tag)};
        for (auto& x : c.fields) {
            auto child = substitute(x,subst);
            if (pat && pat->op==Op::Tuple && fields.size()<pat->args.size() &&
                pat->args[fields.size()]->op!=Op::Var)
                child=adtSpace(child,pat->args[fields.size()]);
            fields.push_back(child);
        }
        branches.push_back(ty(K::Product,{},fields));
    }
    return unionOf(branches);
}

Ty Checker::shape(const Node& pat,const Env& env,bool refined) {
    if (auto t = literal(pat)) return t;
    auto& xs=pat->args;
    switch (pat->op) {
    case Op::Var:
        if (refined && pat->text != "_")
            if (auto binding = env.operand(pat))
                return binding->type;
        return ty(K::Any);
    case Op::Tuple: case Op::Cons: {
        Types fields;
        for (auto& x : xs) fields.push_back(shape(x,env,refined));
        return ty(pat->op==Op::Tuple ? K::Product : K::Cons,{},fields);
    }
    case Op::Map: {
        Types fields;
        for (auto& x : xs) {
            if (x->op!=Op::Field || x->text!=":=")
                fail(x->loc,"map patterns require ':=' fields");
            fields.push_back(ty(K::Product,":=", {shape(x->args[0],env,true),
                                                 shape(x->args[1],env,refined)}));
        }
        return ty(K::Map,{},fields);
    }
    case Op::Binary: return ty(K::Binary,xs.empty()?"empty":"");
    case Op::Match: return meet(shape(xs[0],env,refined),shape(xs[1],env,refined));
    default: fail(pat->loc,"invalid pattern");
    }
}

Ty Checker::domain(const Clauses& cs,size_t i) {
    Types cases;
    for (auto& c : cs) {
        auto p = c.patterns[i];
        if (p->op==Op::Var)
            return cs.size()==1 ? meta() : ty(K::Any);
        auto t=shape(p,{},false);
        if (t->kind==K::Cons)
            t=list(ty(K::Any));
        cases.push_back(t);
    }
    return unionOf(cases);
}

void checkPatternUse(const Node& pat) {
    if (pat->unpredictable)
        fail(pat->loc,"ebi:unpredictable/1 requires an expression, not a pattern");
}

void Checker::bind(const Node& pat,Ty t,Env& env,bool& linear,bool erased,Origin origin,
                   bool scoped,const Node& source) {
    checkPatternUse(pat);
    auto& xs=pat->args;
    pat->origin=origin;
    Ty original;
    t=refined(instantiate(t,env,&original),origin,env);
    if (current->pure() && original->kind==K::Predicate && original->args.size()==2)
        env.facts.push_back({{"proposition",original,{}},{evidenceSite(pat)}});
    if (!origin && original->kind==K::Val) {
        auto& inner=original->args[1];
        if (inner->kind==K::Nat || inner->kind==K::Index)
            env.facts.push_back({{"=",original->args[0],inner->args[0]},{evidenceSite(pat)}});
    }
    erased |= ghost(t);
    pat->erased=erased;
    Ty index;
    if (t->kind==K::Val || t->kind==K::Nat || t->kind==K::Index) {
        index=t->args[0];
        if (auto l=literal(pat); l && (index->kind==K::Value || index->kind==K::Var)) {
            if (l->kind==K::Integer)
                env.facts.push_back({{"=",index,l},{evidenceSite(pat)}});
            env.indices[index->name]=l;
        }
        t=t->kind==K::Val ? t->args[1] : base(t);
    }
    if (t->kind==K::Meta && pat->op!=Op::Var) {
        auto guessed=shape(pat,env,false);
        if (guessed->kind==K::Cons) guessed=list(ty(K::Any));
        solutions[t->name]=guessed;
        t=guessed;
    }
    pat->type=t;
    if (pat->op==Op::Var) {
        if (pat->text=="_") return;
        auto it=env.bindings.find(pat->text);
        if (it!=env.bindings.end()) {
            linear=false;
            auto& prev=it->second;
            // Two generic instantiations can denote the same runtime value.
            // A conditional equality test keeps the original type and both
            // paths, without turning that test into a static refinement.
            if (scoped && !erased && !prev.erased && !origin && !prev.origin &&
                !resourceType(t) && !resourceType(prev.type) &&
                (openPatternType(t) || openPatternType(prev.type))) {
                pat->binding=prev.id;
                pat->type=prev.type;
                return;
            }
            prev.type=patternTypes(prev.type,meet(prev.type,t));
            if (prev.type->kind==K::Bottom)
                fail(pat->loc,"incompatible repeated pattern variable "+pat->text);
            pat->binding=prev.id;
            pat->type=prev.type;
            refineAliases(env,prev.origin,prev.type);
            refineAliases(env,origin,prev.type);
            if (erased!=prev.erased) fail(pat->loc,"pattern compares erased and runtime values");
            return;
        }
        pat->binding=++fresh;
        refineAliases(env,origin,t);
        // The binder names an actual value. Its declared expression may
        // normalize differently while a proof still needs the exact syntax.
        auto normalized=index;
        if (!origin && index && (original->kind==K::Nat || original->kind==K::Index))
            index=original->args[0];
        auto carrier=original->kind==K::Val ? original->args[1] : original;
        auto length=!origin && carrier->kind==K::Vector ? carrier->args[0] : lengthOf(t);
        Binding b{t,pat->binding,index,length,erased,origin};
        if (index!=normalized) b.inferredValue=normalized;
        if (t->kind==K::Vector && length!=t->args[0]) b.inferredLength=t->args[0];
        if (!b.value) {
            if (t->kind==K::Integer || t->kind==K::Literal) b.value=t;
            else b.value=origin ? symbol(origin,"external") : value("v"+std::to_string(b.id));
        }
        if (t->kind==K::Fin || finUnion(t)) {
            auto raw=original->kind==K::Val?original->args[1]:original;
            auto domain=!origin && (raw->kind==K::Fin || finUnion(raw))?raw:t;
            env.facts.push_back({finMembership(b.value,domain),{evidenceSite(pat)}});
        }
        if (!b.length && subtype(t,list(ty(K::Any))))
            b.length=origin ? symbol(origin,"extent") : value("len"+std::to_string(b.id));
        if (simpleInt(t) && b.value->kind!=K::Integer) {
            if (lower(t) && *lower(t)>0)
                env.facts.push_back({{">=",b.value,integer(*lower(t))},{evidenceSite(pat)}});
            if (upper(t) && *upper(t)>=0)
                env.facts.push_back({{"<=",b.value,integer(*upper(t))},{evidenceSite(pat)}});
        }
        env.bindings.emplace(pat->text,std::move(b));
        return;
    }
    if (erased) fail(pat->loc,"cannot inspect an erased parameter");
    if (pat->op==Op::Match) {
        for (auto& p : xs) bind(p,t,env,linear,false,origin,scoped,source);
        return;
    }
    if (t->kind==K::Vector) {
        auto n=t->args[0];
        if (pat->op==Op::Nil) {
            env.facts.push_back({{"=",n,integer(0)},{evidenceSite(pat)}});
            if (n->kind==K::Value) env.indices[n->name]=integer(0);
            return;
        }
        if (pat->op==Op::Cons) {
            env.facts.push_back({{">",n,integer(0)},{evidenceSite(pat)}});
            bind(xs[0],t->args[1],env,linear,false,project(origin,"head"),scoped);
            bind(xs[1],withArgs(t,{calc("sub",{n,integer(1)}),t->args[1]}),env,linear,
                 false,project(origin,"tail"),scoped);
            return;
        }
    }
    if (t->kind==K::Sigma && pat->op==Op::Tuple && xs.size()==2) {
        bind(xs[0],t->args[0],env,linear,false,{},scoped);
        Ty v=valueOf(xs[0],env);
        if (!v) v=value("sigma"+std::to_string(++fresh));
        bind(xs[1],substitute(t->args[1],{{t->args[0]->args[0]->name,v}}),env,linear,
             false,{},scoped);
        return;
    }
    auto compatible=meet(adtSpace(t,pat),shape(pat,env,false));
    if (compatible->kind==K::Bottom)
        fail(pat->loc,"pattern "+show(shape(pat,env,false))+" cannot match "+show(t));
    refineAliases(env,origin,compatible);
    if (pat->op==Op::Tuple || pat->op==Op::Cons) {
        for (size_t i=0;i<xs.size();++i) {
            auto key=pat->op==Op::Tuple ? std::to_string(i) : i==0 ? "head" : "tail";
            bind(xs[i],patternField(compatible,i),env,linear,false,project(origin,key),scoped);
        }
    } else if (pat->op==Op::Map) {
        for (auto& x : xs) {
            auto k=infer(x->args[0],env);
            auto val=mapMember(t,compatible,x->args[0],source,env);
            bind(x->args[1],val,env,linear,false,project(origin,mapKey(k)),scoped);
            x->type=val;
        }
    } else if (pat->op==Op::Binary) {
        binary(pat,env,true);
        if (!xs.empty()) linear=false;
    } else if (pat->op==Op::Float || (pat->op==Op::String && !pat->text.empty()))
        linear=false; // type alone does not specify this literal
    if (t->kind!=K::Adt) pat->type=compatible;
}

namespace {
// At a join, an incoming evaluation may be renamed to the single selected
// value. Keep a fact only if every returning arm proves the same relation
// about its own operand, and retain all of those proof sites.
void mergeFacts(Env& out,const std::vector<Env>& branches,const Ty& selected={},
                const Types& incoming={}) {
    auto first=std::ranges::find_if(branches,[](auto& b){return b.reachable;});
    if (first==branches.end()) return;
    auto start=static_cast<size_t>(first-branches.begin());
    for (auto& fact : first->facts) {
        if (selected && (!incoming[start] || !equal(fact.lhs,incoming[start]))) continue;
        auto same=[&](const Relation& r,const Ty& subject) {
            return fact.op==r.op && equal(subject,r.lhs) && equal(fact.rhs,r.rhs);
        };
        auto common=fact;
        if (selected) common.lhs=selected;
        if (std::ranges::any_of(out.facts,[&](const Fact& f){return same(f,common.lhs);}))
            continue;
        bool established=true;
        for (size_t i=start+1;i<branches.size();++i) {
            auto& branch=branches[i];
            if (!branch.reachable) continue;
            auto it=std::ranges::find_if(branch.facts,[&](const Fact& f) {
                return same(f,selected?incoming[i]:fact.lhs);
            });
            if (it==branch.facts.end()) {
                established=false;
                break;
            }
            for (auto& site : it->sources)
                if (std::ranges::find(common.sources,site)==common.sources.end())
                    common.sources.push_back(site);
        }
        if (established) out.facts.push_back(std::move(common));
    }
}
} // namespace

Env Checker::merge(const std::vector<Env>& branches,const Env& fallback) {
    Env out=fallback;
    auto first=std::ranges::find_if(branches,[](auto& b){return b.reachable;});
    if (first==branches.end()) {
        out.reachable=false;
        return out;
    }
    mergeFacts(out,branches);
    for (auto& [key,_] : first->refinements) {
        Types domains;
        bool common=true;
        for (auto& branch : branches) {
            if (!branch.reachable) continue;
            auto it=branch.refinements.find(key);
            if (it==branch.refinements.end()) {
                common=false;
                break;
            }
            domains.push_back(it->second);
        }
        if (common) out.refinements[key]=unionOf(domains);
    }
    for (auto& [name,b] : first->bindings) {
        Types ts;
        auto common=b;
        bool complete=true;
        bool sameSource=true;
        for (auto& branch : branches) {
            if (!branch.reachable) continue;
            auto it=branch.bindings.find(name);
            if (it==branch.bindings.end()) {
                complete=false;
                break;
            }
            auto& x=it->second;
            if (bool(x.origin)!=bool(b.origin) ||
                (x.origin && b.origin && x.origin->key()!=b.origin->key())) sameSource=false;
            if (x.origin && !common.origin) common.origin=x.origin;
            ts.push_back(x.type);
            if (b.aggregate!=x.aggregate) common.aggregate.reset();
            if (b.id!=x.id) common.id=0;
            if (!equal(b.value,x.value)) common.value={};
            if (!equal(b.length,x.length)) common.length={};
            if (!equal(b.inferredValue,x.inferredValue)) common.inferredValue={};
            if (!equal(b.inferredLength,x.inferredLength)) common.inferredLength={};
        }
        if (!complete) continue;
        common.type=unionOf(ts);
        if (!common.id) common.id=++fresh;
        if (!sameSource && common.origin) {
            // A join of different evaluations must not alias either input.
            auto path=std::vector<std::string>{"binding",std::to_string(common.id)};
            common.origin=std::make_shared<const ValueOrigin>(0,common.origin->source,common.type,path);
        }
        // Different incoming values do not establish a constant. They still
        // define one value at this binding, shared by every subsequent use.
        if (!common.value) {
            common.value=common.origin ? symbol(common.origin,"external") : value("v"+std::to_string(common.id));
            if (!common.origin && subtype(common.type,natural())) {
                Types incoming;
                for (auto& row : branches)
                    incoming.push_back(row.reachable?row.bindings.at(name).value:Ty{});
                mergeFacts(out,branches,common.value,incoming);
            }
        }
        if (!common.length && subtype(common.type,list(ty(K::Any))))
            common.length=common.origin ? symbol(common.origin,"extent") : value("len"+std::to_string(common.id));
        out.bindings[name]=common;
    }
    return out;
}

bool Checker::narrow(const Node& e,Env& env,bool truth) {
    auto refine=[&](const Node& x,Ty t,bool positive) {
        if (x->op!=Op::Var) {
            if (x->origin) {
                auto orig=refined(x->type,x->origin,env);
                auto domain=positive ? meet(orig,t) : subtract(orig,t);
                if (domain->kind==K::Bottom) env.reachable=false;
                refineAliases(env,x->origin,domain);
            }
            // The clause shape may not express the projection constraint.
            return false;
        }
        if (!env.bindings.contains(x->text)) return false;
        auto& b=env.bindings.at(x->text);
        Ty orig=zonk(b.type);
        if (orig->kind==K::Meta) {
            solutions[orig->name]=ty(K::Any);
            orig=ty(K::Any);
        }
        b.type=preserveUsage(orig,preserveNumericFormat(orig,positive ? meet(orig,t) : subtract(orig,t)));
        if (b.type->kind==K::Bottom) env.reachable=false;
        if (b.type->kind==K::Integer && b.value && b.value->kind!=K::Integer &&
            subtype(b.type,natural())) {
            // A guard adds an equality. It cannot change which term the
            // caller explicitly asked to prove by definitional equality.
            b.inferredValue=b.type;
            if (!std::ranges::any_of(env.facts,[&](const Fact& fact) {
                    return fact.op=="=" && equal(fact.lhs,b.value) && equal(fact.rhs,b.type);
                }))
                env.facts.push_back({{"=",b.value,b.type},{evidenceSite(x,e)}});
        } else if (b.type->kind==K::Integer || b.type->kind==K::Literal) {
            b.value=b.type;
            b.inferredValue={};
        }
        refineAliases(env,b.origin,b.type);
        if (!b.length && subtype(b.type,list(ty(K::Any))))
            b.length=value("len"+std::to_string(b.id));
        return true;
    };
    if (e->op==Op::Atom) {
        if ((e->text=="true")!=truth) env.reachable=false;
        return true;
    }
    if (e->op==Op::Var) return refine(e,atom(truth?"true":"false"),true);
    auto& args=e->args;
    if (e->op==Op::Call && !e->target && args.size()==1) {
        if (auto domain=testDomain(e->text))
            return refine(args[0],domain,truth);
    }
    if (e->op==Op::Unary && e->text=="not")
        return narrow(args[0],env,!truth);
    if (e->op!=Op::BinaryOp) return false;
    std::string op=e->text;
    auto a=args[0], b=args[1];
    bool both=op=="andalso" || op=="and";
    if (both || op=="orelse" || op=="or") {
        if (both==truth) {
            bool exact=narrow(a,env,truth);
            return narrow(b,env,truth) && exact;
        }
        Env left=env,right=env;
        narrow(a,left,truth);
        narrow(a,right,!truth);
        narrow(b,right,truth);
        env=merge({left,right},env);
        // Merging correlated alternatives may overapproximate the covered set.
        return a->op==Op::Call && b->op==Op::Call && a->args.size()==1 && b->args.size()==1 &&
               a->args[0]->op==Op::Var && b->args[0]->op==Op::Var &&
               a->args[0]->text==b->args[0]->text && testDomain(a->text) && testDomain(b->text);
    }
    if (negated(op).empty()) return false;
    if (!truth) op=negated(op);
    if (a->op!=Op::Var && !a->origin && (b->op==Op::Var || b->origin)) {
        std::swap(a,b);
        op=reversed(op);
    }
    auto l=valueOf(a,env), r=valueOf(b,env);
    // A lower guard against a natural also establishes non-negativity
    // when its operand was previously a signed integer.
    bool lowerGuard=op==">" || op==">=" || op=="==" || op=="=:=";
    if (l && r && a->type && b->type && subtype(b->type,natural()) &&
        (subtype(a->type,natural()) || (lowerGuard && subtype(a->type,range({},{}))) ||
         (a->origin && op=="=:=" && b->type->kind==K::Integer))) {
        if (op=="=:=" || op=="==") env.facts.push_back({{"=",l,r},{evidenceSite(a,e)}});
        if (op==">" || op=="<" || op==">=" || op=="=<")
            env.facts.push_back({{op=="=<"?"<=":op,l,r},{evidenceSite(a,e)}});
    }
    if (a->op!=Op::Var && !a->origin) return false;
    auto domain=a->op==Op::Var ? env.bindings.at(a->text).type : refined(a->type,a->origin,env);
    auto t=literal(b);
    if (!t || b->op==Op::Float || b->op==Op::String) return false;
    if (op=="=:=" || op=="=/=" || op=="==" || op=="/=") {
        if ((op=="==" || op=="/=") && simpleInt(t) &&
            meet(domain,ty(K::Float))->kind!=K::Bottom) return false;
        return refine(a,t,op=="=:=" || op=="==");
    }
    if (!simpleInt(t) || !subtype(domain,range({},{}))) return false;
    auto n=*lower(t);
    if (op==">") return refine(a,range(n+1,{}),true);
    if (op==">=") return refine(a,range(n,{}),true);
    if (op=="<") return refine(a,range({},n-1),true);
    if (op=="=<") return refine(a,range({},n),true);
    return false;
}

Ty Checker::clauses(const Clauses& cs,const Types& inputs,Env& outer,Ty expected,
                    bool exhaustive,bool publish,bool conditional,Origin origin,const Node& control) {
    Types space=inputs;
    // A fixed length can make one original clause impossible. Recheck the
    // same pattern matrix as the template and retain the fixed inputs for
    // the branch bindings, coverage premises and recursive arguments.
    bool lengthInstance =
        &cs == &current->clauses && current->instanceOf && lengthTemplate(program, *current);
    if (lengthInstance)
        space = current->instanceOf->sig->inputs;
    // A guard can mention the case subject itself. Only the same binding
    // proves a fact about that input. A different captured value is independent.
    // Narrowing a value domain must never erase a storage mode, replace a
    // closure's captured local, or discharge an index obligation.
    Node subject, resourceSubject;
    if (control && control->op==Op::Case && !scopedMatch(control) &&
        control->args.front()->op==Op::Var) {
        const auto& input=inputs.front();
        const auto& variable=control->args.front();
        if (outer.bindings.at(variable->text).id==variable->binding) {
            if (coverage::trackable(input))
                subject=variable;
            else if (resourceType(input))
                resourceSubject=variable;
        }
    }
    const bool anonymous=control && control->op==Op::Lambda;
    const Env empty;
    const auto& patternScope=anonymous ? empty : outer;
    std::set<std::string> guardVars;
    if (conditional) {
        for (const auto& [name,_] : outer.bindings) guardVars.insert(name);
    } else if (!scopedMatch(control) && !lengthInstance && !outer.bindings.empty())
        guardVars=coverage::captures(cs,outer,subject,anonymous);
    for (const auto& name : guardVars) space.push_back(zonk(outer.bindings.at(name).type));
    for (auto& t : space) t=adtSpace(t);
    auto domain=ty(K::Product,{},space);
    Ty remaining=domain;
    bool inferredSpace=contains(remaining,K::Meta);
    Types outputs;
    std::vector<Env> exits;
    std::vector<size_t> returning;
    bool coveredConditional=false;
    bool uncertain=false;
    std::vector<const Clause*> unresolved;
    for (auto& c : cs) {
        if (remaining->kind==K::Bottom && scopedMatch(control) && outputs.size()==1) {
            // The ordinary pattern checker proved the generated catch-all
            // unreachable, including equality and non-linear patterns.
            coveredConditional=true;
            break;
        }
        // The success edge has now checked the remaining statements of
        // this layer. Even a later bind selects fail/1 for an earlier miss.
        if (maybe && maybe->head && scopedMatch(control) && outputs.size() == 1)
            maybeFailure(control, uncertain ? "coverage not proved for " + show(remaining)
                                            : "uncovered input " + witness(remaining));
        Env start=outer;
        // Each anonymous clause binds its own parameters. The same
        // spelling can still denote a capture in a different clause.
        if (anonymous)
            for (const auto& name : parameterNames(c.patterns))
                if (auto old=start.bindings.extract(name); old)
                    start.priorVersions.emplace(old.mapped().id,std::move(old.mapped()));
        Types raw;
        for (auto& p : c.patterns) raw.push_back(shape(p,start,false));
        if (!conditional && !guardVars.empty()) raw.resize(space.size(),ty(K::Any));
        Ty matched=conditional?remaining:meet(remaining,ty(K::Product,{},raw));
        if (matched->kind==K::Bottom || std::ranges::any_of(unresolved,[&](const Clause* prior) {
                return coverage::subsumes(prior->patterns,c.patterns,patternScope);
            }))
            fail(c.loc,"unreachable clause or incompatible pattern");
        if (subject) {
            auto& variable=start.bindings.at(subject->text);
            variable.type=patternTypes(variable.type,patternField(matched,0));
        } else if (resourceSubject) {
            auto& variable=start.bindings.at(resourceSubject->text);
            variable.type=resourceAlternatives(variable.type,patternField(matched,0));
        }
        size_t column=inputs.size();
        for (const auto& name : guardVars) {
            if (auto it=start.bindings.find(name); it!=start.bindings.end())
                it->second.type=patternTypes(space[column],patternField(matched,column));
            ++column;
        }
        bool linear=true;
        for (size_t i=0;i<c.patterns.size();++i) {
            auto t=patternField(matched,i);
            if (dependent(inputs[i]) || inputs[i]->kind==K::Meta)
                t=inputs[i];
            auto& p=c.patterns[i];
            // A generic subject may need a wider space to test a constructor.
            // Failure and a final ?= both return the original whole value.
            bool widened=scopedMatch(control) && cs.size()==2 &&
                         inputs[i]!=control->args.front()->type;
            if (widened && &c==&cs.back()) t=control->args.front()->type;
            if (!widened) t=patternTypes(inputs[i],t);
            auto source=control && control->op==Op::Case && !widened ? control->args.front() : Node{};
            bind(p,t,start,linear,false,origin,scopedMatch(control),source);
            // Only the generated alias shares the ?= site. User aliases
            // in a continuing block keep the narrower successful pattern.
            if (widened && p->op==Op::Match && p->loc==c.loc) {
                auto& whole=p->args.back();
                whole->type=control->args.front()->type;
                start.bindings.at(whole->text).type=whole->type;
            }
            if (linear && control && control->op==Op::Case)
                rememberAggregate(c.patterns[i],control->args.front(),start);
        }
        std::vector<Env> choices;
        bool possible=false;
        auto subtractRow=[&](const Env& branch) {
            Types row;
            for (auto& p : c.patterns) {
                // An unguarded cons pattern covers all tails in this
                // column. Its specialized binder type only refines the body.
                auto s = shape(p, branch, !lengthInstance || !c.guards.empty());
                if (linear && p->op==Op::Var && c.guards.empty()) s=ty(K::Any);
                if (subject && !c.guards.empty())
                    s=meet(s,branch.bindings.at(subject->text).type);
                row.push_back(s);
            }
            for (auto& name : guardVars) {
                // A local guard on a shadowing parameter imposes no
                // restriction on the separate outer capture column.
                const auto& binding=branch.bindings.at(name);
                row.push_back(binding.id==outer.bindings.at(name).id ? binding.type : ty(K::Any));
            }
            auto product=ty(K::Product,{},row);
            // A guard can supply the missing type of an inferred parameter.
            // Compare all three domains under the same solved constraints.
            if (inferredSpace) {
                matched=zonk(matched);
                remaining=zonk(remaining);
                product=zonk(product);
            }
            possible |= meet(matched,product)->kind!=K::Bottom;
            remaining=subtract(remaining,product);
        };
        auto cover=[&](const Env& branch) {
            if (!branch.reachable) return;
            if (linear || (subject && c.patterns.front()->op==Op::Var &&
                           c.patterns.front()->binding==subject->binding))
                return subtractRow(branch);
            if (!scopedMatch(control) && !lengthInstance) {
                if (auto rows=coverage::equalities(c.patterns,patternScope,branch,guardVars)) {
                    for (const auto& row : *rows) subtractRow(row);
                    return;
                }
                if (c.guards.empty()) unresolved.push_back(&c);
            }
            possible=uncertain=true;
        };
        if (c.guards.empty()) {
            choices.push_back(start);
            cover(start);
        }
        for (auto& guard : c.guards) {
            Env branch=start;
            bool exact=true, captured=false;
            ++inGuard;
            for (auto& test : guard) {
                auto t=infer(test,branch,boolean());
                require(test,t,boolean(),branch);
                exact=narrow(test,branch,true) && exact;
                // An untracked capture cannot justify subtracting the row.
                if (!conditional)
                    walk(test,[&](const Node& x) {
                        if (x->op==Op::Var && outer.bindings.contains(x->text) &&
                            outer.bindings.at(x->text).id==x->binding &&
                            !guardVars.contains(x->text) && !(subject && x->binding==subject->binding))
                            captured=true;
                    });
            }
            --inGuard;
            if (!branch.reachable) continue;
            choices.push_back(branch);
            if (captured) {
                possible=uncertain=true;
            } else if (exact) {
                cover(branch);
            } else {
                auto refine=[&](const Node& test,Env& path,bool truth) {
                    return narrow(test,path,truth);
                };
                auto rows=coverage::alternatives(guard,start,refine);
                for (const auto& row : rows.matches) cover(row);
                if (!rows.complete) possible=uncertain=true;
            }
        }
        if (choices.empty()) fail(c.loc,"guard cannot match the input type");
        if (!possible) fail(c.loc,"unreachable clause or incompatible pattern");
        auto env=choices.size()==1 ? choices.front() : merge(choices,start);
        auto result=sequence(c.body,env,expected);
        if (result->kind!=K::Bottom) {
            returning.push_back(outputs.size());
            exits.push_back(env);
        }
        outputs.push_back(result);
    }
    if (coveredConditional) control->clauses.pop_back();
    if (inferredSpace) remaining=zonk(remaining);
    if (!conditional && !guardVars.empty() && remaining->kind!=K::Bottom) {
        // Captures are not arguments, failure payloads or index premises.
        // Their correlation with the input may be unknown at this site.
        space.resize(inputs.size());
        domain=ty(K::Product,{},space);
        remaining=coverage::projectInputs(remaining,domain);
        uncertain=true;
    }
    // A concrete hole in a closed total input domain needs no solver.
    // Keep dependent products and unresolved conditions as proof obligations.
    const bool indexed=std::ranges::any_of(inputs,dependent);
    if (exhaustive && remaining->kind!=K::Bottom && current->pure() && !indexed &&
        !uncertain && !openPatternType(remaining) && outer.facts.empty() &&
        !std::ranges::any_of(current->sig->inputs,dependent))
        fail(cs.front().loc,"E_NON_EXHAUSTIVE: non-exhaustive patterns in "+current->name()+
             ", uncovered input "+witness(remaining));
    if (exhaustive && remaining->kind!=K::Bottom &&
        !program.recordCoverage(*current,cs.front().loc,inputs,remaining,outer.facts)) {
        auto missing=uncertain ? "coverage not proved for "+show(remaining)
                               : "uncovered input "+witness(remaining);
        auto loc=cs.front().loc;
        if (!conditional) {
            auto code=coverage::failureCode(inferredSpace ? zonk(domain) : domain,remaining);
            if (!code.empty())
                fail(loc,code+": non-exhaustive patterns in "+current->name()+
                     " may expose restricted arguments, "+missing);
        }
        if (origin)
            fail(loc,"E_UNTRUSTED_FACT: non-exhaustive patterns for an external value from "+
                 origin->source.str()+", "+missing);
        auto message="non-exhaustive patterns in "+current->name()+", "+missing;
        if (current->pure() || indexed)
            fail(loc,message);
        std::cerr << loc.str() << ": warning: W_NON_EXHAUSTIVE: " << message << '\n';
    }
    if ((publish || (control && !anonymous)) && !exits.empty()) {
        if (publish) {
            auto scope=merge(exits,outer);
            // A single normal exit can publish a binding too. Give that
            // use its own name at the join, so a use inside the arm cannot
            // be mistaken for a reason to retain the owner after the arm.
            if (control && exits.size()==1)
                for (auto& [name,binding] : scope.bindings) {
                    auto prior=outer.bindings.find(name);
                    if (prior==outer.bindings.end() || prior->second.id!=binding.id)
                        binding.id=++fresh;
                }
            outer=std::move(scope);
        }
        if (control) {
            // A maybe expression exports its result, never its names. Keep
            // evidence for the selected value or aggregate without joining
            // inner versions with bindings in the surrounding scope.
            Env local;
            auto& joinedScope=publish ? outer : local;
            control->merges.clear();
            for (auto& [name, binding] : joinedScope.bindings) {
                BindingMerge joined{binding.id, {}, name};
                for (size_t i = 0; i < exits.size(); ++i) {
                    auto found = exits[i].bindings.find(name);
                    if (found != exits[i].bindings.end() && found->second.id != binding.id)
                        joined.inputs.emplace(returning[i], found->second.id);
                }
                if (!joined.inputs.empty()) control->merges.push_back(std::move(joined));
            }
            if (control->valueId && (control->op==Op::Case || control->op==Op::If)) {
                auto& terms=joinedTerms[control];
                terms={};
                Types values,lengths;
                bool numbers=true,vectors=true,sequences=true;
                for (size_t i=0;i<exits.size();++i) {
                    auto& last=cs[returning[i]].body.back();
                    numbers &= !last->origin && subtype(last->type,natural());
                    vectors &= !last->origin && last->type->kind==K::Vector;
                    sequences &= !last->origin && subtype(last->type,list(ty(K::Any)));
                    if (numbers || vectors) values.push_back(valueOf(last,exits[i]));
                    if (sequences) lengths.push_back(sizeOf(last,exits[i]));
                }
                auto choose=[&](const Types& incoming,Ty Binding::*field,const std::string& prefix) {
                    auto& term=incoming.front();
                    if (term && std::ranges::all_of(incoming,[&](const Ty& t){return equal(term,t);}))
                        return term;
                    // A case arm can end with a binding. Its expression and
                    // that binding refer to the very same selected value.
                    for (auto& [name,b] : joinedScope.bindings) {
                        auto bound=b.*field;
                        if (!bound || b.origin) continue;
                        bool aliases=true;
                        for (size_t i=0;i<exits.size();++i) {
                            auto it=exits[i].bindings.find(name);
                            if (it==exits[i].bindings.end() || !incoming[i] ||
                                !equal(incoming[i],it->second.*field)) {
                                aliases=false;
                                break;
                            }
                        }
                        if (aliases) return bound;
                    }
                    auto name=prefix+std::to_string(control->valueId);
                    auto result=ty(K::Value,name,{},{},control->loc);
                    mergeFacts(joinedScope,exits,result,incoming);
                    return result;
                };
                if (numbers || vectors) terms.value=choose(values,&Binding::value,"result");
                if (sequences && std::ranges::none_of(lengths,[](const Ty& t){return !t;}))
                    terms.length=choose(lengths,&Binding::length,"extent");
            }
            rememberAggregates(control,expected,returning,joinedScope,exits);
        }
    }
    return unionOf(outputs);
}
} // namespace ebi
