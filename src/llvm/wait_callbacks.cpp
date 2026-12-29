#include "wait_callbacks.hpp"

#include "ebi/contracts.hpp"
#include "ebi/flow.hpp"
#include "lower.hpp"
#include "runtime_visit.hpp"

#include <algorithm>

namespace ebi::aot {
namespace {
using Identity = std::pair<std::string, Key>;

Identity identity(const TargetFunction& fn) {
    return {fn.module, fn.key};
}

template <class Visitor>
void visit(const RuntimeFunction& fn, Visitor visitor) {
    visitTerms<VisitScope::CurrentProcess>(fn.clauses,
                                           [&](const RuntimeNode& node) { visitor(*node); });
}

bool scalar(const Ty& type) {
    return integerDomain(type) || type->kind == K::Float ||
           (type->kind == K::Union && equal(type, boolean())) ||
           (type->kind == K::Literal && (type->name == "true" || type->name == "false"));
}

bool independent(const RuntimeFunction& fn) {
    const auto& c = fn.contract;
    return c && scalar(fn.output) && !fn.requirements.contains("stack") && !c->directForward &&
           !c->update && c->events.empty() && c->initializedCalls.empty() && c->cleanups.empty() &&
           c->argumentCleanups.empty() && c->pendingCleanups.empty() && c->boundCleanups.empty();
}

bool candidate(const RuntimeFunction& fn) {
    return !fn.exported && !fn.checkedExport && !fn.requested && fn.requirements.empty() &&
           fn.clauses.size() == 1 && fn.clauses.front().guards.empty() &&
           std::ranges::any_of(fn.inputs, [](const Ty& type) { return type->kind == K::Fun; }) &&
           independent(fn);
}

// Match the positions handled by Emitter::sequence. Never lift a nested
// application out of an operand or move it across a preceding statement.
const RuntimeNode& operation(const RuntimeNode& statement) {
    return statement->op == Op::Match ? statement->args.at(1) : statement;
}

void direct(RuntimeNode& statement, const TargetFunction& target, RuntimeNodes args) {
    auto call = std::make_shared<RuntimeExpr>(*operation(statement));
    call->op = Op::Call;
    call->module = target.module;
    call->text = target.key.first;
    call->target = target;
    call->args = std::move(args);
    if (statement->op == Op::Match) {
        auto match = std::make_shared<RuntimeExpr>(*statement);
        match->args[1] = std::move(call);
        statement = std::move(match);
    } else
        statement = std::move(call);
}

struct Specializer {
    std::map<Identity, const RuntimeFunction*> definitions;
    std::set<Identity> waiting;
    std::map<std::pair<Identity, std::vector<Identity>>, TargetFunction> instances;
    std::map<std::string, std::vector<RuntimeFunction>> additions;
    unsigned serial{};

    // These are potential waits through ordinary direct calls. The final
    // graph and its cycle checks run after all instances have been added.
    void collect(const RuntimeProgram& input) {
        std::map<Identity, std::vector<Identity>> callers;
        std::vector<Identity> pending;
        for (const auto& module : input.modules) {
            for (const auto& fn : module.functions) {
                Identity id{module.name, fn.key};
                definitions.emplace(id, &fn);
                if (mayParkHere(fn) && waiting.insert(id).second)
                    pending.push_back(id);
                visit(fn, [&](const RuntimeExpr& node) {
                    if (node.op == Op::Call && node.target && !node.target->external)
                        callers[identity(*node.target)].push_back(id);
                });
            }
        }
        while (!pending.empty()) {
            auto id = std::move(pending.back());
            pending.pop_back();
            for (const auto& parent : callers[id])
                if (waiting.insert(parent).second)
                    pending.push_back(parent);
        }
    }

    bool specialize(RuntimeNode& statement) {
        const auto& call = operation(statement);
        if (call->op != Op::Call || !call->target || call->target->external ||
            !std::ranges::any_of(call->args, [&](const RuntimeNode& arg) {
                return arg->op == Op::Ref && arg->target &&
                       waiting.contains(identity(*arg->target));
            }))
            return false;
        auto helper = identity(*call->target);
        auto found = definitions.find(helper);
        if (found == definitions.end())
            return false;
        const auto& fn = *found->second;
        if (!candidate(fn) || fn.inputs.size() != call->args.size())
            return false;

        // Remove only inert references, at matching argument and pattern
        // positions. Every remaining operand keeps its original order and ID.
        std::vector<Identity> targets;
        std::map<unsigned, TargetFunction> bindings;
        RuntimeNodes args, patterns;
        Types inputs;
        for (size_t i = 0; i < call->args.size(); ++i) {
            const auto& arg = call->args[i];
            const auto& pattern = fn.clauses.front().patterns.at(i);
            const auto& formal = fn.inputs[i];
            if (scalar(formal)) {
                args.push_back(arg);
                patterns.push_back(pattern);
                inputs.push_back(formal);
                continue;
            }
            if (formal->kind != K::Fun || !std::ranges::all_of(formal->args, scalar) ||
                pattern->op != Op::Var || !pattern->binding || arg->op != Op::Ref || !arg->target ||
                arg->target->external || arg->mayThrow || arg->maySuspend || arg->stack ||
                arg->gc || !arg->captures.empty())
                return false;
            auto target = definitions.find(identity(*arg->target));
            if (target == definitions.end() || !independent(*target->second) ||
                target->second->inputs.size() + 1 != formal->args.size() ||
                !std::ranges::all_of(target->second->inputs, scalar) ||
                !bindings.emplace(pattern->binding, *arg->target).second)
                return false;
            targets.push_back(target->first);
        }
        auto key = std::pair{helper, targets};
        if (auto it = instances.find(key); it != instances.end()) {
            direct(statement, it->second, std::move(args));
            return true;
        }

        auto copy = fn;
        copy.inputs = std::move(inputs);
        auto& row = copy.clauses.front();
        row.patterns = std::move(patterns);
        bool waits = false;
        for (auto& item : row.body) {
            const auto& apply = operation(item);
            if (apply->op != Op::Apply)
                continue;
            const auto& callee = apply->args.front();
            auto bound = bindings.find(callee->binding);
            if (callee->op != Op::Var || bound == bindings.end() ||
                bound->second.key.second != static_cast<int>(apply->args.size() - 1))
                return false;
            waits |= waiting.contains(identity(bound->second));
            direct(item, bound->second, {apply->args.begin() + 1, apply->args.end()});
        }
        // A remaining use would need a callable value in an ABI slot or a
        // saved frame. Leave it to the normal unsupported-path diagnostics.
        bool unsupported = false;
        visit(copy, [&](const RuntimeExpr& node) {
            unsupported |= node.op == Op::Apply || node.op == Op::Ref || node.op == Op::Lambda ||
                           bindings.contains(node.binding) || node.stack || node.gc;
        });
        if (!waits || unsupported)
            return false;

        copy.instance = true;
        do {
            copy.key = {"$ebi$wait$" + std::to_string(++serial), static_cast<int>(args.size())};
        } while (definitions.contains({helper.first, copy.key}));
        copy.flow = controlFlow(copy);
        TargetFunction target{helper.first, copy.key};
        additions[helper.first].push_back(std::move(copy));
        instances.emplace(std::move(key), target);
        direct(statement, target, std::move(args));
        return true;
    }
};
} // namespace

std::optional<RuntimeProgram> specializeWaitingCallbacks(const RuntimeProgram& program) {
    if (!needsMailbox(program) || std::ranges::none_of(program.modules, [](const auto& module) {
            return std::ranges::any_of(module.functions, candidate);
        }))
        return {};
    Specializer pass;
    pass.collect(program);
    if (pass.waiting.empty())
        return {};
    auto result = program;
    for (auto& module : result.modules) {
        for (auto& fn : module.functions) {
            bool changed = false;
            for (auto& row : fn.clauses)
                for (auto& statement : row.body)
                    changed |= pass.specialize(statement);
            if (changed)
                fn.flow = controlFlow(fn);
        }
    }
    if (pass.instances.empty())
        return {};
    for (auto& module : result.modules)
        for (auto& fn : pass.additions[module.name])
            module.functions.push_back(std::move(fn));
    return result;
}
} // namespace ebi::aot
