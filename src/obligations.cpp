#include "ebi/core.hpp"

#include <algorithm>
#include <sstream>

namespace ebi {
bool finUnion(const Ty& domain) {
    return domain && domain->kind==K::Union && !domain->args.empty() &&
           std::ranges::all_of(domain->args,[](const Ty& arm) {return arm->kind==K::Fin;});
}

Relation finMembership(Ty subject,const Ty& domain) {
    if (domain->kind==K::Fin) return {"<",std::move(subject),domain->args[0]};
    if (!finUnion(domain))
        fail(domain->loc,"E_INDEX_KIND: cannot represent membership in "+show(domain));
    return {"member",std::move(subject),domain};
}

void validateDependentUnion(const Ty& t,bool direct,bool pure,const std::string& context) {
    if (!t || !dependent(t)) return;
    if (t->kind==K::Union) {
        if (direct && finUnion(t)) return;
        // A raw Nat cannot retain a nested disjunction. Ordinary disjoint
        // tags can still select their own field constraints at a match.
        bool unsupported=pure || finUnion(t);
        for (size_t i=0;!unsupported && i<t->args.size();++i) {
            auto& arm=t->args[i];
            if (!dependent(arm)) continue;
            for (auto& other : t->args) {
                if (arm==other || equal(arm,other)) continue;
                // An ordinary, non-dependent supertype may subsume a
                // singleton such as nat(add(N,0)) | integer(). Its original
                // well-formedness obligations still run below.
                if (!dependent(other) && arm->kind==K::Nat &&
                    subtype(natural(),other)) continue;
                if (meet(arm,other)->kind!=K::Bottom) {
                    unsupported=true;
                    break;
                }
            }
        }
        if (unsupported) {
            auto first=std::ranges::find_if(t->args,[](const Ty& arm) {
                return arm->kind==K::Fin && !arm->loc.file.empty();
            });
            auto site=first==t->args.end()?t->loc:(*first)->loc;
            auto declaration=t->loc.file.empty() || t->loc==site ? "" :
                ", union declared at "+t->loc.str();
            fail(site,"E_INDEX_KIND: cannot represent dependent union "+show(t)+
                      " in "+context+declaration);
        }
    }
    for (auto& arg : t->args) validateDependentUnion(arg,false,pure,context);
}

std::string Relation::disjunction(const std::string& subject,
                                  const std::function<std::string(const Ty&)>& bound) const {
    std::vector<std::string> clauses;
    for (auto& branch : rhs->args)
        clauses.push_back(subject+" < "+bound(branch->args[0]));
    return join(clauses," ∨ ");
}

namespace {
std::string render(const Relation& r) {
    if (r.op=="empty") return "unreachable "+show(r.lhs);
    if (r.op=="proposition") return show(r.lhs);
    if (r.op=="member") return r.disjunction(show(r.lhs),show);
    return show(r.lhs)+" "+r.op+" "+show(r.rhs);
}

Relation predicate(const Ty& t) {
    if (t->kind==K::App) return {"proposition",t,{}};
    auto op=t->name=="eq"?"=":t->name=="lt"?"<":t->name=="le"?"<=":"=/=";
    return {op,t->args[0],t->args[1]};
}

void quantify(const Ty& t,Subst& binders,const Subst& declared) {
    if (!t) return;
    if (t->kind==K::Val && t->args[0]->kind==K::Value)
        binders.insert_or_assign(t->args[0]->name,t->args[1]);
    if (t->kind==K::Value && !binders.contains(t->name)) {
        auto domain=declared.contains(t->name)?declared.at(t->name):natural();
        binders.emplace(t->name,domain);
        // A vector's carrier can introduce further indices which do not
        // occur explicitly in the surrounding equality.
        if (domain->kind==K::Vector) quantify(domain,binders,declared);
    }
    for (auto& arg : t->args) quantify(arg,binders,declared);
}

bool mentions(const Ty& term,const std::string& name) {
    if (!term) return false;
    if (term->kind==K::Pi || term->kind==K::Sigma) {
        auto& binder=term->args[0];
        if (binder->args[0]->name==name)
            return binder->kind==K::Val && mentions(binder->args[1],name);
    }
    return (term->kind==K::Value && term->name==name) ||
           std::ranges::any_of(term->args,[&](const Ty& arg) {return mentions(arg,name);});
}

// Work only on the unreduced declaration. In particular the proposition
// being defined is never one of its own hypotheses. A nested subtraction
// has to be justified before it can occur in a later premise.
struct Preconditions {
    Program& program;
    std::string context;
    std::vector<Fact> assumptions;
    std::vector<ObligationId> dependencies;
    Subst binders;
    std::set<std::string> aliasParameters;

    void naturalOperand(const Ty& x) const {
        Ty domain;
        std::string declaration;
        if (x->kind==K::Value && binders.contains(x->name))
            domain=binders.at(x->name);
        if (x->kind==K::App) {
            auto f=program.lookup(x->module,{x->name,static_cast<int>(x->args.size())});
            if (!f || !f->sig) fail(x->loc,"E_INDEX_KIND: unresolved type-level application "+show(x));
            domain=f->sig->output;
            declaration=" declared at "+f->sig->loc.str();
        }
        if (domain && !subtype(domain,natural()))
            fail(x->loc,"E_INDEX_KIND: expected a natural number index, got "+show(x)+
                 " of type "+show(domain)+declaration);
    }

    void input(const Ty& t) {
        if (t->kind==K::Predicate) assumptions.push_back({predicate(t),{{t->loc}}});
        if (t->kind!=K::Val || t->args[0]->kind!=K::Value) return;
        auto& x=t->args[0];
        auto& domain=t->args[1];
        binders[x->name]=domain;
        if (domain->kind==K::Nat || domain->kind==K::Index)
            assumptions.push_back({{"=",x,domain->args[0]},{{t->loc}}});
        if (domain->kind==K::Fin || finUnion(domain))
            assumptions.push_back({finMembership(x,domain),{{t->loc}}});
        if (simpleInt(domain)) {
            if (auto n=lower(domain);n && *n>0) assumptions.push_back({{"<=",integer(*n),x},{{t->loc}}});
            if (auto n=upper(domain);n && *n>=0) assumptions.push_back({{"<=",x,integer(*n)},{{t->loc}}});
        }
    }

    void inspect(const Ty& t) {
        if (t->kind==K::Pi || t->kind==K::Sigma) {
            auto& binder=t->args[0];
            // nat(N) introduces N here. It does not read an outer value
            // with that spelling. A val binder's domain is still external.
            if (binder->kind!=K::Nat || binder->args[0]->kind!=K::Value) inspect(binder);
            auto nested=*this;
            auto& name=binder->args[0]->name;
            nested.binders.erase(name);
            nested.aliasParameters.erase(name);
            std::erase_if(nested.assumptions,[&](const Relation& r) {
                return mentions(r.lhs,name) || mentions(r.rhs,name);
            });
            nested.input(binder);
            nested.inspect(t->args[1]);
            dependencies=std::move(nested.dependencies);
            return;
        }
        for (auto& arg : t->args) inspect(arg);
        if (t->kind==K::Calc && t->name!="length") {
            for (auto& arg : t->args) naturalOperand(arg);
        } else if (t->kind==K::Vector || t->kind==K::Nat || t->kind==K::Fin || t->kind==K::Index ||
                   (t->kind==K::Name && t->module=="ebi" && !t->args.empty() &&
                    (t->name=="array" || t->name=="buffer" ||
                     (t->name=="slice" && t->args.size()==2)))) {
            naturalOperand(t->args[0]);
        }
        if (t->kind==K::Calc && t->name=="sub") {
            // Only this specific open premise must await an actual alias
            // application. Closed premises in sibling or nested terms stand.
            if (std::ranges::any_of(aliasParameters,[&](const auto& name) {
                return mentions(t,name);
            })) return;
            auto id=program.record({t->loc,context,assumptions,{"<=",t->args[1],t->args[0]},
                                    GoalKind::NatSub,nullptr,dependencies,binders,t});
            dependencies.push_back(id);
        }
    }
};
} // namespace

Nodes retainedStatements(const Nodes& body) {
    // Cleanup analysis and lowering must agree about the full expressions
    // which execute. Preserve the lexical argument order, exactly once.
    Nodes result;
    for (size_t i=0;i<body.size();++i) {
        auto& e=body[i];
        // The checker proved every use of this capture-free binding was
        // resolved statically. No argument or match test remains to run.
        if (i+1<body.size() && e->op==Op::Match && e->erased) continue;
        if (i+1<body.size() && e->erased && e->op==Op::Call && e->target &&
            e->target->mode==Mode::Proof) {
            for (auto& arg : e->args)
                if (arg->preserveEvaluation) result.push_back(arg);
        } else result.push_back(e);
    }
    return result;
}

EvidenceSite evidenceSite(const Node& subject,const Node& condition) {
    EvidenceSite site{condition?condition->loc:subject->loc,subject->valueId,subject->binding};
    if (auto& origin=subject->origin) {
        site.valueId=origin->valueId;
        site.path=origin->path;
    }
    return site;
}

ObligationId Program::record(Obligation obligation) {
    auto id=static_cast<ObligationId>(obligations.size()+1);
    for (auto dep : obligation.dependencies)
        if (!dep || dep>=id)
            fail(obligation.loc,"E_PROOF_DEPENDENCY: obligation depends on itself or an unavailable goal");
    obligation.id=id;
    auto declared=std::move(obligation.binders);
    obligation.binders.clear();
    auto add=[&](const Relation& r) {
        quantify(r.lhs,obligation.binders,declared);
        quantify(r.rhs,obligation.binders,declared);
    };
    add(obligation.goal);
    for (auto& r : obligation.assumptions) add(r);
    obligations.push_back(std::move(obligation));
    return id;
}

void Program::recordProofUse(const Function& f,const Node& arg,const std::vector<Fact>& facts,
                             Subst binders) {
    auto kind=arg->text=="refl"?GoalKind::Reflexivity:GoalKind::Proposition;
    Obligation goal{arg->loc,f.name(),facts,predicate(arg->type),kind,f.pure()?&f:nullptr,
                    {},std::move(binders)};
    goal.use=evidenceSite(arg);
    record(std::move(goal));
}

void Program::registerSignature(const Function& f,const std::vector<Types>& discarded) {
    auto& sig=*f.sig;
    Preconditions scope{*this,f.name()};
    auto context=f.name()+" declared at "+sig.loc.str();
    for (auto& input : sig.inputs)
        validateDependentUnion(input->kind==K::Val?input->args[1]:input,true,f.pure(),context);
    validateDependentUnion(sig.output,true,f.pure(),context);
    // Bind the declared sorts before inspecting early occurrences. Only
    // already inspected parameters supply assumptions for a premise.
    for (auto& t : sig.inputs)
        if (t->kind==K::Val && t->args[0]->kind==K::Value)
            scope.binders.emplace(t->args[0]->name,t->args[1]);
    for (size_t i=0;i<sig.inputs.size();++i) {
        for (auto& term : discarded[i]) scope.inspect(term);
        scope.inspect(sig.inputs[i]);
        scope.input(sig.inputs[i]);
    }
    for (auto& term : discarded.back()) scope.inspect(term);
    for (auto& [_,constraint] : sig.constraints) scope.inspect(constraint);
    scope.inspect(sig.output);
    if (f.mode==Mode::Proof)
        record({sig.output->loc,scope.context,scope.assumptions,predicate(sig.output),
                GoalKind::Proposition,&f,scope.dependencies,scope.binders});
}

void Program::registerAlias(const Alias& a,const Ty& type) {
    Preconditions scope{*this,"type "+a.module+":"+label(a.key)};
    for (auto& param : a.params) scope.aliasParameters.insert(param->name);
    scope.inspect(type);
}

void Program::registerDeclaration(const std::string& context,const Ty& type) {
    Preconditions{*this,context}.inspect(type);
}

bool Program::recordCoverage(const Function& f,const Loc& loc,const Types& inputs,
                             const Ty& remaining,const std::vector<Fact>& facts) {
    // Keep each uncovered product as a possible branch until either the
    // dependent match itself or a theorem for this row rules it out.
    auto rows=remaining->kind==K::Union?remaining->args:Types{remaining};
    for (auto& row : rows) {
        auto assumptions=facts;
        if (row->kind==K::Product && row->args.size()==inputs.size()) {
            for (size_t i=0;i<inputs.size();++i) {
                if (inputs[i]->kind!=K::Vector) continue;
                auto& n=inputs[i]->args[0];
                if (row->args[i]->kind==K::Nil) assumptions.push_back({{"=",n,integer(0)},{{loc}}});
                if (row->args[i]->kind==K::Cons) assumptions.push_back({{">",n,integer(0)},{{loc}}});
            }
        }
        if (!f.pure() && assumptions.size()==facts.size()) return false;
        record({loc,f.name(),std::move(assumptions),{"empty",row,{}},GoalKind::Coverage,
                f.pure()?&f:nullptr});
    }
    return true;
}

std::vector<std::string> Obligation::parameters() const {
    // Use the same dependency order in the declaration and at each
    // application of its evidence. Preserve lexical order otherwise.
    std::vector<std::string> result;
    std::set<std::string> active,done;
    std::function<void(const std::string&)> visit=[&](const std::string& name) {
        if (done.contains(name)) return;
        if (!active.insert(name).second)
            fail(loc,"E_PROOF_DEPENDENCY: circular domain for "+name);
        auto& t=binders.at(name);
        if (t->kind==K::Vector)
            for (auto& [key,_] : binders)
                if (mentions(t,key)) visit(key);
        active.erase(name);
        done.insert(name);
        result.push_back(name);
    };
    for (auto& [name,_] : binders) visit(name);
    return result;
}

std::string Obligation::describe() const {
    std::ostringstream out;
    out<<"goal #"<<id<<" "<<loc.str()<<" "<<context<<" ";
    if (kind==GoalKind::NatSub) out<<"indexSub premise ";
    if (kind==GoalKind::Coverage) out<<"coverage ";
    if (kind==GoalKind::Proposition) out<<"proposition ";
    if (kind==GoalKind::Reflexivity) out<<"explicit reflexivity ";
    for (auto& var : parameters()) out<<"("<<var<<" : "<<show(binders.at(var))<<") ";
    for (auto& fact : assumptions) out<<"["<<render(fact)<<"] ";
    out<<render(goal);
    auto bounds=[&](const Relation& relation) {
        if (relation.op!="member") return;
        for (auto& branch : relation.rhs->args) out<<" bound@"<<branch->loc.str();
    };
    if (!dependencies.empty()) {
        out<<" depends on";
        for (auto dep : dependencies) out<<" #"<<dep;
    }
    if (definition) out<<" in definition "<<definition->name();
    auto identify=[&](const EvidenceSite& site) {
        if (site.valueId) out<<" value="<<site.valueId;
        for (auto& field : site.path) out<<"."<<field;
        if (site.bindingId) out<<" binding="<<site.bindingId;
    };
    identify(use);
    bounds(goal);
    for (auto& fact : assumptions) bounds(fact);
    for (size_t i=0;i<assumptions.size();++i)
        for (auto& site : assumptions[i].sources) {
            out<<" fact["<<i<<"]@"<<site.loc.str();
            identify(site);
        }
    return out.str();
}
} // namespace ebi
