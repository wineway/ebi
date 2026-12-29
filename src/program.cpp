#include "ebi/core.hpp"
#include "ebi/effects.hpp"
#include "ebi/interface.hpp"
#include "ebi/callbacks.hpp"
#include "ebi/contracts.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/specialize.hpp"
#include "ebi/generics.hpp"
#include "ebi/derive.hpp"
#include "ebi/layout.hpp"
#include "ebi/heap.hpp"
#include "ebi/records.hpp"
#include "ebi/tuple_expansion.hpp"
#include "ebi/numbers.hpp"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <ranges>
#include <sstream>

namespace ebi {
void walk(const Node& expr, const std::function<void(const Node&)>& visit) {
    visit(expr);
    for (auto& arg : expr->args) walk(arg, visit);
    walk(expr->clauses, visit);
}
void walk(const Clauses& clauses, const std::function<void(const Node&)>& visit) {
    for (auto& c : clauses) {
        for (auto& x : c.patterns) walk(x,visit);
        for (auto& guard : c.guards)
            for (auto& x : guard) walk(x,visit);
        for (auto& x : c.body) walk(x,visit);
    }
}
bool Function::erased() const {
    return mode == Mode::Proof || (sig && ghost(sig->output));
}
Key Function::runtimeKey() const {
    if (!sig) return key;
    return {key.first,static_cast<int>(std::ranges::count_if(sig->inputs,[](const Ty& t){
        return !ghost(t);
    }))};
}
Function* Program::lookup(const std::string& module, const Key& key) {
    auto it = modules.find(module);
    if (it == modules.end()) return nullptr;
    auto f = it->second.functions.find(key);
    return f == it->second.functions.end() ? nullptr : &f->second;
}
Alias* Program::alias(const Ty& t) {
    auto it = modules.find(t->module);
    if (it == modules.end()) return nullptr;
    auto a = it->second.aliases.find({t->name,static_cast<int>(t->args.size())});
    return a == it->second.aliases.end() ? nullptr : &a->second;
}

namespace {
bool reservedModule(std::string_view name) {
    return name=="ebi" || name=="ebi_mem" || name=="ebi_heap" || name=="ebi_num" ||
           name=="ebi_array" || name=="ebi_slice" || name=="ebi_vector";
}
bool safeName(const std::string& name) {
    return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos &&
           name.find('\0') == std::string::npos;
}
void visitTypes(const Ty& t, const std::function<void(const Ty&)>& visit) {
    visit(t);
    for (auto& a : t->args) visitTypes(a,visit);
}
void signatureTypes(const Signature& sig,const std::function<void(const Ty&)>& visit) {
    for (auto& a : sig.inputs) visitTypes(a,visit);
    visitTypes(sig.output,visit);
    for (auto& [_,c] : sig.constraints) visitTypes(c,visit);
}
std::vector<Ty> alternatives(const Ty& t) {
    if (t->kind != K::Union) return {t};
    Types out;
    for (auto& branch : t->args)
        for (auto& a : alternatives(branch))
            out.push_back(a);
    return out;
}
void splitConstructors(Alias& a) {
    a.indices.resize(a.params.size());
    std::set<std::string> seen;
    for (auto& raw : alternatives(a.body)) {
        auto pattern = raw;
        Types result = a.params;
        if (raw->module == "ebi" && raw->name == "ctor" && raw->args.size()==2) {
            pattern = raw->args[0];
            auto ret = raw->args[1];
            if (ret->kind != K::Name || ret->name != a.key.first ||
                ret->args.size() != a.params.size() || !ret->module.empty())
                fail(ret->loc, "expected a constructor result of " + label(a.key));
            result = ret->args;
            for (size_t i=0; i<result.size(); ++i)
                if (!equal(a.params[i],result[i]))
                    a.indices[i] = true;
        }
        Constructor c{pattern->loc};
        if (pattern->kind == K::Literal)
            c.tag = pattern->name;
        else if (pattern->kind == K::Product && !pattern->args.empty() &&
                 pattern->args[0]->kind == K::Literal) {
            c.tuple = true;
            c.tag = pattern->args[0]->name;
            c.fields.assign(pattern->args.begin()+1,pattern->args.end());
        } else
            fail(pattern->loc,"inductive constructors must be atoms or tagged tuples");
        if (!seen.insert(c.tag).second)
            fail(pattern->loc,"duplicate constructor " + c.tag);
        c.result = result;
        a.constructors.push_back(c);
    }
}
Ty indexTerm(const Ty& t) {
    if (t->kind == K::Var) return ty(K::Value,t->name,{},{},t->loc);
    if (t->kind == K::Integer && t->name.starts_with('-'))
        fail(t->loc, "negative natural number index");
    if (t->kind == K::Integer || t->kind == K::Value || t->kind == K::Calc ||
        t->kind == K::App || t->kind == K::Literal)
        return t;
    fail(t->loc,"expected a value or index expression, got " + show(t));
}

// All implicit bindings use the same name + arity registry as shadowing
// diagnostics. No spelling in expression position goes through this table.
std::string shorthand(const Key& key) {
    if (key==Key{"buffer",0}) return "ebi_mem";
    if (!key.second && machineName(key.first)) return "ebi";
    static const std::set<Key> builtins{
        {"array",2},{"slice",1},{"slice",2},{"vec",2},
        {"nat",0},{"nat",1},{"fin",1},{"buffer",1},
        {"unique",1},{"borrow",1},{"borrow_mut",1},{"local",1},{"once",1}
    };
    return builtins.contains(key) ? "ebi" : "";
}

Ty naturalIndex(const Ty& term,const Loc& loc) {
    if (term->kind!=K::Var && term->kind!=K::Value && term->kind!=K::Integer &&
        term->kind!=K::Calc && term->kind!=K::App)
        fail(loc,"E_INDEX_KIND: expected a natural number index, got " + show(term));
    return indexTerm(term);
}

void requireOnceFunction(const Ty& operand,const Loc& loc) {
    if (operand->kind!=K::Fun && operand->kind!=K::Var)
        fail(loc,"E_MODE_KIND: once expects a function type");
}

class Resolver {
    Program& p;
    std::set<std::pair<std::string,Key>> stack;
    Types subtractions;
    Types genericSets;
    // Constrain each formal used as a cell payload at the point of
    // instantiation, even when the expanded type forgets that parameter.
    const Alias* typeAlias{};
    Types genericCells;
    Function* definition{};

    void cellArgument(const Ty& payload,const Loc& use) {
        if (heapTemplate(payload)) {
            if (typeAlias) {
                checkHeapTemplate(payload,use);
                visitTypes(payload,[&](const Ty& param) {
                    if ((param->kind==K::Var || param->kind==K::Value) &&
                        std::ranges::none_of(typeAlias->params,[&](const Ty& formal) {
                            return formal->name==param->name;
                        }))
                        fail(use,"E_HEAP_STORAGE: unbound cell parameter "+show(param));
                });
                genericCells.push_back(payload);
                return;
            }
            if (definition)
                return constrainHeap(*definition,payload,use);
        }
        heapLayout(payload,layoutAbi(p.wordBits,p.layoutAbiName),use);
    }

    static bool symbolicDomain(const Ty& t) {
        if ((t->kind==K::Fin || t->kind==K::Nat || t->kind==K::Vector ||
             t->kind==K::Index) && t->args.front()->kind!=K::Integer)
            return true;
        if (t->kind==K::Val || t->kind==K::Pi || t->kind==K::Sigma) return true;
        return std::ranges::any_of(t->args,symbolicDomain);
    }

    static void checkSetOperation(const Ty& operation) {
        const auto& a=operation->args[0];
        const auto& b=operation->args[1];
        // Set operations on machine ranges can use structural containment.
        // For unknown indices that same test would compare only their bases.
        if (equal(a,b) || a->kind==K::Bottom || b->kind==K::Bottom ||
            b->kind==K::Any || (operation->name=="intersect" && a->kind==K::Any)) return;
        if (symbolicDomain(a) || symbolicDomain(b))
            fail(operation->loc,"E_INDEX_KIND: cannot preserve dependent membership in "+
                 show(operation));
    }

    static bool retained(const Ty& term,const Ty& result) {
        if (term->loc==result->loc) {
            if (term->kind==K::Pi || term->kind==K::Sigma) {
                if (term->kind==result->kind && equal(term->args[0],result->args[0]) &&
                    retained(term->args[1],result->args[1])) return true;
            } else if (equal(term,result)) return true;
        }
        return std::ranges::any_of(result->args,[&](const Ty& arg) {return retained(term,arg);});
    }

    void layoutConstructors(LayoutSpec& spec,const Ty& subject) {
        auto alias=p.alias(subject);
        if (!alias || !alias->inductive)
            fail(spec.loc,"E_LAYOUT: missing inductive declaration for "+show(subject));
        auto& decl=*alias;
        if (std::ranges::any_of(decl.indices,[](bool indexed){return indexed;}))
            fail(spec.loc,"E_LAYOUT: indexed inductive layout requires a fixed constructor set");
        auto identity=std::pair{decl.module,decl.key};
        if (!stack.insert(identity).second)
            fail(spec.loc,"E_LAYOUT_CYCLE: recursive native entity "+decl.module+":"+label(decl.key));
        for (auto& param : decl.params) spec.parameters.push_back(param->name);
        for (auto& branch : alternatives(decl.body)) {
            auto pattern=branch;
            if (branch->module=="ebi" && branch->name=="ctor" && branch->args.size()==2)
                pattern=branch->args[0];
            spec.constructors.push_back(resolve(decl.module,pattern));
        }
        stack.erase(identity);
    }

    Ty applyLayout(const std::string& module,const Key& key,const Ty& subject,const Loc& use) {
        auto& m=p.modules.at(module);
        auto it=m.layouts.find(key);
        auto result=subject;
        if (it!=m.layouts.end()) {
            auto spec=it->second;
            if (subject->kind==K::Adt && (!subject->layout || subject->layout->constructors.empty())) {
                auto adt=std::make_shared<LayoutSpec>(*spec);
                layoutConstructors(*adt,subject);
                spec=std::move(adt);
            }
            result=withLayout(subject,spec);
        }
        if (result->layout && !result->layout->mode.empty() && !contains(result,K::Var) &&
            !contains(result,K::Value)) {
            solveLayout(result,layoutAbi(p.wordBits,p.layoutAbiName),use);
            m.layoutSubjects.try_emplace({use.file,use.line,use.col},LayoutSubject{use,result});
        }
        return result;
    }

    Ty record(const std::string& mod,const Ty& t) {
        auto& module=p.modules.at(mod);
        auto decl=module.records.find(t->name);
        if (decl==module.records.end())
            fail(t->loc,"E_RECORD: unknown record #"+t->name);
        Key key{t->name,-1};
        if (!stack.emplace(mod,key).second)
            fail(t->loc,"E_LAYOUT_CYCLE: recursive record #"+t->name);
        auto& fields=decl->second.fields;
        Types args{atom(t->name)};
        for (auto& field : fields) args.push_back(resolve(mod,field.type));
        LayoutSpec fieldsOnly{decl->second.loc,key};
        fieldsOnly.module=mod;
        for (auto& field : fields) fieldsOnly.fieldNames.push_back(field.name);
        fieldsOnly.fieldStorage.assign(args.begin()+1,args.end());
        std::set<std::string> seen;
        for (auto& field : t->args) {
            auto it=std::ranges::find(fields,field->name,&RecordField::name);
            if (it==fields.end() || !seen.insert(field->name).second)
                fail(field->loc,"E_RECORD_FIELD: unknown or repeated field "+field->name);
            auto& original=args[1+(it-fields.begin())];
            auto refined=resolve(mod,field->args.front());
            if (!subtype(refined,original))
                fail(field->loc,"E_RECORD_FIELD: "+show(refined)+" does not refine "+show(original));
            original=refined;
        }
        stack.erase({mod,key});
        auto& loc=t->loc;
        module.typeBindings.try_emplace({loc.file,loc.line,loc.col},
            TypeBinding{loc,show(t),mod,{"#"+t->name,0},decl->second.loc});
        auto subject=ty(K::Product,"#"+t->name,std::move(args),mod,t->loc);
        return applyLayout(mod,key,withLayout(subject,std::make_shared<const LayoutSpec>(fieldsOnly)),t->loc);
    }

    Ty named(const std::string& mod, const Ty& t, Types args,bool sourceUse=true) {
        auto& n = t->name;
        auto size = args.size();
        Key key{n,static_cast<int>(size)};
        auto binding=[&](const std::string& module,std::optional<Loc> decl={}) {
            if (!sourceUse) return;
            auto& loc=t->loc;
            p.modules.at(mod).typeBindings.try_emplace({loc.file,loc.line,loc.col},
                TypeBinding{loc,show(t),module,key,std::move(decl)});
        };
        std::string resolved=t->module;
        if (resolved.empty() && !p.modules.at(mod).aliases.contains(key)) resolved=shorthand(key);
        if (resolved.empty()) {
            static const std::map<std::string, K> builtins{
                {"term",K::Any},{"any",K::Any},{"none",K::Bottom},{"no_return",K::Bottom},
                {"atom",K::Atom},{"float",K::Float},{"pid",K::Pid},{"port",K::Port},
                {"reference",K::Reference},{"tuple",K::Tuple},{"map",K::Map},{"binary",K::Binary},
                {"bitstring",K::Bits},{"function",K::Fun},{"nil",K::Nil}
            };
            if (!size) {
                if (auto it = builtins.find(n); it != builtins.end())
                    return ty(it->second);
                if (n=="integer") return range({},{});
                if (n=="non_neg_integer") return natural();
                if (n=="pos_integer") return range(1,{});
                if (n=="neg_integer") return range({},-1);
                if (n=="byte") return range(0,255);
                if (n=="char") return range(0,0x10ffff);
                if (n=="boolean") return boolean();
                if (n=="number") return unionOf({range({},{}),ty(K::Float)});
                if (n=="string") return list(range(0,0x10ffff));
                if (n=="timeout") return unionOf({natural(),atom("infinity")});
                if (n=="module" || n=="node") return ty(K::Atom);
            }
            if (n=="list" && size<=1) return list(size ? args[0] : ty(K::Any));
            if (n=="nonempty_list" && size<=1) {
                auto a = size ? args[0] : ty(K::Any);
                return ty(K::Cons,{}, {a,list(a)});
            }
        }
        if (resolved=="ebi_heap") {
            if (n!="cell" || size!=1)
                fail(t->loc,"E_HEAP_STORAGE: expected ebi_heap:cell(T)");
            binding(resolved);
            cellArgument(args[0],t->loc);
            return ty(K::Name,n,args,resolved,t->loc);
        }
        if (resolved=="ebi_mem" && n=="buffer" && !size) {
            binding(resolved);
            return ty(K::Name,n,{},resolved,t->loc);
        }
        if (resolved == "ebi") {
            binding(resolved);
            auto make = [&](K kind) {return ty(kind,n,args,"ebi",t->loc);};
            if (n=="tuple_map") {
                if (size!=2 || args[1]->kind!=K::Var ||
                    (args[0]->kind!=K::Literal && args[0]->kind!=K::Var))
                    fail(t->loc,"E_TUPLE_MAP: expected ebi:tuple_map(Constructor, Fields)");
                auto& head=args[0];
                auto application=head->kind==K::Var
                    ? ty(K::Hkt,head->name,{args[1]},{},head->loc)
                    : named(mod,ty(K::Name,head->name,{args[1]},head->module,head->loc),{args[1]});
                if (application->kind!=K::Hkt && !application->origins.selected)
                    fail(head->loc,"E_TUPLE_MAP: expected a unary type constructor");
                // Keep the mapped application intact for kind checking and
                // constructor identity, even after expanding a named alias.
                return ty(K::Name,n,{application},"ebi",t->loc);
            }
            if (((n=="sizeof" || n=="alignof") && size==1) || (n=="offsetof" && size==2))
                return queryLayout(p,p.modules.at(mod),t,args[0],true);
            if (shorthand(key)=="ebi") {
                if (!size && (n=="f32" || n=="f64")) return make(K::Float);
                if (!size && (n.starts_with('u') || n.starts_with('i'))) {
                    unsigned bits=n.ends_with("size") ? p.wordBits : std::stoul(n.substr(1));
                    bool signedType=n.starts_with('i');
                    mpz_class bound=mpz_class(1) << (bits-signedType);
                    return ty(K::Range,n,{integer(signedType ? -bound : mpz_class(0)),
                                          integer(bound-1)},"ebi",t->loc);
                }
                if (n=="array" || n=="slice" || n=="buffer") {
                    if (size==2 || n=="buffer")
                        args[0]=naturalIndex(args[0],t->args[0]->loc);
                    return make(K::Name);
                }
                if (n=="unique" || n=="borrow" || n=="borrow_mut" || n=="local" || n=="once") {
                    if (n=="once") requireOnceFunction(args[0],t->loc);
                    return make(K::Name);
                }
            }
            if ((n=="intersect" || n=="except" || n=="difference") && size==2) {
                auto operation=make(K::Name);
                checkSetOperation(operation);
                if (contains(operation,K::Var)) genericSets.push_back(operation);
                return n=="intersect" ? meet(args[0],args[1]) : subtract(args[0],args[1]);
            }
            if (n=="nat" && !size) return natural();
            if (n=="binary" && !size) return ty(K::Binary);
            if (n=="type" && size<=1) {
                if (size) {
                    if (args[0]->kind == K::Var)
                        args[0] = ty(K::Level,args[0]->name);
                    else if (args[0]->kind != K::Integer || args[0]->name.starts_with('-'))
                        fail(t->loc,"expected a universe level");
                }
                return make(K::Universe);
            }
            if (n=="prop" && !size) return make(K::Prop);
            if (n=="vec" && size==2) {
                args[0] = naturalIndex(args[0],t->args[0]->loc);
                return make(K::Vector);
            }
            if ((n=="nat" || n=="fin" || n=="index") && size==1) {
                args[0] = naturalIndex(args[0],t->args[0]->loc);
                return make(n=="nat"?K::Nat:n=="fin"?K::Fin:K::Index);
            }
            if (n=="val" && size==2 && args[0]->kind == K::Var) {
                if (args[1]->kind != K::Universe && args[1]->kind != K::Prop)
                    args[0] = indexTerm(args[0]);
                return make(K::Val);
            }
            if ((n=="sigma" || n=="pi") && size==2) {
                if (args[0]->kind != K::Val && args[0]->kind != K::Nat)
                    fail(t->loc, "expected ebi:val or ebi:nat binder");
                return make(n=="sigma"?K::Sigma:K::Pi);
            }
            if (((n=="add" || n=="sub" || n=="mul") && size==2) ||
                ((n=="succ" || n=="length") && size==1)) {
                for (auto& a : args) a = n=="length" ? indexTerm(a) : naturalIndex(a,t->loc);
                // Keep the source operation for the kernel. Our ebi_add recurses
                // on its second argument, so N + 0 reduces to N but 0 + N may not.
                auto result=make(K::Calc);
                if (n=="sub") subtractions.push_back(result);
                return result;
            }
            if ((n=="eq" || n=="lt" || n=="le" || n=="ne") && size==2) {
                for (auto& a : args)
                    if (a->kind != K::Universe) a = indexTerm(a);
                return make(K::Predicate);
            }
            if (n=="app" && size>=1) {
                auto callee = args.front();
                args.erase(args.begin());
                if (callee->kind==K::Var)
                    return ty(K::Hkt,callee->name,args,{},callee->loc);
                if (callee->kind!=K::Literal)
                    fail(t->args.front()->loc,"E_KIND: ebi:app expects a constructor of kind Type -> Type or a verified function, got "+show(callee));
                auto m = callee->module.empty() ? mod : callee->module;
                Key target{callee->name,static_cast<int>(args.size())};
                auto& imports=p.modules.at(mod).imports;
                if (callee->module.empty() && imports.contains(target)) m=imports.at(target);
                auto f = p.lookup(m,target);
                if (!f) {
                    Types syntax(t->args.begin()+1,t->args.end());
                    auto alias=ty(K::Name,callee->name,std::move(syntax),m,callee->loc);
                    if (auto decl=p.alias(alias); decl && target.second==1) {
                        if (m!=mod && !decl->exported)
                            fail(callee->loc,"E_TYPE_VISIBILITY: private constructor "+m+":"+
                                 label(target)+" declared at "+decl->loc.str());
                        return named(mod,alias,args);
                    }
                    std::vector<std::string> candidates;
                    if (auto owner=p.modules.find(m); owner!=p.modules.end()) {
                        for (auto& [candidate,fn] : owner->second.functions)
                            if (candidate.first==callee->name)
                                candidates.push_back(label(candidate)+" at "+
                                    (fn.sig ? fn.sig->loc : fn.loc).str());
                        for (auto& [candidate,decl] : owner->second.aliases)
                            if (candidate.first==callee->name)
                                candidates.push_back(label(candidate)+" at "+decl.loc.str());
                    }
                    fail(callee->loc,"E_KIND: no visible constructor or function "+m+":"+
                         label(target)+" for ebi:app, expected a unary constructor or matching function"+
                         (candidates.empty() ? "" : ", declared "+join(candidates,", ")));
                }
                if (!f->pure() || f->external || (m!=mod && !f->exported && !f->checkedExport))
                    fail(t->loc,"E_APP_TARGET: type-level application requires an accessible verified function " +
                         f->name()+" declared at "+f->loc.str());
                for (size_t i=0;i<args.size();++i) {
                    // A forward target may still have a syntax signature. Keep
                    // type arguments as types and value indices as values.
                    auto& a=args[i];
                    if (a->kind==K::Var && f->sig) {
                        auto param=f->sig->inputs.at(i);
                        if (param->kind==K::Val ||
                            (param->module=="ebi" && param->name=="val" && param->args.size()==2))
                            param=param->args[1];
                        if (param->kind!=K::Universe && !(param->module=="ebi" && param->name=="type"))
                            a=indexTerm(a);
                    }
                    auto use=std::make_shared<Type>(*a);
                    use->loc=t->args[i+1]->loc;
                    a=std::move(use);
                }
                return ty(K::App,callee->name,args,m,t->loc);
            }
            fail(t->loc,"unknown or malformed ebi type " + label({n,static_cast<int>(size)}));
        }
        auto module = resolved.empty() ? mod : resolved;
        auto x = ty(K::Adt,n,args,module,t->loc);
        auto a = p.alias(x);
        if (!a)
            fail(t->loc,"unknown or private type " + module + ":" + label(key));
        if (mod!=module && !a->exported)
            fail(t->loc,"E_TYPE_VISIBILITY: unknown or private type "+module+":"+label(key)+
                 " declared at "+a->loc.str());
        binding(module,a->loc);
        if (a->inductive) {
            for (size_t i=0; i<size; ++i)
                if (a->indices[i])
                    args[i] = indexTerm(args[i]);
            auto result=applyLayout(module,key,withArgs(x,args),t->loc);
            if (size==1 && !a->indices[0])
                return withOrigins(result,{ty(K::Hkt,n,args,module,t->loc)});
            return result;
        }
        if (!stack.emplace(module,key).second)
            fail(t->loc,"cyclic type alias " + label(key) + " (declare recursive data with -inductive)");
        auto start=subtractions.size();
        auto firstSet=genericSets.size();
        auto firstCell=genericCells.size();
        auto body = aliasBody(*a);
        stack.erase({module,key});
        Subst subst;
        std::set<std::string> indices,naturals,functions;
        auto findIndex=[&](const Ty& field) {
            if (field->kind==K::Value) indices.insert(field->name);
            // Keep the constraints imposed by an alias body when its formal
            // parameters are replaced. Value indices can also be atoms, but
            // array lengths and arithmetic operands must always be naturals.
            auto natural=[&](const Ty& arg) {
                if (arg->kind==K::Value) naturals.insert(arg->name);
            };
            if (field->kind==K::Calc && field->name!="length") {
                for (auto& arg : field->args) natural(arg);
            } else if (field->kind==K::Vector || field->kind==K::Fin ||
                       field->kind==K::Index || field->kind==K::Nat) {
                natural(field->args[0]);
            } else if (field->kind==K::Name && field->module=="ebi") {
                if (field->name=="array" || field->name=="buffer" ||
                    (field->name=="slice" && field->args.size()==2))
                    natural(field->args[0]);
                if (field->name=="once" && field->args[0]->kind==K::Var)
                    functions.insert(field->args[0]->name);
            }
        };
        visitTypes(body,findIndex);
        for (size_t i=firstCell;i<genericCells.size();++i) visitTypes(genericCells[i],findIndex);
        for (size_t i=start;i<subtractions.size();++i) visitTypes(subtractions[i],findIndex);
        for (size_t i=0; i<size; ++i) {
            auto& param=a->params[i]->name;
            auto& loc=t->args[i]->loc;
            if (functions.contains(param)) requireOnceFunction(args[i],loc);
            if (naturals.contains(param)) subst.emplace(param,naturalIndex(args[i],loc));
            else subst.emplace(param,indices.contains(param) ? indexTerm(args[i]) : args[i]);
        }
        for (size_t i=start;i<subtractions.size();++i)
            subtractions[i]=substitute(subtractions[i],subst);
        for (size_t i=firstSet;i<genericSets.size();++i) {
            genericSets[i]=substitute(genericSets[i],subst);
            checkSetOperation(genericSets[i]);
        }
        auto last=genericCells.size();
        for (size_t i=firstCell;i<last;++i)
            cellArgument(substitute(genericCells[i],subst),t->loc);
        genericCells.erase(genericCells.begin()+firstCell,genericCells.begin()+last);
        auto expanded=applyLayout(module,key,substitute(body,subst),t->loc);
        if (size==1 && !indices.contains(a->params[0]->name))
            return withOrigins(expanded,{ty(K::Hkt,n,args,module,t->loc)});
        return expanded;
    }
public:
    explicit Resolver(Program& program,Function* f=nullptr) : p(program),definition(f) {}
    Ty aliasBody(const Alias& alias) {
        auto previous=typeAlias;
        typeAlias=&alias;
        auto body=resolve(alias.module,alias.body);
        typeAlias=previous;
        return body;
    }
    Ty instantiate(const Ty& head,const Ty& element) {
        // The caller has already resolved the argument. Re-resolving it in
        // the owner's scope could rebind local aliases or lose format data.
        auto ref=ty(K::Name,head->name,{element},head->module,head->loc);
        return named(head->module,ref,{element},false);
    }
    // A union, intersection, layout query, or unused alias parameter may
    // remove a term from the inferred type, never its well-formedness proof.
    Types discarded(const Ty& result) const {
        Types lost;
        for (auto& term : subtractions)
            if (!retained(term,result)) lost.push_back(term);
        return lost;
    }
    Ty resolve(const std::string& module, const Ty& t) {
        if (t->kind==K::Record) return record(module,t);
        if (t->kind==K::Name && t->module=="ebi" &&
            (t->name=="pi" || t->name=="sigma") && t->args.size()==2) {
            auto binder=resolve(module,t->args[0]);
            auto first=subtractions.size();
            auto body=resolve(module,t->args[1]);
            auto scoped=named(module,t,{binder,body});
            // Keep the local binder around each potential discarded term.
            // An alias substitution must neither capture nor replace it,
            // even when a normalization later removes the entire body.
            for (size_t i=first;i<subtractions.size();++i)
                subtractions[i]=withArgs(scoped,{binder,subtractions[i]});
            return scoped;
        }
        Types args;
        for (auto& x : t->args) args.push_back(resolve(module,x));
        switch (t->kind) {
        case K::Name: return named(module,t,args);
        case K::Var: return t->name == "_" ? ty(K::Any) : t;
        case K::Union: return unionOf(std::move(args), t->loc);
        case K::Range:
            if (args.size()!=2 || args[0]->kind!=K::Integer || args[1]->kind!=K::Integer)
                fail(t->loc,"range endpoints must be integers");
            if (*lower(args[0]) > *upper(args[1])) fail(t->loc,"empty integer range");
            return range(lower(args[0]),upper(args[1]));
        default: return withArgs(t,args);
        }
    }
};
} // namespace

Ty applyConstructor(Program& program,const Ty& head,const Ty& element) {
    return Resolver(program).instantiate(head,element);
}

void Program::load(const std::vector<fs::path>& files) {
    loadedFiles.clear();
    std::vector<SourceUnit> queue;
    for (auto& file : files) queue.push_back({file});
    auto locate = [&](const fs::path& dir,const std::string& name) -> fs::path {
        if (fs::is_regular_file(dir/name)) return dir/name;
        for (auto& d : search)
            if (fs::is_regular_file(d/name)) return d/name;
        return {};
    };
    for (size_t i=0; i<queue.size(); ++i) {
        auto [path, embedded, includedBy] = std::move(queue[i]);
        fs::path identity;
        if (!embedded) {
            if (!fs::is_regular_file(path))
                throw Error("input file not found: "+path.string());
            identity = fs::canonical(path);
            // Record every include edge, even if another module already
            // loaded this header or the edge closes an include cycle.
            if (!includedBy.empty()) {
                auto& parent = packages->sources.files.at(includedBy);
                parent.includes.emplace_back(path.filename().string(), identity);
            }
            if (!loadedFiles.insert(identity).second) continue;
            if (path.extension() == ".ebii") {
                loadInterface(*this, path, queue);
                continue;
            }
        }
        bool header = path.extension()==".hrl";
        if (!header && path.extension()!=".ebi") throw Error("expected a .ebi or .hrl file: "+path.string());
        auto text = embedded ? std::move(*embedded) : readFile(path);
        auto m = parse(path.string(),text,header);
        if (embedded && !header && path.stem() != m.name)
            fail(m.loc, "E_INTERFACE: embedded module name differs from " + path.stem().string());
        InterfaceSources::Unit* sourceUnit = nullptr;
        if (packages && (packages->collect || packages->publishing)) {
            auto unit = header ? path.filename().string() : m.name + ".ebi";
            // Imported units have already been deduplicated by flat name
            // and byte identity. Loose headers need their resolved path.
            if (!header || embedded) identity = unit;
            if (packages->collect && !packages->packaged.emplace(unit, identity).second)
                fail(m.loc, "E_INTERFACE: duplicate packaged unit " + unit);
            sourceUnit = &packages->sources.files[identity];
            sourceUnit->bytes = std::move(text);
        }
        auto dir = path.parent_path();
        if (!safeName(m.name) || reservedModule(m.name))
            fail(m.loc,"invalid or reserved module name '"+m.name+"'");
        if (entry.empty() && !header && !embedded) entry = m.name;
        // Imported units are closed over the library contents. Never use
        // their paths or references to discover files on the host.
        for (auto& [loc,include] : m.includes) {
            if (embedded) {
                if (sourceUnit) {
                    auto name = fs::path(include).filename().string();
                    sourceUnit->includes.emplace_back(name, name);
                }
                continue;
            }
            auto h = locate(dir,include);
            if (h.empty() || h.extension()!=".hrl")
                fail(loc,"cannot find .hrl interface "+include);
            queue.push_back({h, {}, sourceUnit ? identity : fs::path{}});
        }
        std::set<std::string> refs;
        for (auto& [_,imp] : m.imports) refs.insert(imp);
        for (auto& impl : m.behaviours) refs.insert(impl.name);
        auto addType = [&](const Ty& t) { if (!t->module.empty()) refs.insert(t->module); };
        for (auto& request : m.specializations)
            for (auto& binding : request.bindings) visitTypes(binding.type,addType);
        for (auto& [_,sig] : m.callbacks) signatureTypes(sig,addType);
        for (auto& [_,a] : m.aliases) visitTypes(a.body,addType);
        for (auto& [_,record] : m.records)
            for (auto& field : record.fields) visitTypes(field.type,addType);
        for (auto& [_,f] : m.functions) {
            if (f.sig) {
                std::set<std::string> constructors;
                signatureTypes(*f.sig,[&](const Ty& t) {
                    addType(t);
                    if (t->kind==K::Hkt) constructors.insert(t->name);
                    if (t->kind==K::Name && t->module=="ebi" && t->name=="app" &&
                        !t->args.empty() && t->args.front()->kind==K::Var)
                        constructors.insert(t->args.front()->name);
                });
                for (auto& [var,constraint] : f.sig->constraints)
                    if (constructors.contains(var) && constraint->kind==K::Name &&
                        constraint->args.empty() && constraint->module.empty())
                        refs.insert(constraint->name);
            }
            walk(f.clauses,[&](const Node& e) {
                if (!e->module.empty() && !e->moduleVariable) refs.insert(e->module);
                if (e->moduleVariable) refs.merge(moduleCandidates(f,e->module));
                if (e->layoutQuery) visitTypes(e->layoutQuery,addType);
            });
        }
        if (!embedded) for (auto& ref : refs) {
            if (ref==m.name || reservedModule(ref) || ref=="erlang" || modules.contains(ref) || !safeName(ref))
                continue;
            auto source = locate(dir,ref+".ebi");
            if (source.empty()) source = locate(dir,ref+".ebii");
            if (!source.empty()) queue.push_back({source});
        }
        if (!header) {
            auto name = m.name;
            if (modules.contains(name)) fail(m.loc,"duplicate module or conflicting interface "+name);
            modules.emplace(name,std::move(m));
        } else {
            auto interface = [&](const std::string& name) -> Module& {
                auto& dst = modules[name];
                if (dst.name.empty()) {
                    dst.name = name;
                    dst.path = path.string();
                    dst.loc = m.loc;
                    dst.header = true;
                }
                if (!dst.header || !safeName(name) || reservedModule(name))
                    fail(m.loc,"conflicting external module "+name);
                return dst;
            };
            if (!m.aliases.empty()) {
                auto& dst = interface(m.name);
                dst.aliases.merge(m.aliases);
                if (!m.aliases.empty()) fail(m.loc,"duplicate external type");
            }
            for (auto& [k,f] : m.functions) {
                if (!interface(f.module).functions.emplace(k,std::move(f)).second)
                    fail(m.loc,"duplicate external signature "+label(k));
            }
        }
    }
    if (entry.empty()) throw Error("no .ebi source file");
}

Ty Program::resolveType(const std::string& module, const Ty& t) {
    return Resolver(*this).resolve(module,t);
}

void Program::resolve() {
    nextValueId = 0;
    for (auto& [_,m] : modules)
        for (auto& [key,a] : m.aliases)
            if (a.inductive) {
                if (m.header) fail(a.loc,"external interfaces cannot introduce inductive types");
                splitConstructors(a);
            }
    prepareBehaviours(*this);
    // A type-level application may refer to a later declaration or module.
    // Validate its result kind only once every signature has been resolved.
    std::vector<std::pair<const Alias*,Ty>> aliasGoals;
    std::vector<std::pair<std::string,Ty>> declarationGoals;
    std::vector<std::pair<const Function*,std::vector<Types>>> signatureGoals;
    for (auto& [name,m] : modules) {
        auto declaration=[&](const std::string& context,const Ty& term) {
            Resolver resolver(*this);
            auto type=resolver.resolve(name,term);
            auto lost=resolver.discarded(type);
            if (m.header && (dependent(type) || !lost.empty()))
                fail(term->loc,"external declarations cannot supply proof evidence");
            for (auto& sub : lost) declarationGoals.emplace_back(context,sub);
            if (dependent(type)) declarationGoals.emplace_back(context,type);
            return type;
        };
        for (auto& [id,record] : m.records) {
            auto type=declaration("record "+name+":#"+id,ty(K::Record,id,{},{},record.loc));
            checkRecordDefaults(record,type);
        }
        for (auto& [k,a] : m.aliases) {
            if (auto builtin=shorthand(k); !builtin.empty())
                std::cerr << a.loc.str() << ": warning: W_TYPE_SHADOW: local type " <<
                    name << ":" << label(k) << " shadows " << builtin << ":" << label(k) << '\n';
            if (!a.inductive) {
                Resolver resolver(*this);
                auto type=resolver.aliasBody(a);
                if (packages && a.exported)
                    packages->publicTypes.emplace(std::pair{name,k},type);
                auto lost=resolver.discarded(type);
                if (m.header && (dependent(type) || !lost.empty()))
                    fail(a.loc,"external types cannot supply proof evidence");
                for (auto& term : lost) aliasGoals.emplace_back(&a,term);
                aliasGoals.emplace_back(&a,type);
                continue;
            }
            for (auto& c : a.constructors) {
                auto context="constructor "+name+":"+c.tag;
                for (auto& t : c.fields) {
                    t = declaration(context,t);
                    validateDependentUnion(t,false,true,context);
                }
                for (size_t i=0; i<c.result.size(); ++i) {
                    auto& t = c.result[i];
                    t = declaration(context,t);
                    if (a.indices[i]) t = indexTerm(t);
                }
            }
        }
        validateLayouts(*this,m);
        std::set<Key> emitted;
        for (auto& [k,f] : m.functions) {
            if (f.derived) expandDerived(*this,f);
            if (!f.sig && (f.exported || f.checkedExport || f.pure()))
                fail(f.loc,"missing -spec for " + f.name());
            if (f.measure!=-1 && !f.pure())
                fail(f.loc,"-decreases requires -total or -proof");
            if (f.sig) {
                auto& sig = *f.sig;
                std::vector<Types> discarded(sig.inputs.size()+1);
                auto resolveOne = [&](Ty& t,size_t slot) {
                    Resolver resolver(*this,m.header ? nullptr : &f);
                    t=resolver.resolve(name,t);
                    auto lost=resolver.discarded(t);
                    discarded[slot].insert(discarded[slot].end(),lost.begin(),lost.end());
                    if (dependent(t) || !lost.empty()) {
                        if (m.header)
                            fail(f.loc,"external signatures cannot supply dependent evidence");
                        hasDependentSignature = true;
                    }
                };
                for (size_t i=0; i<sig.inputs.size(); ++i) resolveOne(sig.inputs[i],i);
                resolveOne(sig.output,sig.inputs.size());
                collectKinds(*this,m,sig);
                for (auto& [var,c] : sig.constraints) {
                    if (!usageConstraint(c)) {
                        resolveOne(c,sig.inputs.size());
                        continue;
                    }
                    if (m.header)
                        fail(c->loc,"E_UNTRUSTED_INTERFACE: external signatures cannot certify usage constraints");
                    bool used=false;
                    auto uses=[&](const Ty& t) { used |= t->kind==K::Var && t->name==var; };
                    for (auto& input : sig.inputs) visitTypes(input,uses);
                    visitTypes(sig.output,uses);
                    if (!used) fail(c->loc,"E_USAGE: unbound type variable "+var+" in usage constraint");
                }
                if (f.mode==Mode::Proof && sig.output->kind!=K::Predicate &&
                    sig.output->kind!=K::App)
                    fail(f.loc,"-proof requires a proposition as its result");
                if (f.mode!=Mode::Proof && sig.output->kind==K::Predicate)
                    fail(f.loc,"proof results require -proof");
                if (!f.pure() && (ghost(sig.output) || std::ranges::any_of(sig.inputs,ghost)))
                    fail(f.loc,"only verified functions may use erased parameters or return types");
                auto dependency=[&](const Ty& x) {
                    if (x->kind == K::App)
                        f.calls.insert(lookup(x->module,{x->name,static_cast<int>(x->args.size())}));
                };
                signatureTypes(sig,dependency);
                for (auto& terms : discarded)
                    for (auto& term : terms) visitTypes(term,dependency);
                signatureGoals.emplace_back(&f,std::move(discarded));
            }
            if (!f.erased() && !emitted.insert(f.runtimeKey()).second)
                fail(f.loc,"arity collision after erasure: "+label(f.runtimeKey()));
            walk(f.clauses,[&](const Node& e) {
                e->valueId = ++nextValueId;
                if (e->sourceConstraint) e->sourceConstraint=resolveType(name,e->sourceConstraint);
                if (e->layoutQuery) {
                    auto subject=resolveType(name,e->layoutQuery->args[0]);
                    e->text=queryLayout(*this,m,e->layoutQuery,subject,false)->name;
                }
                if (e->op!=Op::Call && e->op!=Op::Ref) return;
                if (e->moduleVariable) {
                    resolveOperation(*this,f,e);
                    return;
                }
                int arity = e->op==Op::Ref ? std::stoi(e->args[0]->text) : static_cast<int>(e->args.size());
                Key call{e->text,arity};
                if (e->module.empty() && m.imports.contains(call))
                    e->module = m.imports.at(call);
                auto target = lookup(e->module.empty()?name:e->module,call);
                if (!target && (e->module.empty() || e->module=="erlang") &&
                    e->text=="apply" && (arity==2 || arity==3))
                    fail(e->loc,"E_CHECKED_ENTRY: dynamic apply lacks a checked call target");
                if (!target) return; // checked against the intrinsic signatures later
                if (!e->module.empty() && !target->exported && !target->checkedExport)
                    fail(e->loc,"function is private: "+target->name());
                // Checked references are legal inside this batch. Callback
                // flow checks every escape to an unchecked consumer.
                if (e->op!=Op::Ref && f.pure() && !target->pure())
                    fail(e->loc,"verified function cannot call ordinary or external "+target->name());
                if (!f.pure() && target->erased() && target->mode!=Mode::Proof)
                    fail(e->loc,"erased function "+target->name()+" cannot be used at runtime");
                e->target = target;
                f.calls.insert(target);
            });
            validateTupleDeclaration(f);
        }
    }
    for (auto& [alias,term] : aliasGoals) registerAlias(*alias,term);
    for (auto& [context,term] : declarationGoals) registerDeclaration(context,term);
    for (auto& [f,discarded] : signatureGoals) registerSignature(*f,discarded);
    validateBehaviours(*this);
    // Callees precede their users. A back edge requires explicit signatures
    // for every function in the recursive group, including private functions.
    std::map<Function*,int> state;
    std::vector<Function*> active;
    std::function<void(Function*)> visit = [&](Function* f) {
        if (state[f]==2) return;
        if (state[f]==1) {
            for (auto it=std::ranges::find(active,f); it!=active.end(); ++it)
                if (!(*it)->sig) fail((*it)->loc,"recursive function needs -spec: "+(*it)->name());
            return;
        }
        state[f]=1;
        active.push_back(f);
        std::vector<Function*> deps(f->calls.begin(),f->calls.end());
        std::ranges::sort(deps,{},&Function::name);
        for (auto target : deps) visit(target);
        active.pop_back();
        state[f]=2;
        if (!f->external) order.push_back(f);
    };
    for (auto& [_,m] : modules)
        for (auto& [key,f] : m.functions) visit(&f);
}

// Reduce closed applications of type families without evaluating effects.
// This is a convenience for local inference. Rocq rechecks the definitions.
Ty Program::reduce(const Ty& t) {
    if (!t) return {};
    Types args;
    for (auto& a : t->args) args.push_back(reduce(a));
    if (t->kind == K::Calc) return calc(t->name,args);
    if (t->kind != K::App) return withArgs(t,args);
    auto f = lookup(t->module,{t->name,static_cast<int>(args.size())});
    if (!f || !f->sig || f->sig->output->kind != K::Universe)
        return withArgs(t,args);
    for (auto& c : f->clauses) {
        bool matches = true;
        for (size_t i=0; i<args.size(); ++i) {
            auto& pat = c.patterns[i];
            if (pat->op==Op::Var) continue;
            if ((args[i]->kind!=K::Literal && args[i]->kind!=K::Integer) ||
                (pat->op!=Op::Atom && pat->op!=Op::Int))
                return withArgs(t,args);
            if (pat->text!=args[i]->name) matches=false;
        }
        if (!matches) continue;
        if (!c.guards.empty() || c.body.size()!=1) break;
        auto& x = c.body.front();
        if (x->op==Op::Call && x->module=="ebi" && x->args.empty())
            return resolveType(f->module,ty(K::Name,x->text,{},"ebi",x->loc));
        break;
    }
    return withArgs(t,args);
}

std::string Program::dump() const {
    std::ostringstream out;
    out << dumpInterfaces(*this) << dumpLayouts(*this);
    for (auto& [_,m] : modules)
        for (auto& [pos,b] : m.typeBindings) {
            out << "type " << b.use.str() << " " << b.spelling << " -> " << b.module << ":"
                << label(b.key);
            if (b.declaration) out << " at " << b.declaration->str();
            out << '\n';
        }
    for (auto f : order) {
        auto& sig = *f->sig;
        out << (f->mode==Mode::Proof?"proof ":f->pure()?"total ":"runtime ") << f->name()
            << " (" << display(sig.inputs) << ") -> " << show(sig.output);
        if (f->erased()) out << " [erased]";
        out << '\n';
        if (f->sourceSig)
            out << "  source (" << display(f->sourceSig->inputs) << ") -> "
                << show(f->sourceSig->output) << '\n';
        out << "  entry " << (f->checkedExport ? "export_ebi" : f->exported ? "export" : "private") << '\n';
        if (f->derived)
            out << "  derived " << f->derived->operation << " for " << f->derived->alias
                << "/0 format EBI/1 at " << f->derived->declaration.str() << '\n';
        for (auto& [name, locs] : f->explicitRequirements) {
            out << "  declared " << name;
            for (auto& at : locs) out << " " << at.str();
            out << '\n';
        }
        for (auto& [name, locs] : f->requirements) {
            out << "  requires " << name;
            for (auto& at : locs) out << " " << at.str();
            out << '\n';
        }
        out << dumpContract(*f);
        out << dumpGenerics(*f);
        out << dumpSpecialization(*this, *f);
        out << dumpGenericUsage(*f);
        out << dumpCallbacks(*f);
        out << dumpEffects(*f);
        walk(f->clauses,[&](const Node& x){
            out << "  " << x->loc.str() << " " << (x->module.empty()?"":x->module+":")
                << x->text;
            if (x->binding) out << "#" << x->binding;
            out << " value=" << x->valueId;
            if (x->recordField) {
                auto& field = *x->recordField;
                out << (x->op == Op::Block ? " update=#" : " field=#") << field.record << "."
                    << field.field << " slot=" << field.slot;
            }
            if (!x->versionOf.empty() && x->args[1]->recordField)
                out << " version-of=" << x->versionOf;
            for (auto& merge : x->merges) {
                out << " merge #" << merge.binding << " [";
                for (auto& [branch, id] : merge.inputs) out << " clause" << branch << "=#" << id;
                out << " ]";
            }
            if (x->stack) out << " stack@" << x->stack->str();
            if (x->origin) {
                auto& o = *x->origin;
                out << " external=value" << o.valueId << "@" << o.source.str();
                if (!o.path.empty()) out << "." << join(o.path, ".");
                out << " hint=" << show(o.hint);
            }
            if (x->target) out << " -> " << x->target->name();
            if (x->preserveEvaluation) out << " [evaluate before erasure]";
            out << " :: " << show(x->type) << (x->erased?" [erased]":"") << '\n';
        });
    }
    for (auto& o : obligations) out << "  " << o.describe() << '\n';
    out << "normalization-cache " << (normalizationCache ? "on" : "off")
        << " hits=" << normalizationHits << " misses=" << normalizationMisses << '\n';
    return out.str();
}
} // namespace ebi
