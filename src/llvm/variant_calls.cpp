#include "ebi/contracts.hpp"
#include "ebi/updates.hpp"
#include "emitter.hpp"
#include "resource_specialization.hpp"
#include "runtime_visit.hpp"

#include <algorithm>

namespace ebi::aot {
namespace {
// The same traversal includes guard operands and function references. A
// named callback counts as a dependency even when Apply is not direct yet.
std::set<KeyedFunction> dependencies(const RuntimeFunction& fn,
                                     std::set<KeyedFunction>& callableUses) {
    std::set<KeyedFunction> result;
    visitTerms(fn.clauses, [&](const RuntimeNode& node) {
        if (!node->target || node->target->external)
            return;
        KeyedFunction callee{node->target->module, node->target->key};
        result.insert(callee);
        // A closed callable can instantiate a type parameter without a
        // separate generic clone. In particular, pure(F) inside ap still
        // needs specialization at its use site.
        if (node->op == Op::Call &&
            (contains(node->type, K::Fun) || std::ranges::any_of(node->args, [](const auto& arg) {
                return contains(arg->type, K::Fun);
            })))
            callableUses.insert(callee);
    });
    return result;
}

bool retained(const RuntimeFunction& fn) {
    if (fn.requested)
        return true;
    // A fixed resource in one arm can give the generic template cleanup
    // events. Only its concrete instances have a native data layout.
    if (!fn.instance &&
        (contains(fn.output, K::Var) ||
         std::ranges::any_of(fn.inputs, [](const Ty& t) { return contains(t, K::Var); })))
        return false;
    // The source checker has already discharged purity and totality. A
    // private callback can therefore specialize at its checked use sites,
    // even with --no-inline. Native checks still need the original symbol.
    if (!fn.requirements.empty() &&
        (!inlineCallbackBody(fn) || std::ranges::any_of(fn.requirements, [](const auto& check) {
            return check.first != "pure" && check.first != "total";
        })))
        return true;
    return fn.contract && (fn.contract->directForward || fn.contract->update ||
                           !fn.contract->events.empty());
}

// A file built as a stand-alone library still receives the existing ABI
// checks and internal reports for its concrete first-order declarations.
// A polymorphic template or a derived callback is not such a declaration.
bool libraryBody(const RuntimeFunction& fn) {
    auto open = [](const Ty& type) { return contains(type, K::Var) || contains(type, K::Fun); };
    return !fn.instance && !open(fn.output) && !std::ranges::any_of(fn.inputs, open);
}

bool pairPattern(const RuntimeNode& node) {
    return node->op == Op::Tuple && node->args.size() == 2 && node->args[0]->op == Op::Atom &&
           !node->stack && !node->gc;
}

bool forwards(const RuntimeNode& pattern, const RuntimeNode& body, const Env& env) {
    if (pattern->op == Op::Atom)
        return body->op == Op::Atom && pattern->text == body->text;
    if (pattern->op == Op::Var)
        return pattern->binding && !env.names.contains(pattern->binding) && body->op == Op::Var &&
               pattern->binding == body->binding;
    return pairPattern(pattern) && pairPattern(body) && pattern->args[1]->op == Op::Var &&
           pattern->args[0]->text == body->args[0]->text &&
           forwards(pattern->args[1], body->args[1], env);
}

// Do not let alias names or the order in which arms were checked change the
// snapshot. Keep every payload domain, including the complete failure type.
std::string canonicalShape(const Ty& type) {
    std::vector<std::string> names;
    if (type->kind == K::Union) {
        for (const auto& alternative : type->args)
            names.push_back(show(alternative));
    } else
        names.push_back(show(type));
    std::ranges::sort(names);
    std::string name;
    for (const auto& item : names) {
        if (!name.empty())
            name += " | ";
        name += item;
    }
    return name;
}
} // namespace

bool specializeOperation(const RuntimeFunction& fn, bool normalize) {
    if (!normalize || !fn.monadOperation || fn.exported || fn.requested || mayParkHere(fn) ||
        !fn.contract || fn.requirements.contains("stack"))
        return false;
    const auto& c = *fn.contract;
    return !c.directForward && !c.update && supportsPublishedOwners(fn) &&
           supportsPendingOwners(fn) && std::ranges::all_of(fn.requirements, [](const auto& check) {
               return check.first == "pure" || check.first == "total";
           });
}

bool specializeResource(const RuntimeFunction& fn) {
    const auto& c = fn.contract;
    if (!c || c->events.empty() || fn.exported || fn.requested || !fn.requirements.empty() ||
        c->directForward || (c->update && c->update->checkedWrite))
        return false;
    // A lone handle and a successful status carrying one handle have a
    // checked ABI. Other owned products and sums remain local SSA values.
    auto composite = [](const Ty& type) {
        auto value = base(type);
        return resourceType(type) && (value->kind == K::Union || value->kind == K::Product);
    };
    if (inlineCallbackBody(fn) || std::ranges::any_of(fn.inputs, composite))
        return true;
    if (!composite(fn.output))
        return false;
    if (fn.output->kind != K::Union)
        return true;
    return std::ranges::any_of(fn.output->args, [&](const Ty& alt) {
        if (alt->kind != K::Product || alt->args.size() != 2 || alt->args[0]->kind != K::Literal)
            return true;
        if (alt->args[0]->name == "error")
            return !subtype(alt->args[1], ty(K::Atom));
        return alt->args[0]->name != "ok" || composite(alt->args[1]);
    });
}

void Emitter::planCalls() {
    // Source checks, including all proof and ownership checks on unreachable
    // functions, already ran. Select native bodies before asking for any ABI.
    std::map<KeyedFunction, const RuntimeFunction*> functions;
    std::map<KeyedFunction, std::set<KeyedFunction>> edges;
    std::set<KeyedFunction> needed, callableUses;
    std::vector<KeyedFunction> pending;
    auto keep = [&](const KeyedFunction& key) {
        if (needed.insert(key).second)
            pending.push_back(key);
    };
    for (const auto& module : program.modules) {
        const bool library = &module == &owner &&
                             std::ranges::none_of(module.functions, &RuntimeFunction::exported);
        for (const auto& fn : module.functions) {
            KeyedFunction key{module.name, fn.key};
            functions.emplace(key, &fn);
            if ((&module == &owner && (fn.exported || (probe && fn.checkedExport))) ||
                (library && libraryBody(fn)) || retained(fn))
                keep(key);
        }
    }
    while (!pending.empty()) {
        auto key = pending.back();
        pending.pop_back();
        if (auto it = functions.find(key); it != functions.end()) {
            auto& targets = edges[key] = dependencies(*it->second, callableUses);
            for (const auto& target : targets)
                keep(target);
        }
    }

    // A concrete expansion, its selected Applicative and structural helpers
    // can exchange values that have no native parameter or result layout.
    // Follow the checked targets through those private boundaries only.
    // Ordinary exported and resource-bearing functions keep their ABI.
    auto structural = [](const Ty& type) {
        return (contains(type, K::Product) || contains(type, K::Fun)) && !type->layout;
    };
    auto structuralResult = [&](const Ty& type) {
        if (!structural(type))
            return false;
        if (!statusUnion(type))
            return true;
        // A scalar Result producer can keep its normal status ABI. Forcing
        // specialization here would also prohibit unrelated recursive calls.
        return std::ranges::any_of(type->args, [](const Ty& alt) {
            if (alt->kind != K::Product || alt->args[0]->name != "ok")
                return false;
            const auto& field = alt->args[1];
            return !simpleInt(field) && !booleanType(field) && field->kind != K::Float &&
                   field->kind != K::Atom && field->kind != K::Literal;
        });
    };
    auto local = [&](const KeyedFunction& key) {
        auto it = functions.find(key);
        if (it == functions.end())
            return false;
        const auto& fn = *it->second;
        return !fn.exported && !(probe && key.first == owner.name && fn.checkedExport) &&
               !retained(fn) && !mayParkHere(fn) && !resourceType(fn.output) &&
               !std::ranges::any_of(fn.inputs, resourceType) &&
               (structuralResult(fn.output) || std::ranges::any_of(fn.inputs, structural));
    };
    std::map<KeyedFunction, std::set<KeyedFunction>> neighbors;
    for (const auto& [from, targets] : edges) {
        if (!local(from)) {
            // A public scalar entry can call an expansion directly. Its
            // private field producers still need local values even when
            // the entry itself must keep a native ABI.
            if (std::ranges::any_of(targets, [&](const auto& target) {
                    return local(target) &&
                           functions.at(target)->tupleExpansion != TupleExpansion::None;
                }))
                for (const auto& target : targets)
                    if (local(target) && structuralResult(functions.at(target)->output))
                        pending.push_back(target);
            continue;
        }
        if (functions.at(from)->tupleExpansion != TupleExpansion::None)
            pending.push_back(from);
        for (const auto& to : targets)
            if (local(to)) {
                neighbors[from].insert(to);
                neighbors[to].insert(from);
            }
    }
    while (!pending.empty()) {
        auto key = pending.back();
        pending.pop_back();
        if (tupleBodies.insert(key).second)
            for (const auto& adjacent : neighbors[key])
                pending.push_back(adjacent);
    }

    // Only expand small non-recursive value producers here. Obligations that
    // refer to another function's slots, cleanup table or wait graph must
    // stay attached to that function. Higher-order arguments instead use
    // mandatory, checked call-site specialization, even with --no-inline.
    auto expandProducer = [&](const KeyedFunction& key, const RuntimeFunction& fn) {
        auto& c = fn.contract;
        if (!variantLayouts || !allowInline || !normalizeMonads || !c || retained(fn) ||
            !fn.output->application || fn.clauses.size() > 4 || mayParkHere(fn) ||
            !c->events.empty() || !c->cleanups.empty() || !c->boundCleanups.empty() ||
            !c->pendingCleanups.empty() || !c->argumentCleanups.empty() ||
            !c->initializedCalls.empty() || std::ranges::any_of(fn.inputs, [](const Ty& type) {
                return modeType(type) || resourceType(type);
            }))
            return false;
        // A leaf cannot call back into this or any other expansion.
        if (edges.at(key).empty() && variantLayout(fn.output, fn.loc))
            return true;
        // A private status producer can perform a strict operation before
        // choosing a tag. Keep that call and its failure edge at the use
        // site, without expanding its implementation.
        if (fn.clauses.size() != 1 || !statusUnion(fn.output) || resourceType(fn.output) ||
            contains(fn.output, K::Fun))
            return false;
        const auto& row = fn.clauses.front();
        if (row.body.empty() || row.body.size() > 2 || !row.guards.empty())
            return false;
        std::set<unsigned> params;
        for (const auto& arg : row.patterns)
            if (arg->op != Op::Var || (arg->binding && !params.insert(arg->binding).second))
                return false;
        auto literal = [](const auto& v) {
            return !v->stack && !v->gc && (v->op == Op::Atom || v->op == Op::Int);
        };
        if (row.body.size() == 2) {
            const auto& op = row.body.front();
            if (op->op != Op::Call || !op->target || op->target->external || op->stack || op->gc ||
                op->type->kind != K::Literal || !std::ranges::all_of(op->args, literal))
                return false;
            KeyedFunction callee{op->target->module, op->target->key};
            if (!edges.contains(callee) || !edges.at(callee).empty())
                return false;
        }
        const auto& test = row.body.back();
        // A private adapter may expose the same checked status through
        // another named constructor. Its caller has already selected that
        // constructor. Expand only the unchanged, ordered value forwarding.
        if (row.body.size() == 1 && test->op == Op::Call && test->target &&
            !test->target->external && !test->stack && !test->gc &&
            std::ranges::equal(row.patterns, test->args, [](const auto& arg, const auto& use) {
                return arg->binding && use->op == Op::Var && !use->stack && !use->gc &&
                       use->binding == arg->binding;
            })) {
            KeyedFunction target{test->target->module, test->target->key};
            auto it = functions.find(target);
            if (it == functions.end() || specializeResource(*it->second) ||
                specializeOperation(*it->second, true) || !equal(fn.output, it->second->output) ||
                !std::ranges::equal(fn.inputs, it->second->inputs, equal))
                return false;
            // Keep an ordinary ABI boundary for recursive and mutually
            // recursive forwarders, including cycles through other helpers.
            std::vector<KeyedFunction> work{target};
            std::set<KeyedFunction> visited;
            while (!work.empty()) {
                auto from = std::move(work.back());
                work.pop_back();
                if (from == key)
                    return false;
                if (auto next = edges.find(from);
                    next != edges.end() && visited.insert(from).second)
                    work.insert(work.end(), next->second.begin(), next->second.end());
            }
            return true;
        }
        if (test->op != Op::Case || test->args.size() != 1 || test->args[0]->op != Op::Var ||
            !params.contains(test->args[0]->binding) || !test->merges.empty() ||
            test->clauses.size() < 2 || test->clauses.size() > 4)
            return false;
        for (const auto& arm : test->clauses) {
            if (!arm.guards.empty() || arm.patterns.size() != 1 || arm.body.size() != 1 ||
                !pairPattern(arm.body.front()))
                return false;
            const auto& pattern = arm.patterns.front();
            if (!literal(pattern) && !(pattern->op == Op::Var && pattern->text == "_"))
                return false;
            const auto& payload = arm.body.front()->args[1];
            if (!literal(payload) && !(payload->op == Op::Var && params.contains(payload->binding)))
                return false;
        }
        return true;
    };
    for (const auto& module : program.modules) {
        for (const auto& fn : module.functions) {
            KeyedFunction key{module.name, fn.key};
            if (!needed.contains(key))
                continue;
            retainedInstances += fn.instance;
            // A structurally checked total lookup needs no dynamic list ABI
            // when the caller supplies a finite list at the use site.
            if (listLookupBody(module.name, fn)) {
                listLookups.insert(key);
                continue;
            }
            const bool boundary = fn.exported || (probe && &module == &owner && fn.checkedExport);
            // A local typed handle can use the checked scalar ABI. Owned
            // aggregates and callback parameters require the actual checked
            // clauses at the call site, even when optional inlining is off.
            if (!boundary && (specializeResource(fn) ||
                              specializeOperation(fn, variantLayouts && normalizeMonads))) {
                inlineBodies.emplace(key, &fn);
                continue;
            }
            bool native = boundary || retained(fn);
            // The reason passed to a checked fail/1 is a local atom. It
            // needs no public atom ABI or runtime constructor dictionary.
            bool atomOperation = fn.output->application && fn.inputs.size() == 1 &&
                                 fn.inputs[0]->kind == K::Atom && !mayParkHere(fn);
            // A generic identity or forwarder can also receive an entire
            // named status (including its atom reason). Keep this value in
            // local SSA if the target has no private storage ABI for it.
            bool localInput = fn.instance && !mayParkHere(fn) &&
                              std::ranges::any_of(fn.inputs, [&](const Ty& type) {
                                  return type->application && type->kind == K::Union &&
                                         !variantLayout(type, fn.loc);
                              });
            if (!native &&
                (atomOperation || localInput || tupleBodies.contains(key) ||
                 inlineCallbackBody(fn) || callableUses.contains(key) || expandProducer(key, fn)))
                inlineBodies.emplace(key, &fn);
            else
                declare(module, fn);
        }
    }
}

std::optional<Emitter::BindVariant>
Emitter::bindPlan(const RuntimeNode& site, const RuntimeClauses& choices, const Ty& input,
                  const Ty& outputType, const std::string& tag, const TargetFunction& next,
                  std::string_view form) {
    auto shape = variantShape(input);
    if (!shape || shape->alternatives.size() != 2 || choices.size() != 2 ||
        resourceType(input) || resourceType(outputType) || next.external || next.key.second != 1)
        return {};
    unsigned hit = 2;
    for (unsigned i = 0; i < 2; ++i) {
        const auto& alt = shape->alternatives[i];
        if (alt.tuple && alt.tag == tag && alt.fields.size() == 1) {
            if (hit < 2)
                return {};
            hit = i;
        }
    }
    if (hit == 2 || !subtype(input->args[1 - hit], outputType))
        return {};
    const RuntimeClause* continuation{};
    for (const auto& clause : choices) {
        const auto& pattern = clause.patterns.front();
        if (pairPattern(pattern) && pattern->args.front()->text == tag &&
            pattern->args[1]->op == Op::Var && pattern->args[1]->binding &&
            subtype(input->args[hit], pattern->type))
            continuation = &clause;
    }
    if (!continuation || !equal(continuation->body.front()->type, outputType))
        return {};
    const auto& source = form == "hkt" && specialization.site ? specialization.site : site;
    auto callbackName = next.module + ":" + label(next.key);
    llvm::json::Array sequence{
        llvm::json::Object{{"op", "SwitchVariant"}, {"success", tag}},
        llvm::json::Object{{"op", "Project"}, {"tag", tag}, {"field", 2}},
        llvm::json::Object{{"op", "Call"}, {"target", callbackName}},
        llvm::json::Object{{"op", "Forward"}, {"narrow", "failure"}}};
    llvm::json::Object normalized{{"op", "BindVariant"},
                                  {"input", canonicalShape(input)},
                                  {"output", canonicalShape(outputType)},
                                  {"success", tag},
                                  {"next", callbackName},
                                  {"failure", "forward"},
                                  {"operations", std::move(sequence)}};
    binds.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                       {"source", source->loc.str()},
                                       {"value_id", source->valueId},
                                       {"form", std::string(form)},
                                       {"normalized", std::move(normalized)}});
    return BindVariant{source, input, outputType, hit, continuation};
}

std::optional<Emitter::BindVariant> Emitter::recognizeBind(const RuntimeNode& node, const Env& env) {
    if (!normalizeMonads || node->op != Op::Case || node->clauses.size() != 2 ||
        node->args.size() != 1 || !node->merges.empty() || !node->variant ||
        node->variant->op != VariantOp::Switch)
        return {};
    const auto& type = node->args.front()->type;
    auto input = variantShape(type);
    auto result = variantShape(node->type);
    if (!input || !result || input->alternatives.size() != 2 ||
        result->alternatives.size() != 2)
        return {};
    RuntimeNode success, failure, call;
    for (const auto& clause : node->clauses) {
        if (!clause.guards.empty() || clause.patterns.size() != 1 || clause.body.size() != 1)
            return {};
        const auto& pattern = clause.patterns.front();
        const auto& body = clause.body.front();
        if (pairPattern(pattern) && pattern->args[1]->op == Op::Var && body->op == Op::Call &&
            body->target && !body->target->external && body->args.size() == 1 &&
            forwards(pattern->args[1], body->args[0], env)) {
            success = pattern;
            call = body;
        } else if (forwards(pattern, body, env))
            failure = pattern;
        else
            return {};
    }
    if (!success || !failure || !equal(node->type, call->type) || mayWait(call))
        return {};

    // The success pattern must cover an entire arm, never a pre-bound
    // payload. The other arm must fit the result even when the success
    // payload changes representation. A partial ?= is an ordinary Case.
    const auto& tag = success->args[0]->text;
    bool matched{}, forwarded{};
    for (const auto& alternative : type->args) {
        auto item = variantAlternative(alternative);
        if (!item)
            return {};
        if (item->tuple && item->tag == tag && item->fields.size() == 1) {
            if (matched || !subtype(alternative, success->type))
                return {};
            matched = true;
        } else {
            if (forwarded || !subtype(alternative, failure->type) ||
                !subtype(alternative, node->type))
                return {};
            forwarded = true;
        }
    }
    if (!matched || !forwarded ||
        !std::ranges::any_of(result->alternatives, [&](const auto& alt) {
            return alt.tuple && alt.tag == tag && alt.fields.size() == 1;
        }))
        return {};
    return bindPlan(node, node->clauses, type, node->type, tag, *call->target,
                    node->text == "maybe" ? "maybe" : "case");
}

// The continuation refers only to checked runtime nodes. Its bindings are
// populated on the dominated success edge, after every actual (including a
// callback producer) has run. No new Core identities or contracts are made.
std::optional<Value> Emitter::lowerBind(const BindVariant& plan, const Values& inputs,
                                        const Env& outer, bool tail) {
    const auto& loc = plan.site->loc;
    const auto& clause = *plan.continuation;
    const auto& subject = inputs.front();
    const auto& other = plan.input->args[1 - plan.success];
    auto missed = variantAlternative(other);
    const bool status = subject.kind == Value::Result && missed && missed->tuple &&
                        missed->tag == "error" && missed->fields.size() == 1 &&
                        clause.patterns[0]->args[0]->text == "ok";
    Value logical = status ? subject : asVariant(subject, plan.input, loc);
    V* matched = status ? b.CreateIsNull(logical.data)
                        : b.CreateICmpEQ(logical.data, b.getInt32(plan.success));
    if (status && logical.fields.empty())
        matched = b.getFalse();

    auto success = [&]() -> std::optional<Value> {
        auto local = outer;
        const auto& fields = status ? logical.fields : logical.fields.at(plan.success).fields;
        const auto& payload = fields.at(status ? 0 : 1);
        if (!local.names.emplace(clause.patterns[0]->args[1]->binding, payload).second)
            reject(loc, "a bind cannot replace a pre-bound payload");
        if (clause.patterns.size() == 2 &&
            !local.names.emplace(clause.patterns[1]->binding, inputs.at(1)).second)
            reject(loc, "a bind cannot replace a pre-bound callback");
        if (!tail)
            return blockValue(clause.body, local);
        sequence(clause.body, local);
        return {};
    };
    auto failure = [&]() -> std::optional<Value> {
        auto narrowed = status ? Value{Value::Result, logical.data}
                               : logical.fields.at(1 - plan.success);
        narrowed.logical = other;
        if (!tail)
            return narrowed;
        finish(narrowed, loc);
        return {};
    };
    if (auto* condition = llvm::dyn_cast<llvm::ConstantInt>(matched))
        return condition->isOne() ? success() : failure();

    auto incoming = owners;
    auto* ok = block("bind.success");
    auto* forward = block("bind.forward");
    b.CreateCondBr(matched, ok, forward);
    b.SetInsertPoint(ok);
    auto returned = success();
    if (returned && owners != incoming)
        reject(loc, "a bind cannot change the cleanup set on only one edge");
    auto* from = b.GetInsertBlock();
    auto* join = returned ? block("bind.join") : nullptr;
    if (join)
        b.CreateBr(join);
    owners = incoming;
    b.SetInsertPoint(forward);
    auto forwarded = failure();
    owners = std::move(incoming);
    if (!returned)
        return forwarded;
    auto* failed = b.GetInsertBlock();
    b.CreateBr(join);
    b.SetInsertPoint(join);
    return mergeValues({*returned, *forwarded}, {from, failed}, plan.output, loc);
}
} // namespace ebi::aot
