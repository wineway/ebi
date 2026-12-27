#include "ebi/stack_plan.hpp"
#include "ebi/arrays.hpp"
#include "ebi/contracts.hpp"
#include "ebi/generic_resources.hpp"

#include <algorithm>
#include <limits>

namespace ebi {
namespace {
using Symbol = std::pair<std::string, Key>;
using Path = std::vector<size_t>;

// A formal denotes a borrowed field. Calls substitute its actual source.
// A fresh result moves the site to the call, retaining the original
// construction for physical capacity checks.
struct Source {
    size_t formal{};
    Path field;
    const RuntimeExpr* site{};
    const RuntimeExpr* creation{};
    auto operator<=>(const Source&) const = default;
};

using Sources = std::set<Source>;
using Value = std::map<Path, Sources>;
using Bindings = std::map<unsigned, Value>;
using Summaries = std::map<Symbol, Value>;

[[noreturn]] void unsupported(const Loc& loc, const std::string& why) {
    fail(loc, "E_TARGET_CAPABILITY: llvm/linux-x86_64 " + why);
}

Loc location(const RuntimeExpr& e) {
    return e.stack.value_or(e.loc);
}

// An empty Value has no successful path. An ordinary value *does* return,
// and joining it with a fresh allocation must retain both alternatives.
Value ordinary() {
    return {{Path{}, {Source{}}}};
}

bool allocated(const Value& value) {
    for (auto& [path, sources] : value)
        for (auto& source : sources)
            if (source.site)
                return true;
    return false;
}

void join(Value& value, const Value& part) {
    if (part.empty())
        return;
    if (value.empty()) {
        value = part;
        return;
    }
    for (auto& [path, sources] : value)
        if (!part.contains(path))
            sources.insert(Source{});
    for (auto& [path, sources] : part) {
        auto& dest = value[path];
        if (dest.empty())
            dest.insert(Source{});
        dest.insert(sources.begin(), sources.end());
    }
}

Value project(const Value& value, size_t field) {
    Value out = ordinary();
    for (auto& [path, sources] : value)
        if (!path.empty() && path.front() == field)
            out[Path(path.begin() + 1, path.end())] = sources;
    return out;
}

bool buffer(const Ty& t) {
    return t->kind == K::Name && t->name == "buffer" &&
           (t->module == "ebi" || t->module == "ebi_mem");
}

void formals(Value& value, size_t index, const Ty& type, Path path = {}) {
    if (!type)
        return;
    if (modeType(type)) {
        if (type->name == "local")
            value[path] = {{index, path}};
        formals(value, index, type->args.front(), path);
    } else if (buffer(type)) {
        value[path] = {{index, path}};
    } else if (type->kind == K::Product || type->kind == K::Union) {
        for (size_t i = 0; i < type->args.size(); ++i) {
            auto field = path;
            if (type->kind == K::Product)
                field.push_back(i);
            formals(value, index, type->args[i], std::move(field));
        }
    }
}

void bindPattern(Bindings& env, const RuntimeNode& p, const Value& value) {
    if (p->op == Op::Var && p->binding) {
        env.try_emplace(p->binding, value);
    } else if (p->op == Op::Match) {
        for (auto& alias : p->args)
            bindPattern(env, alias, value);
    } else if (p->op == Op::Tuple) {
        for (size_t i = 0; i < p->args.size(); ++i)
            bindPattern(env, p->args[i], project(value, i));
    }
}

// Inferred integer ranges use the same smallest machine width in private
// tuples and arrays. Unbounded and wider-than-128-bit domains have no slot.
unsigned scalarBits(const Ty& type, const Loc& loc) {
    try {
        return std::stoul(arrayFormat(type, loc).substr(1));
    } catch (const Error&) {
        return 0;
    }
}

bool fixed(const Ty& type, const Loc& loc) {
    if (!type)
        return false;
    if (type->kind == K::Product) {
        if (type->layout && (type->layout->alignment ||
                             (type->layout->mode != "native" && type->layout->mode != "c")))
            unsupported(loc, "stack construction requires native or C layout without an "
                             "alignment override");
        // A record refinement narrows a value, never its field storage.
        bool record = type->name.starts_with('#');
        bool stored = record && type->layout && !type->layout->fieldStorage.empty();
        const auto& fields = stored ? type->layout->fieldStorage : type->args;
        size_t start = record && !stored ? 1 : 0;
        for (size_t i = start; i < fields.size(); ++i) {
            if (!fields[i] || modeType(fields[i]))
                return false;
            auto field = base(fields[i]);
            // A private tuple slot can store immediate atoms and booleans.
            // Declared layouts keep the ordinary native field rules.
            if (!record && !type->layout &&
                (field->kind == K::Literal || (field->kind == K::Union && equal(field, boolean()))))
                continue;
            if (field->kind != K::Float && (!simpleInt(field) || !scalarBits(field, loc)))
                return false;
        }
        return true;
    }
    if (type->kind != K::Name || type->module != "ebi")
        return false;
    unsigned strideBits = 8;
    if (type->name == "array" && type->args.size() == 2) {
        strideBits = scalarBits(type->args.back(), loc);
        if (!strideBits)
            return false;
    } else if (type->name != "buffer" || type->args.size() != 1)
        return false;
    const auto& length = type->args.front();
    if (length->kind != K::Integer)
        return false;
    // LLVM computes an array size in bits. Reject at the construction site
    // before lowering an internal function's result slot from its signature.
    auto count = *lower(length);
    if (count > std::numeric_limits<uint64_t>::max() / strideBits)
        unsupported(loc, "fixed stack payload exceeds the LLVM layout limit");
    return count >= 0;
}

bool construction(const RuntimeExpr& e) {
    if (!e.type || !fixed(base(e.type), location(e)))
        return false;
    auto type = base(e.type);
    if (e.op == Op::Tuple)
        return type->kind == K::Product && type->args.size() == e.args.size();
    if (e.op != Op::Call || e.target)
        return false;
    if (e.module == "ebi_mem" && e.text == "buffer")
        return buffer(type);
    return e.module == "ebi_array" && (e.text == "fill" || e.text == "from_tuple") &&
           type->kind == K::Name && type->name == "array";
}

Symbol target(const RuntimeExpr& e) {
    return {e.target->module, e.target->key};
}

bool never(const RuntimeExpr& e) {
    return e.type && e.type->kind == K::Bottom;
}

bool shortCircuit(const RuntimeExpr& e) {
    return e.op == Op::BinaryOp && (e.text == "andalso" || e.text == "orelse");
}

bool protectedBlock(const RuntimeExpr& e) {
    return e.op == Op::Try && (e.args.size() == 2 || e.args.size() == 3) && e.clauses.empty() &&
           e.args[1]->op == Op::Catch;
}

struct Trace {
    const Summaries& summaries;
    bool check{};

    Value sequence(const RuntimeNodes& body, Bindings& env) const {
        Value result = ordinary();
        for (auto& x : body) {
            result = eval(x, env);
            if (result.empty())
                break;
        }
        return result;
    }

    Value branches(const RuntimeExpr& e, Bindings& env) const {
        Value input = e.args.empty() ? ordinary() : eval(e.args[0], env);
        if (input.empty())
            return {};
        Value out;
        if (e.op == Op::Receive) {
            // The timeout expression executes before parking. Its body and
            // the message arms resume separately with the same live slots.
            input = ordinary();
            if (e.args.size() == 2) {
                auto timeout = env;
                out = eval(e.args[1], timeout);
            }
        }
        Bindings merged;
        for (size_t i = 0; i < e.clauses.size(); ++i) {
            const auto& c = e.clauses[i];
            auto arm = env;
            for (auto& p : c.patterns)
                bindPattern(arm, p, input);
            auto result = sequence(c.body, arm);
            if (result.empty())
                continue;
            join(out, result);
            for (auto& m : e.merges) {
                auto binding = m.inputs.find(i);
                if (binding == m.inputs.end() || !arm.contains(binding->second)) {
                    if (check)
                        unsupported(e.loc, "cannot resolve stack binding at branch join");
                    continue;
                }
                join(merged[m.binding], arm.at(binding->second));
            }
        }
        env.insert(merged.begin(), merged.end());
        return out;
    }

    Value call(const RuntimeExpr& e, const std::vector<Value>& args, bool holds) const {
        if (e.target) {
            auto it = summaries.find(target(e));
            if (check && holds && e.tail)
                unsupported(e.loc, "tail call would outlive a local stack argument");
            if (it == summaries.end()) {
                if (check && (holds || (e.type && containsLocalValue(e.type))))
                    unsupported(e.loc, "cannot prove local stack lifetime across an external call");
                return ordinary();
            }
            Value out;
            for (auto& [path, sources] : it->second) {
                auto& dest = out[path];
                for (auto& source : sources) {
                    if (source.site) {
                        dest.insert({0, {}, &e, source.creation});
                    } else if (source.formal && source.formal <= args.size()) {
                        const auto& actual = args[source.formal - 1];
                        auto field = actual.find(source.field);
                        if (field == actual.end())
                            dest.insert(Source{});
                        else
                            dest.insert(field->second.begin(), field->second.end());
                    } else {
                        if (check && holds && e.type && containsLocalValue(e.type) && path.empty())
                            unsupported(e.loc,
                                        "cannot resolve the source of a borrowed local result");
                        dest.insert(Source{});
                    }
                }
            }
            return out;
        }
        if (e.text == "element" && args.size() == 2 && e.args[0]->type &&
            e.args[0]->type->kind == K::Integer) {
            auto index = mpz_class(e.args[0]->type->name);
            if (index > 0 && index.fits_ulong_p())
                return project(args[1], index.get_ui() - 1);
        }
        if (check && holds &&
            !(e.module == "ebi_mem" &&
              (e.text == "read" || e.text == "write" || e.text == "copy")) &&
            !(e.module == "ebi_array" && (e.text == "at" || e.text == "get" || e.text == "length")))
            unsupported(e.loc, "cannot prove lifetime of local stack argument");
        return ordinary();
    }

    Value eval(const RuntimeNode& node, Bindings& env) const {
        const auto& e = *node;
        if (e.op == Op::Var) {
            auto it = env.find(e.binding);
            if (check && it == env.end() && e.type && containsLocalValue(e.type))
                unsupported(e.loc, "cannot resolve the source of a local stack binding");
            return it == env.end() ? ordinary() : it->second;
        }
        if (e.op == Op::Match) {
            auto value = eval(e.args[1], env);
            bindPattern(env, e.args[0], value);
            return value;
        }
        if (e.op == Op::Block)
            return sequence(e.args, env);
        if (e.op == Op::If || e.op == Op::Case || e.op == Op::Receive)
            return branches(e, env);
        if (protectedBlock(e)) {
            // Each handler sees the bindings at try entry. A finalizer
            // only delivers the pending result on normal completion.
            auto body = env, after = env;
            auto pending = eval(e.args[0], body);
            for (const auto& arm : e.args[1]->clauses) {
                auto local = env;
                join(pending, sequence(arm.body, local));
            }
            if (check && !e.args[1]->clauses.empty() && allocated(pending))
                unsupported(e.loc, "a catch cannot return a local stack result");
            if (e.args.size() == 3 && eval(e.args[2], after).empty())
                return {};
            return pending;
        }
        if (shortCircuit(e)) {
            if (eval(e.args[0], env).empty())
                return {};
            // Both operands have boolean type. A non-returning RHS still
            // leaves the skipped arm, and bindings made in it are private.
            auto arm = env;
            eval(e.args[1], arm);
            return ordinary();
        }
        if (e.op == Op::Lambda || e.op == Op::Apply || e.op == Op::Ref || e.op == Op::Try ||
            e.op == Op::Catch || e.op == Op::Comprehension) {
            if (check)
                unsupported(e.loc, "cannot prove stack lifetime across this control flow");
            return ordinary();
        }
        std::vector<Value> args;
        for (auto& arg : e.args) {
            args.push_back(eval(arg, env));
            if (args.back().empty())
                return {};
        }
        bool holds = std::ranges::any_of(args, allocated);
        if (e.stack) {
            if (check && holds)
                unsupported(*e.stack, "stack construction requires a fixed independent result");
            return {{Path{}, {{0, {}, &e, &e}}}};
        }
        if (e.op == Op::Call) {
            auto value = call(e, args, holds);
            return never(e) ? Value{} : value;
        }
        if (never(e))
            return {};
        auto result = ordinary();
        if (e.op == Op::Tuple) {
            for (size_t i = 0; i < args.size(); ++i)
                for (auto& [path, sources] : args[i]) {
                    if (sources.size() == 1 && *sources.begin() == Source{})
                        continue;
                    auto field = path;
                    field.insert(field.begin(), i);
                    result.emplace(std::move(field), sources);
                }
        } else if (check && holds) {
            unsupported(e.loc, "cannot prove stack lifetime through this expression");
        }
        return result;
    }

    Value run(const RuntimeFunction& f) const {
        Value out;
        for (auto& c : f.clauses) {
            Bindings env;
            for (size_t i = 0; i < c.patterns.size(); ++i) {
                auto value = ordinary();
                if (i < f.inputs.size())
                    formals(value, i + 1, f.inputs[i]);
                bindPattern(env, c.patterns[i], value);
            }
            join(out, sequence(c.body, env));
        }
        return out;
    }
};

// The source sets determine *which* sites can produce the returned value.
// Independently check how many of those sites can execute on a single path.
// In particular, selecting between two precomputed values is not the same as
// constructing one of the two values in mutually exclusive arms.
struct Occupancy {
    const StackPlan& plan;
    static constexpr unsigned vacant = 1, active = 2;

    unsigned sequence(const RuntimeNodes& body, unsigned state) const {
        for (auto& x : body)
            state = step(*x, state);
        return state;
    }

    unsigned step(const RuntimeExpr& e, unsigned state) const {
        if (!state)
            return 0;
        if (e.op == Op::Match)
            return step(*e.args[1], state);
        if (protectedBlock(e)) {
            auto pending = step(*e.args[0], state);
            for (const auto& arm : e.args[1]->clauses)
                pending |= sequence(arm.body, state);
            return e.args.size() == 3 ? step(*e.args[2], pending) : pending;
        }
        if (e.op == Op::Receive) {
            unsigned exits = 0;
            if (e.args.size() == 2) {
                state = step(*e.args[0], state);
                exits = step(*e.args[1], state);
            }
            for (auto& c : e.clauses)
                exits |= sequence(c.body, state);
            return exits;
        }
        if (shortCircuit(e)) {
            state = step(*e.args[0], state);
            state |= step(*e.args[1], state);
        } else {
            state = sequence(e.args, state);
        }
        if (e.op == Op::Case || e.op == Op::If) {
            unsigned exits = 0;
            for (auto& c : e.clauses)
                exits |= sequence(c.body, state);
            state = exits;
        }
        if (state && plan.forwarded.contains(&e)) {
            if (state & active)
                unsupported(location(e), "overlapping constructions in the caller's stack slot");
            state = active;
        }
        return never(e) ? 0 : state;
    }
};

StackPlan resultPlan(const RuntimeFunction& f, const Value& result) {
    StackPlan plan;
    if (!allocated(result))
        return plan;
    auto output = f.output;
    bool local = false;
    while (modeType(output)) {
        if (output->name == "local")
            local = true;
        output = output->args.front();
    }
    if (f.exported || !local || !output)
        unsupported(f.loc, "stack result escapes its local calling convention");
    auto declared = base(erasedType(output));
    for (auto& [path, sources] : result) {
        for (auto& source : sources) {
            if (!source.site) {
                if (path.empty())
                    unsupported(f.loc, "mixed stack and non-stack result sources");
                continue;
            }
            auto loc = location(*source.site);
            if (!path.empty())
                unsupported(loc, "a nested stack result cannot escape its frame");
            const auto& actual = source.creation->type;
            if (!actual || !subtype(base(actual), declared))
                unsupported(loc, "stack construction is incompatible with the declared result");
            auto type = buffer(declared) ? base(actual) : declared;
            if (!fixed(type, loc) || (plan.slotType && !equal(type, plan.slotType)))
                unsupported(loc, "stack result does not have one fixed layout on all paths");
            plan.callerSlot = true;
            plan.slotType = type;
            plan.forwarded.insert(source.site);
        }
    }
    Occupancy occupancy{plan};
    for (auto& c : f.clauses)
        if (occupancy.sequence(c.body, Occupancy::vacant) & Occupancy::vacant)
            unsupported(c.loc, "a return path leaves the caller's stack slot uninitialized");
    return plan;
}

struct Uses {
    bool stack{};
    std::set<Symbol> calls;
    std::vector<const RuntimeExpr*> guarded;

    void visit(const RuntimeNodes& nodes, bool guard = false) {
        for (auto& e : nodes) {
            if (e->stack) {
                stack = true;
                if (!construction(*e))
                    unsupported(*e->stack,
                                "stack construction requires a fixed independent result");
            }
            if (e->target)
                calls.insert(target(*e));
            if (guard && (e->stack || e->target))
                guarded.push_back(e.get());
            visit(e->args, guard);
            clauses(e->clauses, guard);
        }
    }

    void clauses(const RuntimeClauses& choices, bool guardedBody = false) {
        for (auto& c : choices) {
            for (auto& guard : c.guards)
                visit(guard, true);
            visit(c.body, guardedBody);
        }
    }
};
} // namespace

StackPlans planStackSlots(const RuntimeProgram& program) {
    StackPlans plans;
    std::map<Symbol, const RuntimeFunction*> functions;
    std::map<Symbol, Uses> uses;
    bool stack = false;
    for (auto& module : program.modules)
        for (auto& f : module.functions) {
            Symbol key{module.name, f.key};
            plans.try_emplace(key);
            functions.emplace(key, &f);
            auto& use = uses[key];
            use.clauses(f.clauses);
            stack |= use.stack;
        }
    if (!stack)
        return plans;

    // Solve recursive local returns over a finite set of formal fields,
    // immediate call sites and allocation nodes. A recursive call acquires
    // a slot only if a returning definition eventually constructs one.
    Summaries summaries;
    std::map<Symbol, Value> domains;
    for (auto& [key, f] : functions) {
        if (f->output && containsLocalValue(f->output)) {
            summaries[key] = {};
            formals(domains[key], 1, f->output);
        } else {
            summaries[key] = ordinary();
        }
    }
    bool changed;
    do {
        changed = false;
        for (auto& [key, paths] : domains) {
            auto value = Trace{summaries}.run(*functions.at(key));
            std::erase_if(
                value, [&](auto& row) { return !row.first.empty() && !paths.contains(row.first); });
            auto& result = summaries.at(key);
            auto old = result;
            join(result, value);
            changed |= result != old;
        }
    } while (changed);

    auto creates = [&](const Symbol& key) {
        auto it = summaries.find(key);
        return it != summaries.end() && allocated(it->second);
    };
    for (auto& [key, f] : functions) {
        auto& use = uses.at(key);
        for (auto* e : use.guarded)
            if (e->stack || creates(target(*e)))
                unsupported(location(*e), "cannot construct a stack result in a guard");
        if (use.stack || std::ranges::any_of(use.calls, creates))
            plans.at(key) = resultPlan(*f, Trace{summaries, true}.run(*f));
    }
    for (auto& [key, plan] : plans)
        for (auto* site : plan.forwarded) {
            if (site->stack)
                continue;
            const auto& callee = plans.at(target(*site));
            if (!callee.callerSlot || !equal(plan.slotType, callee.slotType))
                unsupported(site->loc, "forwarded stack result has a different physical layout");
        }
    return plans;
}
} // namespace ebi
