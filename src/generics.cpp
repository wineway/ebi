#include "ebi/generics.hpp"
#include "ebi/checker.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/heap.hpp"
#include "ebi/layout.hpp"
#include "permissions.hpp"
#include "ebi/specialize.hpp"

#include <algorithm>
#include <sstream>

namespace ebi {
namespace {
using Visit = std::function<void(const Ty&)>;

void inspect(const Ty& t, const Visit& visit) {
    visit(t);
    for (auto& child : t->args)
        inspect(child, visit);
}

void inspect(const Signature& sig, const Visit& visit) {
    for (auto& type : sig.inputs)
        inspect(type, visit);
    inspect(sig.output, visit);
}

std::string constructorName(const Ty& head) {
    return head->module.empty() ? head->name : head->module + ":" + head->name + "/1";
}

struct ConstructorSubstitution {
    Program& program;
    const Subst& heads;
    std::map<const Type*, Ty> cache;

    Ty apply(const Ty& t) {
        if (heads.empty() || (t->args.empty() && !t->origins))
            return t;
        if (auto it = cache.find(t.get()); it != cache.end())
            return it->second;
        Types args;
        for (auto& child : t->args)
            args.push_back(apply(child));
        auto it = heads.find(t->name);
        Ty result;
        if (t->kind == K::Hkt && t->module.empty() && it != heads.end()) {
            auto& head = it->second;
            if (head->kind == K::Var)
                return head; // An opaque result in declaredCallType, never a selected constructor.
            result = head->module.empty() ? ty(K::Hkt, head->name, args, {}, t->loc)
                                          : applyConstructor(program, head, args.at(0));
        } else {
            result = withArgs(t, std::move(args));
        }
        if (t->origins)
            result = withOrigins(result, t->origins.map([&](const Ty& app) {
                return constructorApplication(apply(app));
            }));
        cache.emplace(t.get(), result);
        return result;
    }
};

Ty instantiateType(Program& program, const Ty& t, const Subst& heads) {
    return ConstructorSubstitution{program, heads}.apply(t);
}

Signature instantiateSignature(Program& p, Signature sig, const Subst& heads) {
    ConstructorSubstitution substitution{p, heads};
    for (auto& t : sig.inputs)
        t = substitution.apply(t);
    sig.output = substitution.apply(sig.output);
    for (auto& [_, bound] : sig.constraints)
        bound = substitution.apply(bound);
    sig.interfaces.clear();
    sig.constructors.clear();
    return sig;
}

Ty parameter(const Ty& t, bool owning) {
    return owning ? ty(K::Name, "unique", {t}, "ebi", t->loc) : t;
}

// The two standard superinterfaces may also be supplied as source modules.
// In their absence use the language signatures, with no runtime module.
Module standardInterface(const std::string& name, bool owning = false,
                         const std::string& constructor = "M", bool singleUse = false) {
    Module m;
    m.name = name;
    m.loc = {"<" + name + ">"};
    m.kinds.emplace(constructor, m.loc);
    auto a = ty(K::Var, "A"), b = ty(K::Var, "B");
    auto f = function({parameter(a, owning)}, b);
    if (singleUse)
        f = ty(K::Name, "once", {f}, "ebi", m.loc);
    auto wrap = [&](const Ty& t) {
        return ty(K::Hkt, constructor, {t});
    };
    auto argument = parameter(wrap(a), owning);
    if (name == "functor") {
        m.callbacks.emplace(Key{"map", 2}, Signature{m.loc, {f, argument}, wrap(b)});
    } else {
        m.callbacks.emplace(Key{"pure", 1}, Signature{m.loc, {parameter(a, owning)}, wrap(a)});
        m.callbacks.emplace(Key{"ap", 2},
                            Signature{m.loc, {parameter(wrap(f), owning), argument}, wrap(b)});
    }
    return m;
}

void deriveOperations(Module& m, bool owningApplicative) {
    const auto explicitCount = m.behaviours.size();
    for (size_t i = 0; i < explicitCount; ++i) {
        auto impl = m.behaviours[i];
        if (!impl.constructor || impl.constructor->second != 1 ||
            !m.aliases.contains(*impl.constructor))
            continue;
        bool monad = impl.name == "monad";
        if (!monad && impl.name != "applicative")
            continue;
        auto& loc = impl.loc;
        auto addInterface = [&](std::string name) {
            for (auto& other : m.behaviours)
                if (other.name == name && other.constructor == impl.constructor)
                    fail(other.loc, "E_BEHAVIOUR_CONFLICT: " + name + " is already derived from " +
                                        impl.name + " at " + loc.str());
            m.behaviours.push_back({loc, std::move(name), impl.constructor, true});
        };
        if (monad)
            addInterface("applicative");
        addInterface("functor");
        auto a = ty(K::Var, "A", {}, {}, loc), b = ty(K::Var, "B", {}, {}, loc);
        bool owning = !monad && owningApplicative;
        auto fn = function({parameter(a, owning)}, b);
        auto wrap = [&](const Ty& t) {
            return ty(K::Name, impl.constructor->first, {t}, m.name, loc);
        };
        auto var = [&](std::string id) {
            return node(Op::Var, loc, std::move(id));
        };
        auto call = [&](std::string name, Nodes args) {
            return node(Op::Call, loc, std::move(name), std::move(args));
        };
        auto lambda = [&](std::string arg, const Node& body) {
            auto result = node(Op::Lambda, loc);
            result->clauses.push_back({loc, {var(std::move(arg))}, {}, {body}});
            return result;
        };
        auto define = [&](const std::string& name, const Ty& first, const Node& body) {
            Key key{name, 2};
            auto [it, inserted] = m.functions.try_emplace(key);
            if (!inserted)
                fail(it->second.loc, "E_BEHAVIOUR_CONFLICT: " + label(key) +
                                         " conflicts with the implementation derived at " +
                                         loc.str());
            auto& f = it->second;
            f.key = key;
            f.module = m.name;
            f.loc = loc;
            f.checkedExport = true;
            f.sig = Signature{loc, {first, parameter(wrap(a), owning)}, wrap(b)};
            f.sourceSig = f.sig;
            f.clauses.push_back({loc, {var("F"), var("X")}, {}, {body}});
        };
        if (monad) {
            auto mapped = node(Op::Apply, loc, {}, {var("F"), var("V")});
            auto wrapValue = lambda("V", call("pure", {mapped}));
            define("map", fn, call("bind", {var("X"), wrapValue}));
            auto applyValue = lambda("G", call("map", {var("G"), var("X")}));
            define("ap", wrap(fn), call("bind", {var("F"), applyValue}));
        } else {
            define("map", fn, call("ap", {call("pure", {var("F")}), var("X")}));
        }
    }
}

const Module& interface(const Program& p, const std::string& name, const Loc& loc) {
    auto it = p.modules.find(name);
    if (it == p.modules.end()) {
        static const auto functor = standardInterface("functor");
        static const auto applicative = standardInterface("applicative");
        if (name == "functor")
            return functor;
        if (name == "applicative")
            return applicative;
    }
    if (it == p.modules.end() || it->second.header || it->second.kinds.size() != 1 ||
        it->second.callbacks.empty())
        fail(loc, "E_BEHAVIOUR: expected an interface with one -kind and callbacks for " + name);
    return it->second;
}

void requireUnary(const Ty& t, const Loc& declaration) {
    if (t->args.size() != 1)
        fail(t->loc, "E_KIND: " + t->name + " expects kind Type -> Type at " + declaration.str() +
                         ", got " + std::to_string(t->args.size()) + " arguments");
    auto& arg = t->args.front();
    if (arg->kind == K::Value || arg->kind == K::Calc || arg->kind == K::Prop ||
        arg->kind == K::Predicate || arg->kind == K::Level)
        fail(t->loc, "E_KIND: expected Type as the argument of " + t->name + " declared at " +
                         declaration.str() + ", got " + show(arg));
}

// Callback variables are quantified independently. Preserve their equality
// pattern while permitting the implementation to choose different spellings.
bool signaturesAgree(const Signature& expected, const Signature& actual) {
    if (expected.inputs.size() != actual.inputs.size() ||
        expected.constraints.size() != actual.constraints.size())
        return false;
    std::map<std::string, std::string> names;
    std::set<std::string> used;
    std::function<bool(const Ty&, const Ty&)> same = [&](const Ty& a, const Ty& b) {
        if (a->kind != b->kind || a->args.size() != b->args.size())
            return false;
        if (a->origins.selected && b->origins.selected &&
            (a->origins.selected->name != b->origins.selected->name ||
             a->origins.selected->module != b->origins.selected->module))
            return false;
        if (a->kind == K::Var || a->kind == K::Value) {
            auto [it, inserted] = names.emplace(a->name, b->name);
            return inserted ? used.insert(b->name).second : it->second == b->name;
        }
        if (a->name != b->name || a->module != b->module)
            return false;
        for (size_t i = 0; i < a->args.size(); ++i)
            if (!same(a->args[i], b->args[i]))
                return false;
        return true;
    };
    for (size_t i = 0; i < expected.inputs.size(); ++i)
        if (!same(expected.inputs[i], actual.inputs[i]))
            return false;
    if (!same(expected.output, actual.output))
        return false;
    for (auto& [variable, bound] : expected.constraints) {
        if (!names.contains(variable))
            return false;
        auto it = actual.constraints.find(names.at(variable));
        if (it == actual.constraints.end() || !same(bound, it->second))
            return false;
    }
    return true;
}

enum class Category { Type, Index, Proposition, Any };

std::string describe(Category c) {
    switch (c) {
    case Category::Type:
        return "Type";
    case Category::Index:
        return "a value index";
    case Category::Proposition:
        return "Prop";
    case Category::Any:
        return "an application";
    }
    return "";
}

// Verification cannot repair a category error. Once all forward signatures
// have resolved, distinguish a type family from an index computation before
// reducing even a closed application or asking Rocq to check it.
using CheckedApplications = std::set<std::pair<const Type*, Category>>;
void validateApplications(Program& p, const Ty& t, Category expected,
                          CheckedApplications& checked) {
    if (!checked.emplace(t.get(), expected).second)
        return;
    if (t->origins.selected)
        validateApplications(p, t->origins.selected, Category::Type, checked);
    for (auto& app : t->origins.possible)
        validateApplications(p, app, Category::Type, checked);
    if (t->kind == K::App) {
        auto target = p.lookup(t->module, {t->name, static_cast<int>(t->args.size())});
        if (!target || !target->sig)
            fail(t->loc, "E_APP_TARGET: unresolved function " + t->module + ":" + t->name);
        auto& sig = *target->sig;
        auto out = sig.output->kind == K::Universe ? Category::Type
                   : sig.output->kind == K::Prop || target->mode == Mode::Proof
                       ? Category::Proposition
                       : Category::Index;
        if (expected != Category::Any && out != expected)
            fail(t->loc, "E_APP_RESULT: expected " + describe(expected) + ", got " + describe(out) +
                             " from " + target->name() + " declared at " + sig.loc.str());
        for (size_t i = 0; i < t->args.size(); ++i) {
            auto param = sig.inputs.at(i);
            if (param->kind == K::Val)
                param = param->args.at(1);
            auto needed = param->kind == K::Universe ? Category::Type
                          : param->kind == K::Prop || param->kind == K::Predicate
                              ? Category::Proposition
                              : Category::Index;
            auto& x = t->args.at(i);
            auto k = x->kind;
            if (k != K::App) {
                bool value = k == K::Value || k == K::Calc || k == K::Literal || k == K::Integer;
                bool type = k != K::Value && k != K::Calc && k != K::Predicate && k != K::Level;
                bool valid = needed == Category::Index  ? value
                             : needed == Category::Type ? type
                                                        : k == K::Predicate;
                if (valid && needed == Category::Index && (k == K::Literal || k == K::Integer) &&
                    param->kind != K::Var && !subtype(x, base(param)))
                    valid = false;
                if (!valid)
                    fail(x->loc, "E_APP_ARGUMENT: argument " + std::to_string(i + 1) + " of " +
                                     target->name() + " declared at " + sig.loc.str() +
                                     " expects " + describe(needed) + " (" + show(param) +
                                     "), got " + show(x));
            }
            validateApplications(p, x, needed, checked);
        }
        return;
    }
    for (size_t i = 0; i < t->args.size(); ++i) {
        auto child = Category::Type;
        if (t->kind == K::Calc || (!i && (t->kind == K::Nat || t->kind == K::Index ||
                                          t->kind == K::Fin || t->kind == K::Vector ||
                                          (t->kind == K::Name && t->module == "ebi" &&
                                           (t->name == "buffer" || t->name == "array" ||
                                            (t->name == "slice" && t->args.size() == 2))))))
            child = Category::Index;
        if (t->kind == K::Predicate)
            child = Category::Any;
        if (t->kind == K::Adt)
            if (auto a = p.alias(t); a && i < a->indices.size() && a->indices[i])
                child = Category::Index;
        validateApplications(p, t->args[i], child, checked);
    }
}

void validateApplications(Program& p, const Signature& sig, bool proof) {
    CheckedApplications checked;
    for (auto& t : sig.inputs)
        validateApplications(p, t, Category::Type, checked);
    validateApplications(p, sig.output, proof ? Category::Proposition : Category::Type, checked);
    for (auto& [_, bound] : sig.constraints)
        validateApplications(p, bound, Category::Type, checked);
}

using OnceObligations = std::map<Function*, std::set<size_t>>;
void checkImplementation(Program& p, const Module& m, const Behaviour& impl,
                         OnceObligations& obligations) {
    auto it = p.modules.find(impl.name);
    if (!impl.constructor && it == p.modules.end())
        return; // an external behaviour without a local interface
    static const auto owningFunctor = standardInterface("functor", true);
    bool inherited = impl.derived && impl.name == "functor" && it == p.modules.end() &&
                     owningApplicative(p);
    auto& iface = inherited ? owningFunctor
                  : impl.constructor ? interface(p, impl.name, impl.loc)
                                     : it->second;
    Subst heads;
    if (impl.constructor) {
        auto& key = *impl.constructor;
        if (key.second != 1)
            fail(impl.loc, "E_KIND: " + impl.name + " requires a Type -> Type constructor, got " +
                               label(key));
        if (!m.aliases.contains(key))
            fail(impl.loc, "E_BEHAVIOUR: " + label(key) + " must be declared in " + m.name);
        auto& decl = m.aliases.at(key);
        auto head = ty(K::Hkt, key.first, {}, m.name, decl.loc);
        if (!applyConstructor(p, head, ty(K::Var, "$Element"))->origins.selected)
            fail(impl.loc, "E_KIND: expected Type -> Type for " + label(key) + " declared at " +
                               decl.loc.str() + ", got a value-indexed constructor");
        heads.emplace(iface.kinds.begin()->first, head);
    } else if (!iface.kinds.empty()) {
        fail(impl.loc, "E_KIND: " + impl.name + " requires a Type -> Type constructor");
    }
    for (auto& [key, callback] : iface.callbacks) {
        auto f = p.lookup(m.name, key);
        if (!f || !f->sig || f->external || f->erased() || (!f->exported && !f->checkedExport))
            fail(impl.loc,
                 "E_BEHAVIOUR_CALLBACK: missing implementation with an exported -spec for " +
                     label(key) + " declared at " + callback.loc.str());
        auto expected = instantiateSignature(p, callback, heads);
        auto offered = *f->sig;
        // A Behaviour's call bound is an obligation on the implementation.
        // Preserve the implementation's complete callable type (including
        // its parameter modes) when comparing an omitted outer once.
        for (size_t i = 0; i < expected.inputs.size() && i < offered.inputs.size(); ++i) {
            auto& want = expected.inputs[i];
            auto& got = offered.inputs[i];
            if (want->kind == K::Name && want->module == "ebi" && want->name == "once" &&
                got->kind == K::Fun) {
                got = withArgs(want, {got});
                obligations[f].insert(i);
            }
        }
        if (!signaturesAgree(expected, offered))
            fail(f->sig->loc, "E_BEHAVIOUR_TYPE: " + f->name() + " does not implement " +
                                  impl.name + ":" + label(key) + " at " + callback.loc.str() +
                                  ", expected (" + display(expected.inputs) + ") -> " +
                                  show(expected.output) + ", got (" + display(f->sig->inputs) +
                                  ") -> " + show(f->sig->output));
    }
}
} // namespace

void requireMonadFail(Program& p, const Ty& head, const Loc& loc, const std::string& missing) {
    auto f = p.lookup(head->module, {"fail", 1});
    Signature expected{loc, {ty(K::Atom)}, applyConstructor(p, head, ty(K::Var, "$Failure"))};
    if (!f || !f->sig || f->external || f->erased() || (!f->exported && !f->checkedExport) ||
        !f->sig->output->origins.selected || !signaturesAgree(expected, *f->sig))
        fail(loc, "E_MONAD_FAIL: " + missing + ", " + constructorName(head) +
                      " requires a checked fail(atom()) -> M(A)");
}

bool monadInterface(std::string_view name) {
    return name == "monad" || name == "monad_fail";
}

bool registeredMonad(const Program& program, const Ty& application) {
    if (!application || application->kind != K::Hkt || application->args.size() != 1 ||
        application->module.empty())
        return false;
    auto owner = program.modules.find(application->module);
    return owner != program.modules.end() &&
           std::ranges::any_of(owner->second.behaviours, [&](const Behaviour& b) {
               return monadInterface(b.name) && b.constructor == Key{application->name, 1};
           });
}

bool owningApplicative(const Program& program) {
    auto source = program.modules.find("applicative");
    if (source == program.modules.end() || source->second.header || source->second.kinds.size() != 1)
        return false;
    auto& m = source->second;
    // A once bound may additionally limit invocation. It never supplies
    // ownership of the argument or of the surrounding aggregate.
    for (bool singleUse : {false, true}) {
        auto expected = standardInterface("applicative", true, m.kinds.begin()->first, singleUse);
        if (std::ranges::all_of(expected.callbacks, [&](const auto& operation) {
                auto it = m.callbacks.find(operation.first);
                return it != m.callbacks.end() && signaturesAgree(operation.second, it->second);
            }))
            return true;
    }
    return false;
}

void collectKinds(Program& p, Module& m, Signature& sig) {
    inspect(sig, [&](const Ty& t) {
        if (t->kind != K::Hkt)
            return;
        auto loc = m.kinds.contains(t->name) ? m.kinds.at(t->name) : t->loc;
        auto it = sig.constructors.try_emplace(t->name, loc).first;
        requireUnary(t, it->second);
    });
    if (!sig.constructors.empty() || contains(sig.output, K::App) ||
        std::ranges::any_of(sig.inputs, [](const Ty& t) { return contains(t, K::App); })) {
        std::map<std::string, Ty> bindings;
        for (auto& [name, loc] : sig.constructors)
            bindings.emplace(name, ty(K::Hkt, name, {}, {}, loc));
        auto kind = [](K k) {
            return k == K::Hkt ? "Type -> Type" : k == K::Var ? "Type" : "value index";
        };
        std::function<void(const Ty&)> check = [&](const Ty& t) {
            if (t->kind == K::Pi || t->kind == K::Sigma) {
                auto& binder = t->args.at(0);
                auto& v = binder->args.at(0);
                if (binder->kind == K::Val)
                    check(binder->args.at(1));
                if (v->kind == K::Var || v->kind == K::Value) {
                    auto outer = bindings.extract(v->name);
                    bindings.emplace(v->name, v);
                    check(t->args.at(1));
                    bindings.erase(v->name);
                    if (outer)
                        bindings.insert(std::move(outer));
                    return;
                }
            }
            if (t->kind == K::Var || t->kind == K::Value || t->kind == K::Hkt) {
                auto [it, inserted] = bindings.emplace(t->name, t);
                if (!inserted && it->second->kind != t->kind)
                    fail(t->loc, "E_KIND: " + t->name + " used as " + kind(t->kind) +
                                     " but declared " + kind(it->second->kind) + " at " +
                                     it->second->loc.str());
            }
            for (auto& arg : t->args)
                check(arg);
        };
        for (auto& t : sig.inputs)
            check(t);
        check(sig.output);
    }
    for (auto it = sig.constraints.begin(); it != sig.constraints.end();) {
        auto& [var, bound] = *it;
        if (!sig.constructors.contains(var)) {
            if (bound->kind == K::Name && bound->args.empty() && bound->module.empty() &&
                !m.aliases.contains({bound->name, 0}) &&
                (bound->name == "functor" || bound->name == "applicative" ||
                 bound->name == "monad" ||
                 (p.modules.contains(bound->name) && !p.modules.at(bound->name).kinds.empty())))
                fail(bound->loc, "E_KIND: " + bound->name + " requires " + var +
                                     " to have kind Type -> Type, got Type at " + sig.loc.str());
            ++it;
            continue;
        }
        if (bound->kind != K::Name || !bound->module.empty() || !bound->args.empty())
            fail(bound->loc, "E_KIND: " + var + " requires a unary Behaviour constraint");
        interface(p, bound->name, bound->loc);
        sig.interfaces.emplace(var, bound->name);
        it = sig.constraints.erase(it);
    }
    if (m.header && !sig.constructors.empty())
        fail(sig.loc, "E_UNTRUSTED_INTERFACE: an external signature cannot certify a constructor");
}

void prepareBehaviours(Program& p) {
    for (auto& [_, m] : p.modules) {
        for (auto& [key, sig] : m.callbacks) {
            for (auto& t : sig.inputs)
                t = p.resolveType(m.name, t);
            sig.output = p.resolveType(m.name, sig.output);
            collectKinds(p, m, sig);
            inspect(sig, [&](const Ty& t) {
                if ((t->kind == K::Var || t->kind == K::Value) && m.kinds.contains(t->name))
                    fail(t->loc, "E_KIND: unapplied " + t->name + " of kind Type -> Type at " +
                                     m.kinds.at(t->name).str());
            });
            for (auto& [_, bound] : sig.constraints)
                if (!usageConstraint(bound))
                    bound = p.resolveType(m.name, bound);
            for (auto& [var, loc] : sig.constructors)
                if (!m.kinds.contains(var))
                    fail(loc, "E_KIND: callback " + label(key) + " uses undeclared constructor " +
                                  var + " of kind Type -> Type");
        }
    }
    // Resolve every interface before deriving map, independent of module order.
    bool owning = owningApplicative(p);
    for (auto& [_, m] : p.modules)
        deriveOperations(m, owning);
}

// A value receiver can have a finite set of ordinary module names. Discover
// dependencies for loading and ordering only. The actual binding is verified
// in the local branch environment, never inferred from these candidate names.
std::set<std::string> moduleCandidates(const Function& f, const std::string& receiver) {
    std::set<std::string> names;
    auto isReceiver = [&](const Node& e) {
        return e->op == Op::Var && e->text == receiver;
    };
    if (f.sig)
        for (auto& c : f.clauses)
            for (size_t i = 0; i < c.patterns.size(); ++i) {
                if (!isReceiver(c.patterns[i]))
                    continue;
                auto& t = f.sig->inputs.at(i);
                if (t->kind == K::Literal)
                    names.insert(t->name);
                if (t->kind == K::Union)
                    for (auto& choice : t->args)
                        if (choice->kind == K::Literal)
                            names.insert(choice->name);
            }
    walk(f.clauses, [&](const Node& x) {
        if (x->op != Op::Match && !(x->op == Op::BinaryOp && x->text == "=:="))
            return;
        for (size_t i = 0; i < 2; ++i)
            if (isReceiver(x->args[i]) && x->args[1 - i]->op == Op::Atom)
                names.insert(x->args[1 - i]->text);
    });
    return names;
}

void resolveOperation(Program& p, Function& f, const Node& e) {
    auto& variable = e->module;
    if (!f.sig || !f.sig->constructors.contains(variable)) {
        Key key{e->text, static_cast<int>(e->args.size())};
        for (auto& module : moduleCandidates(f, variable))
            if (auto target = p.lookup(module, key); target && target->exported)
                f.calls.insert(target);
        return;
    }
    if (!f.sig->interfaces.contains(variable))
        fail(e->loc, "E_BEHAVIOUR: missing constraint for " + variable + ":" + e->text);
    auto& iface = interface(p, f.sig->interfaces.at(variable), e->loc);
    Key key{e->text, static_cast<int>(e->args.size())};
    auto it = iface.callbacks.find(key);
    if (it == iface.callbacks.end())
        fail(e->loc, "E_BEHAVIOUR_CALLBACK: " + iface.name + " has no callback " + label(key));
    auto head = ty(K::Hkt, variable, {}, {}, f.sig->constructors.at(variable));
    e->abstractCall = std::make_shared<const Signature>(
        instantiateSignature(p, it->second, {{iface.kinds.begin()->first, head}}));
}

void validateBehaviours(Program& p) {
    OnceObligations obligations;
    for (auto& [_, m] : p.modules) {
        std::map<std::pair<std::string, Key>, Loc> seen;
        for (auto& impl : m.behaviours) {
            auto identity = std::pair{impl.name, impl.constructor.value_or(Key{})};
            auto it = seen.emplace(identity, impl.loc);
            if (!it.second)
                fail(impl.loc, "E_BEHAVIOUR_CONFLICT: duplicate implementation of " + impl.name +
                                   " first declared at " + it.first->second.str());
            checkImplementation(p, m, impl, obligations);
        }
        for (auto& [_, sig] : m.callbacks)
            validateApplications(p, sig, false);
        for (auto& [_, f] : m.functions) {
            if (!f.sig)
                continue;
            validateApplications(p, *f.sig, f.mode == Mode::Proof);
            if (!f.sig->interfaces.empty() && f.exported)
                fail(f.sig->loc, "E_CHECKED_ENTRY: unresolved static dispatch in " + f.name() +
                                     " requires -export_ebi or a concrete wrapper");
        }
    }
    // Check each body even when no client selected it. The callback
    // analysis computes uses from the clauses, never from this promise.
    for (auto& [f, slots] : obligations)
        for (auto i : slots) {
            auto& input = f->sig->inputs.at(i);
            input = ty(K::Name, "once", {input}, "ebi", input->loc);
        }
}

std::string dumpGenerics(const Function& f) {
    std::ostringstream out;
    for (auto& [name, loc] : f.sig->constructors) {
        out << "  kind " << name << " :: Type -> Type at " << loc.str();
        if (f.sig->interfaces.contains(name))
            out << " requires " << f.sig->interfaces.at(name);
        out << '\n';
    }
    if (f.instanceOf) {
        out << "  instance " << f.instanceOf->name();
        for (auto& [name, head] : f.constructorBindings)
            out << " " << name << "=" << constructorName(head);
        out << '\n';
    }
    return out.str();
}

void sortInstances(Program& p) {
    // Direct tuple expansion may also introduce new pure/ap dependencies.
    std::set<Function*> seen;
    std::vector<Function*> ordered;
    std::function<void(Function*)> visit = [&](Function* f) {
        if (!seen.insert(f).second || f->external)
            return;
        // Rebinding one call replaces its edge in the dependency set.
        // Another call in the same body may still use the general length
        // signature. Restore those edges before ordering proof definitions.
        if (std::ranges::any_of(f->calls, [&](const Function* target) {
                return target->instanceOf && lengthTemplate(p, *target);
            }))
            walk(f->clauses, [&](const Node& e) {
                if (e->target && lengthTemplate(p, *e->target))
                    f->calls.insert(e->target);
            });
        std::vector<Function*> deps(f->calls.begin(), f->calls.end());
        std::ranges::sort(deps, {}, &Function::name);
        for (auto dep : deps)
            visit(dep);
        ordered.push_back(f);
    };
    for (auto f : p.order)
        visit(f);
    p.order = std::move(ordered);
}

namespace {
// Constructor selection is separate from structural unification. Only a named
// application is evidence for a constructor, even if two aliases expand to
// identical runtime terms. This pass does not evaluate any arguments.
struct Selector {
    const Env& env;
    Subst heads;
    std::map<std::string, Loc> sites;

    void type(const Ty& formal, const Ty& actual, const Loc& loc) {
        if (!formal || !actual)
            return;
        if (formal->kind == K::Hkt) {
            if (!actual->origins.possible.empty()) {
                if (actual->origins.possible.size() == 1)
                    return;
                auto& a = actual->origins.possible[0];
                auto& b = actual->origins.possible[1];
                fail(loc, "E_HKT_MISMATCH: " + formal->name + " has alternatives " +
                              constructorName(a) + " at " + a->loc.str() + " and " +
                              constructorName(b) + " at " + b->loc.str());
            }
            if (actual->kind == K::Union && !actual->origins.selected) {
                for (auto& alternative : actual->args)
                    type(formal, alternative, loc);
                return;
            }
            auto head = constructorApplication(actual);
            if (!head || head->args.size() != 1)
                return;
            auto name = ty(K::Hkt, head->name, {}, head->module, head->loc);
            auto [it, inserted] = heads.emplace(formal->name, name);
            sites.try_emplace(formal->name, loc);
            if (!inserted && !equal(it->second, name))
                fail(loc, "E_HKT_MISMATCH: " + formal->name + " selected " +
                              constructorName(it->second) + " at " + sites.at(formal->name).str() +
                              ", got " + constructorName(name));
            type(formal->args.at(0), head->args.front(), loc);
            return;
        }
        if (formal->kind != actual->kind || formal->args.size() != actual->args.size())
            return;
        for (size_t i = 0; i < formal->args.size(); ++i)
            type(formal->args[i], actual->args[i], loc);
    }

    void expression(const Ty& formal, const Node& e) {
        if (!formal || !contains(formal, K::Hkt))
            return;
        switch (e->op) {
        case Op::Var:
            if (auto it = env.bindings.find(e->text); it != env.bindings.end())
                type(formal, it->second.type, e->loc);
            break;
        case Op::Call:
        case Op::Ref:
            type(formal, declaredCallType(e, env), e->loc);
            break;
        case Op::Tuple:
            if (formal->kind == K::Product && formal->args.size() == e->args.size())
                for (size_t i = 0; i < e->args.size(); ++i)
                    expression(formal->args[i], e->args[i]);
            break;
        case Op::Block:
        case Op::Match:
            if (!e->args.empty())
                expression(formal, e->args.back());
            break;
        case Op::Lambda:
        case Op::Case:
        case Op::If:
            for (auto& c : e->clauses) {
                if (c.body.empty())
                    continue;
                if (e->op != Op::Lambda)
                    expression(formal, c.body.back());
                else if (formal->kind == K::Fun)
                    expression(formal->args.back(), c.body.back());
            }
            break;
        default:
            break;
        }
    }
};

void token(std::string& key, const std::string& field) {
    key += std::to_string(field.size()) + ":" + field;
}

// Expanded aliases retain both their structural domain and their named
// application. They typically share the same argument nodes. Serialize each
// distinct subtree once, with stable postorder numbers independent of source
// locations and independent of whether equivalent subtrees share a pointer.
struct InstanceKey {
    std::map<const Type*, size_t> cached;
    std::map<std::string, size_t> structural;
    std::string definitions;

    size_t reference(const Ty& t) {
        if (!t)
            return 0;
        if (auto it = cached.find(t.get()); it != cached.end())
            return it->second;
        std::string item;
        token(item, std::to_string(static_cast<int>(t->kind)));
        token(item, t->module);
        token(item, t->name);
        item += t->layout ? "L" : "-";
        if (t->layout) {
            token(item, t->layout->module);
            token(item, label(t->layout->key));
            token(item, t->layout->mode);
            token(item, std::to_string(t->layout->alignment));
        }
        // A guard can narrow distinct machine types to the same singleton.
        // Only refinements carry this extra edge. Ordinary named formats
        // are already represented by their module and name.
        if (t->numericFormat) {
            item += "N";
            token(item, std::to_string(reference(t->numericFormat)));
        }
        if (t->usageLimit != UsageLimit::None) {
            item += "U";
            token(item, std::to_string(static_cast<int>(t->usageLimit)));
        }
        token(item, std::to_string(reference(t->origins.selected)));
        if (!t->origins.possible.empty()) {
            item += "P";
            token(item, std::to_string(t->origins.possible.size()));
            for (auto& app : t->origins.possible)
                token(item, std::to_string(reference(app)));
        }
        for (auto& arg : t->args)
            token(item, std::to_string(reference(arg)));
        auto [it, inserted] = structural.try_emplace(item, structural.size() + 1);
        if (inserted)
            token(definitions, item);
        cached.emplace(t.get(), it->second);
        return it->second;
    }
};

std::string keyFor(const Subst& heads, const Subst& types) {
    InstanceKey encoding;
    std::string key;
    for (auto bindings : {&heads, &types}) {
        key += "{";
        for (auto& [name, t] : *bindings) {
            token(key, name);
            token(key, std::to_string(encoding.reference(t)));
        }
        key += "}";
    }
    return key + encoding.definitions;
}

struct Clone {
    Program& program;
    Function& instance;
    const Subst& heads;
    const Subst& types;
    bool preserveReceivers{};

    void nodes(Nodes& nodes) {
        for (auto& e : nodes) {
            e = std::make_shared<Expr>(*e);
            e->valueId = ++program.nextValueId;
            e->type.reset();
            e->binding = 0;
            e->origin.reset();
            e->erased = false;
            if (e->sourceConstraint)
                e->sourceConstraint =
                    substitute(instantiateType(program, e->sourceConstraint, heads), types);
            if (e->moduleVariable && e->abstractCall && !preserveReceivers) {
                auto it = heads.find(e->module);
                if (it == heads.end() || it->second->module.empty())
                    fail(e->loc, "E_HKT_AMBIGUOUS: no implementation for " + e->module);
                e->module = it->second->module;
                e->moduleVariable = false;
                e->abstractCall.reset();
                e->target = program.lookup(e->module, {e->text, static_cast<int>(e->args.size())});
                if (!e->target || (!e->target->exported && !e->target->checkedExport))
                    fail(e->loc,
                         "E_BEHAVIOUR_CALLBACK: no checked target " + e->module + ":" + e->text);
                if (instance.pure() && !e->target->pure())
                    fail(e->loc, "verified function cannot call ordinary " + e->target->name());
            } else if (e->target && e->target->instanceOf) {
                // The source body may have selected another specialization in
                // its own context. Re-select from the original binding here.
                auto original = e->target->instanceOf;
                e->target = program.lookup(original->module, original->key);
                e->text = original->key.first;
            }
            if (e->target)
                instance.calls.insert(e->target);
            this->nodes(e->args);
            clauses(e->clauses);
        }
    }

    void clauses(Clauses& clauses) {
        for (auto& c : clauses) {
            nodes(c.patterns);
            for (auto& guard : c.guards)
                nodes(guard);
            nodes(c.body);
        }
    }
};
} // namespace

Ty Checker::moduleCall(const Node& e, Env& env, const Ty& hint) {
    auto it = env.bindings.find(e->module);
    if (e->abstractCall) {
        if (it != env.bindings.end()) {
            Loc use = e->loc;
            walk(current->clauses, [&](const Node& x) {
                if (x->binding == it->second.id)
                    use = x->loc;
            });
            fail(e->loc, "E_KIND_SHADOW: module value " + e->module + " at " + use.str() +
                             " conflicts with constructor declared at " +
                             current->sig->constructors.at(e->module).str());
        }
        return apply(e, *e->abstractCall, e->args, env, hint);
    }
    Key key{e->text, static_cast<int>(e->args.size())};
    auto invalid = [&]() {
        fail(e->loc, "E_CHECKED_ENTRY: " + e->module + ":" + label(key) +
                         " requires a finite set of ordinary exported call targets");
    };
    if (it == env.bindings.end() || it->second.erased || inGuard)
        invalid();
    auto domain = instantiate(it->second.type, env);
    auto choices = domain->kind == K::Union ? domain->args : Types{domain};
    // Preserve the ordinary receiver's runtime choice. Each branch executes
    // exactly one copy of the original arguments in their original order.
    Clauses branches;
    for (auto& choice : choices) {
        if (choice->kind != K::Literal)
            invalid();
        auto& module = choice->name;
        auto target = program.lookup(module, key);
        if (target) {
            if (!target->exported || target->checkedExport || target->erased() ||
                (current->pure() && !target->pure()))
                invalid();
            current->calls.insert(target);
            if (target->external)
                externalResults.try_emplace(target, target->loc, ty(K::Any));
        } else if (module != "erlang" || key.first == "apply")
            invalid();
        auto direct = choices.size() == 1 ? e : std::make_shared<Expr>(*e);
        direct->target = target;
        direct->moduleVariable = false;
        direct->module = module;
        if (choices.size() == 1)
            return inferNode(e, env, hint);
        direct->valueId = ++program.nextValueId;
        Clone{program, *current, {}, {}, true}.nodes(direct->args);
        auto pattern = node(Op::Atom, e->loc, module);
        pattern->valueId = ++program.nextValueId;
        branches.push_back({e->loc, {pattern}, {}, {direct}});
    }
    auto receiver = node(Op::Var, e->loc, e->module);
    receiver->valueId = ++program.nextValueId;
    e->op = Op::Case;
    e->args = {receiver};
    e->text.clear();
    e->module.clear();
    e->moduleVariable = false;
    e->clauses = std::move(branches);
    return inferNode(e, env, hint);
}

Ty declaredCallType(const Node& call, const Env& env, const Types& arguments, Program* program,
                    const Subst& pending) {
    auto sig = call->abstractCall                  ? call->abstractCall.get()
               : call->target && call->target->sig ? &*call->target->sig
                                                   : nullptr;
    if (!sig)
        return {};
    if (call->op == Op::Ref)
        return function(sig->inputs, sig->output);
    auto& result = sig->output;
    if (sig->constructors.empty() || !contains(result, K::Hkt))
        return result;
    // A free constructor in a callee is not the caller's variable of the
    // same spelling. Only return a higher-kinded result after selection.
    Selector inner{env};
    for (size_t i = 0; i < call->args.size(); ++i) {
        if (arguments.empty())
            inner.expression(sig->inputs.at(i), call->args[i]);
        else
            inner.type(sig->inputs.at(i), arguments.at(i), call->args[i]->loc);
    }
    for (auto& [name, variable] : pending)
        inner.heads.try_emplace(name, variable);
    if (program && !inner.heads.empty()) {
        // An unresolved variable belongs to the callee. Avoid exposing
        // it even under a projection of a returned tuple or callback.
        bool known = true;
        inspect(result, [&](const Ty& t) {
            if (t->kind == K::Hkt && t->module.empty() && !inner.heads.contains(t->name))
                known = false;
        });
        if (known)
            return instantiateType(*program, result, inner.heads);
    }
    if (result->kind == K::Hkt && inner.heads.contains(result->name))
        return withArgs(inner.heads.at(result->name), result->args);
    return {};
}

void checkSelectedHeads(const Node& call, const Subst& heads, const Types& arguments) {
    // Generic producers may reveal nested named applications only after
    // their own argument types are known. Recheck identities before cloning.
    Env empty;
    Selector selected{empty, heads};
    for (auto& [name, head] : heads)
        selected.sites.emplace(name, head->loc);
    auto& formal = call->target->sig->inputs;
    for (size_t i = 0; i < arguments.size(); ++i)
        selected.type(formal.at(i), arguments[i], call->args[i]->loc);
}

Ty Checker::genericCall(const Node& e, Env& env, const Ty& hint) {
    auto& original = *e->target->sig;
    Selector selection{env};
    if (e->op == Op::Ref) {
        if (hint)
            selection.type(function(original.inputs, original.output), hint, e->loc);
    } else {
        for (size_t i = 0; i < e->args.size(); ++i)
            selection.expression(original.inputs.at(i), e->args[i]);
        // A projected call can have an argument whose constructor is
        // visible only after inferring a data function or callback.
        if (maybe && maybe->declaredInputs.contains(e)) {
            const auto& inputs = maybe->declaredInputs.at(e);
            for (size_t i = 0; i < inputs.size(); ++i)
                selection.type(original.inputs.at(i), inputs[i], e->args[i]->loc);
        }
        if (hint)
            selection.type(original.output, hint, e->loc);
        // A step may project just one application from an aggregate. Supply
        // that constructor only, leaving payload and sibling types open.
        if (maybe && maybe->producers.contains(e))
            if (auto selected = maybeStepHint(e))
                for (auto& name : maybe->producers.at(e))
                    selection.type(ty(K::Hkt, name, {ty(K::Any)}), selected, e->loc);
    }
    auto& heads = selection.heads;
    bool concrete = true;
    for (auto& [name, decl] : original.constructors) {
        if (!heads.contains(name))
            fail(e->loc, "E_HKT_AMBIGUOUS: expected a named Type -> Type constructor for " + name +
                             " declared at " + decl.str() + ", supply a named signature");
        auto& head = heads.at(name);
        concrete &= !head->module.empty();
        if (head->module.empty() &&
            (!current->sig || !current->sig->constructors.contains(head->name)))
            fail(e->loc,
                 "E_HKT_AMBIGUOUS: unbound constructor " + head->name + " from " + decl.str());
        if (!original.interfaces.contains(name))
            continue;
        auto& required = original.interfaces.at(name);
        bool registered = false;
        if (head->module.empty()) {
            registered = current->sig && current->sig->interfaces.contains(head->name) &&
                         current->sig->interfaces.at(head->name) == required;
        } else {
            auto& owner = program.modules.at(head->module);
            registered = std::ranges::any_of(owner.behaviours, [&](const Behaviour& impl) {
                return impl.name == required && impl.constructor == Key{head->name, 1};
            });
        }
        if (!registered)
            fail(e->loc, "E_BEHAVIOUR: " + constructorName(head) + " does not implement " +
                             required + " required at " + decl.str());
    }
    for (auto& [name, evidence] : e->target->failureRequirements) {
        auto& head = heads.at(name);
        if (head->module.empty())
            current->failureRequirements.try_emplace(head->name, evidence);
        else
            requireMonadFail(program, head, evidence.first, evidence.second);
    }
    auto sig = instantiateSignature(program, original, heads);
    if (e->op == Op::Ref) {
        auto t = function(sig.inputs, sig.output);
        Subst subst;
        if (hint)
            unify(t, hint, e, subst, env);
        for (auto& [name, bound] : sig.constraints) {
            if (!subst.contains(name))
                continue;
            if (usageConstraint(bound))
                requireUsage(e, subst.at(name), bound);
            else
                require(e, subst.at(name), substitute(bound, subst), env);
        }
        auto result = substitute(t, instanceArguments(subst));
        constrainHeapUse(*current, e, subst);
        if (concrete)
            bindInstance(e, sig, subst, heads);
        return result;
    }
    return apply(e, sig, e->args, env, hint, concrete ? &heads : nullptr);
}

void Checker::bindInstance(const Node& e, const Signature& sig, const Subst& types,
                           const Subst& heads, InstanceSource origin) {
    auto source = e->target;
    if (!source || source->instanceOf)
        return;
    auto actual = instanceArguments(types);
    for (const auto& constraint : source->cellConstraints) {
        auto payload = substitute(constraint, actual);
        heapLayout(payload, layoutAbi(program.wordBits, program.layoutAbiName), e->loc);
    }
    auto identity = keyFor(heads, actual);
    auto inputs = sig.inputs;
    for (auto& t : inputs)
        t = substitute(t, actual);
    auto modes = callbackModes(e, sig, inputs);
    if (!modes.empty()) {
        identity += "modes" + keyFor({}, modes);
        for (auto& [index, type] : modes)
            inputs.at(std::stoul(index)) = type;
    }
    auto& functions = program.modules.at(source->module).functions;
    auto select = [&](Function& f) {
        e->target = &f;
        e->text = f.key.first;
        if (origin == InstanceSource::Explicit) {
            f.specialization.requests.push_back(e->loc);
        } else if (current) {
            current->calls.erase(source);
            current->calls.insert(&f);
        }
    };
    unsigned count = 0;
    for (auto& [_, f] : functions) {
        if (f.instanceOf != source)
            continue;
        if (f.instanceKey == identity) {
            ++f.specialization.reused;
            return select(f);
        }
        ++count;
    }
    if (origin == InstanceSource::Automatic) {
        // The caller has already passed the generic signature. Only plain
        // data reaches this optional path. Resource and Behaviour instances
        // always use the mandatory limits below and never discard a mode.
        auto fallback = [&](const std::string& why) {
            ++source->specialization.fallbacks[why];
        };
        if (std::ranges::find(instanceStack, source) != instanceStack.end())
            return fallback("growing recursion");
        if (count >= AutomaticInstanceLimit || instanceStack.size() >= InstanceDepth)
            return fallback("automatic limit");
    }
    // Reuse an existing instance before bounding a genuinely growing one.
    bool growing = std::ranges::find(instanceStack, source) != instanceStack.end() &&
                   exceedsRecursiveShape(actual);
    if (growing || instanceStack.size() >= InstanceDepth || count >= InstanceLimit) {
        std::string chain;
        for (auto f : instanceStack)
            chain += f->name() + " -> ";
        std::string reason = growing ? "recursive shape limit" : "specialization limit";
        fail(e->loc, "E_INSTANCE_LIMIT: " + reason + " in " + chain + source->name());
    }
    Key key{"", source->key.second};
    auto next = functions.size();
    do {
        key.first = "$ebi$inst$" + std::to_string(next++);
    } while (functions.contains(key));
    auto& f = functions.emplace(key, *source).first->second;
    f.key = key;
    f.instanceOf = source;
    f.cellConstraints.clear();
    f.instanceKey = std::move(identity);
    f.constructorBindings = heads;
    f.specialization = Specialization{actual};
    f.exported = false;
    f.checkedExport = true;
    f.calls.clear();
    f.callbacks.reset();
    f.contract.reset();
    f.sig = sig;
    f.sig->inputs = std::move(inputs);
    f.sig->output = substitute(f.sig->output, actual);
    for (auto it = f.sig->constraints.begin(); it != f.sig->constraints.end();) {
        if (actual.contains(it->first))
            it = f.sig->constraints.erase(it);
        else {
            it->second = substitute(it->second, actual);
            ++it;
        }
    }
    Clone{program, f, heads, actual}.clauses(f.clauses);
    program.order.push_back(&f);
    for (auto dep : f.calls)
        if (auto it = externalResults.find(dep); it != externalResults.end()) {
            externalResults.emplace(&f, ExternalResult{it->second.source, ty(K::Any)});
            break;
        }
    // Publish before rechecking so same-instance recursion closes the cycle.
    auto caller = current;
    auto savedSolutions = std::move(solutions);
    auto savedCache = std::move(normalizations);
    auto savedResults = std::move(originalResults);
    auto savedJoins = std::move(joinedTerms);
    auto guardDepth = inGuard, proofDepth = inProof;
    auto callerMaybe = std::exchange(maybe, nullptr);
    auto callerLimit = std::exchange(captureLimit, 0u);
    inGuard = inProof = 0;
    instanceStack.push_back(source);
    check(f);
    auto parameters = inferPayloadModes(f.clauses, f.sig->inputs, f.sig->output, &sig.inputs);
    if (!parameters.empty())
        payloadParameters.emplace(&f, std::move(parameters));
    captureLimit = callerLimit;
    maybe = callerMaybe;
    instanceStack.pop_back();
    if (instanceStack.empty())
        propagatePayloadModes(payloadParameters);
    inGuard = guardDepth;
    inProof = proofDepth;
    normalizations = std::move(savedCache);
    originalResults = std::move(savedResults);
    joinedTerms = std::move(savedJoins);
    solutions = std::move(savedSolutions);
    current = caller;
    select(f);
}
} // namespace ebi
