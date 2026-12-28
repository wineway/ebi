#include "ebi/interface.hpp"
#include "initialization_values.hpp"

#include <algorithm>

namespace ebi {
namespace {
using namespace initialization;

// Retain separate facts across alternatives. In particular a bounds-error
// arm observes the original buffer, not a success image that later writes
// would have to undo. On very wide control flow, forget differing static
// facts in the excess alternatives. Every path still checks the actual
// initialized bitmap in the runtime.
struct Flow {
    std::vector<State> paths;
    static constexpr size_t maxPaths = 64;
    void add(State state) {
        if (paths.size() < maxPaths) {
            paths.push_back(std::move(state));
            return;
        }
        auto& last = paths.back();
        auto common = [](auto& a, const auto& b) {
            std::erase_if(a, [&](const auto& item) {
                auto it = b.find(item.first);
                return it == b.end() || it->second != item.second;
            });
        };
        common(last.buffers, state.buffers);
        common(last.bindings, state.bindings);
        common(last.facts, state.facts);
        if (last.checks != state.checks)
            last.checks.clear();
        for (size_t i = 0; i < last.operands.size(); ++i)
            if (last.operands[i] != state.operands.at(i))
                last.operands[i] = {};
        if (last.result != state.result)
            last.result = {};
    }
    void append(Flow other) {
        for (auto& path : other.paths)
            add(std::move(path));
    }
    static Flow one(State state, Value result = {}) {
        Flow out;
        state.result = std::move(result);
        out.add(std::move(state));
        return out;
    }
};

bool raw(const Node& x) {
    return x->op == Op::Call && !x->target && !x->erased && x->module == "ebi_mem" &&
           x->text == "alloc_uninit";
}

struct Analysis {
    size_t invocation{};
    size_t nextSymbol{};
    std::map<const Function*, std::vector<Values>> active;
    std::set<std::string> legacy;
    struct Summary {
        Values inputs, results, errors;
    };
    // Calls without a shared owner can be replayed from scalar results.
    // Include recursion depth and exception visibility in the context.
    std::map<std::tuple<const Function*, size_t, bool>, std::vector<Summary>> summaries;

    struct Frame {
        const Function& fn;
        Analysis& pass;
        size_t generation;
        Flow* failures{};

        void raise(State state, Value exception = {}) const {
            if (failures) {
                state.operands.clear();
                state.result = std::move(exception);
                failures->add(std::move(state));
            }
        }

        Flow sequence(const Nodes& xs, State state, bool collect = false) {
            Flow out = Flow::one(std::move(state));
            for (const auto& x : xs) {
                Flow step;
                for (auto& path : out.paths)
                    step.append(eval(x, std::move(path)));
                if (collect)
                    for (auto& path : step.paths)
                        path.operands.push_back(std::move(path.result));
                out = std::move(step);
            }
            return out;
        }

        // Evaluate guards with the ordinary evaluator. It sends exceptions to
        // the active handler, so only normal false results reach another test
        // sequence. Keep the refinements from each short-circuit path.
        Flow guards(const Clause& clause, State path, const State& outer, Flow& unmatched) {
            Flow pending;
            pending.add(std::move(path));
            if (clause.guards.empty())
                return pending;
            Flow accepted;
            for (const auto& row : clause.guards) {
                Flow rejected;
                for (const auto& test : row) {
                    Flow passed;
                    for (auto& candidate : pending.paths) {
                        auto results = eval(test, std::move(candidate));
                        for (auto& result : results.paths) {
                            auto yes = compare(result.result, Value::atom("true"));
                            if (yes == Match::Maybe) {
                                auto no = result;
                                assume(no, test, false);
                                rejected.add(std::move(no));
                                assume(result, test, true);
                            }
                            (yes == Match::No ? rejected : passed).add(std::move(result));
                        }
                    }
                    pending = std::move(passed);
                }
                accepted.append(std::move(pending));
                pending = std::move(rejected);
            }
            // Another clause sees the original scrutinee and outer names.
            // Keep facts about those names, but discard this pattern's locals.
            for (auto& rejected : pending.paths) {
                std::erase_if(rejected.bindings, [&](const auto& binding) {
                    return !outer.bindings.contains(binding.first);
                });
                rejected.result = outer.result;
                unmatched.add(std::move(rejected));
            }
            return accepted;
        }

        Flow select(const Clause& clause, const Values& input, State state, const Node& site,
                    Flow& unmatched) {
            State path = state;
            PatternMatch patterns;
            for (size_t j = 0; j < clause.patterns.size(); ++j) {
                // Earlier mismatches may have narrowed a named scrutinee.
                if (site && site->op == Op::Case && site->args[0]->op == Op::Var)
                    patterns.bind(path, clause.patterns[j], state.lookup(site->args[0]));
                else
                    patterns.bind(path, clause.patterns[j], j < input.size() ? input[j] : Value{});
            }
            if (patterns.outcome == Match::No) {
                unmatched.add(std::move(state));
                return {};
            }
            if (site && site->op == Op::Case && clause.patterns.size() == 1 &&
                (clause.patterns[0]->op == Op::Atom || clause.patterns[0]->op == Op::Int)) {
                auto literal = state.lookup(clause.patterns[0]);
                auto& scrutinee = site->args[0];
                path.constrain(scrutinee, literal, true);
                const bool booleanTag = literal.kind == Value::Atom &&
                                        (literal.name == "true" || literal.name == "false");
                if (booleanTag)
                    assume(path, scrutinee, literal.name == "true");
                if (patterns.outcome == Match::Maybe) {
                    state.constrain(scrutinee, literal, false);
                    if (booleanTag)
                        assume(state, scrutinee, literal.name == "false");
                }
            }
            auto selected = guards(clause, std::move(path), state, unmatched);
            if (patterns.outcome == Match::Maybe) {
                patterns.exclude(state);
                unmatched.add(std::move(state));
            }
            return selected;
        }

        Flow branches(const Clauses& clauses, const Values& input, State state,
                      const Node& site = {}, bool exhaustive = true) {
            Flow out, pending;
            pending.add(std::move(state));
            for (size_t i = 0; i < clauses.size() && !pending.paths.empty(); ++i) {
                const auto& clause = clauses[i];
                Flow unmatched;
                for (auto& candidate : pending.paths) {
                    auto selected = select(clause, input, std::move(candidate), site, unmatched);
                    for (auto& path : selected.paths) {
                        auto result = sequence(clause.body, std::move(path));
                        if (site)
                            for (auto& row : result.paths)
                                for (auto& merge : site->merges)
                                    if (auto src = merge.inputs.find(i); src != merge.inputs.end())
                                        if (auto v = row.bindings.find(src->second);
                                            v != row.bindings.end())
                                            row.bindings.insert_or_assign(merge.binding, v->second);
                        out.append(std::move(result));
                    }
                }
                pending = std::move(unmatched);
            }
            if (exhaustive)
                for (auto& remaining : pending.paths) {
                    // An unmatched handler propagates its original exception.
                    // case and try ... of retain the entire scrutinee, even
                    // after a nested field or a guard failed to match.
                    if (site && site->op == Op::Catch) {
                        auto exception = remaining.result;
                        raise(std::move(remaining), std::move(exception));
                        continue;
                    }
                    auto reason = Value::atom("function_clause");
                    if (site && site->op == Op::If)
                        reason = Value::atom("if_clause");
                    if (site && (site->op == Op::Case || site->op == Op::Try)) {
                        auto tag = site->op == Op::Case ? "case_clause" : "try_clause";
                        auto value = input.front();
                        if (site->op == Op::Case && site->args.front()->op == Op::Var)
                            value = remaining.lookup(site->args.front());
                        reason = Value::tuple({Value::atom(tag), value});
                    }
                    raise(std::move(remaining), Value::tuple({Value::atom("error"), reason, {}}));
                }
            return out;
        }

        Flow memory(const Node& x, const Values& args, State state) {
            const auto& name = x->text;
            if (name == "alloc" || name == "alloc_uninit") {
                // No allocation is published on the error edge.
                Flow out = Flow::one(state, Value::tuple({Value::atom("error"), {}}));
                Value handle;
                for (const auto& event : fn.contract->events)
                    if (event.action == Action::Acquire && event.valueId == x->valueId) {
                        handle.kind = Value::Handle;
                        handle.owner = {generation, event.resource};
                        state.buffers.emplace(handle.owner,
                                              Buffer{args.back().size, x->loc, raw(x)});
                        break;
                    }
                out.append(Flow::one(std::move(state), Value::tuple({Value::atom("ok"), handle})));
                return out;
            }
            if (name == "freeze") {
                if (auto* b = state.buffer(args[0]))
                    state.coverage(*b).entire(x->loc, "ebi_mem:freeze");
                return Flow::one(std::move(state), Value::fromType(x->type));
            }
            if (name != "read" && name != "write" && name != "copy" && name != "checked_sub" &&
                name != "checked_sub_mut")
                return Flow::one(std::move(state), Value::fromType(x->type));

            auto offset = args[1].size;
            auto count = args.back().size;
            bool copy = name == "copy";
            auto dest = copy ? args[3].size : offset;
            auto* source = state.buffer(args[0]);
            auto* target = copy ? state.buffer(args[2]) : source;
            auto from = source ? state.fit(*source, offset, count) : Bounds::Unknown;
            auto to = !copy    ? Bounds::In
                      : target ? state.fit(*target, dest, count)
                               : Bounds::Unknown;
            auto fit = std::max(from, to);
            Flow out;
            if (fit != Bounds::In) {
                auto failed = state;
                // A failed copy need not identify which operand was out of range.
                if (from == Bounds::Unknown && to == Bounds::In && source)
                    failed.record(*source, offset, count, Bounds::Out);
                if (to == Bounds::Unknown && from == Bounds::In && target)
                    failed.record(*target, dest, count, Bounds::Out);
                out.append(Flow::one(std::move(failed),
                                     Value::tuple({Value::atom("error"), Value::atom("bounds")})));
            }
            if (fit == Bounds::Out)
                return out;
            if (from == Bounds::Unknown && source)
                state.record(*source, offset, count, Bounds::In);
            if (to == Bounds::Unknown && target)
                state.record(*target, dest, count, Bounds::In);
            if (source && name != "write")
                state.coverage(*source).observe(x->loc, x->module + ":" + name, offset, count);

            Value result = Value::atom("ok");
            if (copy || name == "write") {
                if (target)
                    target->write(dest, count);
            } else {
                auto payload = name == "read" ? Value::scalar(count, Value::Bytes) : Value{};
                result = Value::tuple({result, payload});
            }
            out.append(Flow::one(std::move(state), std::move(result)));
            return out;
        }

        Flow invoke(const Node& x, const Function& target, const Values& args, State state) {
            bool old = fn.contract->initializedCalls.contains(x->valueId) ||
                       (target.module != fn.module && pass.legacy.contains(target.module));
            State callee;
            callee.facts = state.facts;
            callee.checks = state.checks;
            for (size_t i = 0; i < args.size(); ++i)
                args[i].visitOwners([&](Owner id) {
                    auto it = state.buffers.find(id);
                    if (it == state.buffers.end())
                        return;
                    if (old)
                        state.coverage(it->second)
                            .entire(x->args[i + (x->op == Op::Apply)]->loc,
                                    "legacy interface " + target.name());
                    callee.buffers.insert(*it);
                });

            auto& calls = pass.active[&target];
            if (old || target.external || !target.contract || target.clauses.empty() ||
                calls.size() >= 16 || std::ranges::find(calls, args) != calls.end()) {
                // An unmodeled mutation is checked on the actual generation.
                // Never report a known gap through a possible opaque writer.
                for (size_t i = 0; i < args.size(); ++i)
                    if (!target.contract || i >= target.contract->inputs.size() ||
                        target.contract->inputs[i].permission != Permission::Read)
                        args[i].visitOwners([&](Owner id) { state.buffers.erase(id); });
                if (!target.contract || target.contract->mayThrow)
                    raise(state);
                return Flow::one(std::move(state), Value::fromType(x->type));
            }

            const bool cacheable =
                callee.buffers.empty() && target.sig &&
                std::ranges::all_of(args,
                                    [](const auto& arg) {
                                        return arg.kind == Value::Atom ||
                                               (arg.kind == Value::Integer && arg.size.exact());
                                    }) &&
                !resourceType(target.sig->output) &&
                !std::ranges::any_of(target.sig->inputs, resourceType);
            auto& entries = pass.summaries[{&target, calls.size(), failures != nullptr}];
            if (cacheable) {
                auto cached = std::ranges::find(entries, args, &Summary::inputs);
                if (cached != entries.end()) {
                    for (auto& error : cached->errors)
                        raise(state, error);
                    Flow results;
                    for (auto& value : cached->results)
                        results.append(Flow::one(state, value));
                    return results;
                }
            }

            // The only shared state between caller and callee is the
            // store. Parameter bindings never leak between call frames.
            Flow failed;
            Frame child{target, pass, ++pass.invocation, failures ? &failed : nullptr};
            calls.push_back(args);
            auto paths = child.branches(target.clauses, args, std::move(callee));
            calls.pop_back();
            if (cacheable && entries.size() < Flow::maxPaths) {
                Summary entry{args, {}, {}};
                auto collect = [](Values& into, const Flow& from) {
                    for (auto& path : from.paths)
                        if (std::ranges::find(into, path.result) == into.end())
                            into.push_back(path.result);
                };
                collect(entry.results, paths);
                collect(entry.errors, failed);
                entries.push_back(std::move(entry));
            }
            auto restore = [&](State& path) {
                State restored = state;
                restored.facts = std::move(path.facts);
                restored.checks = std::move(path.checks);
                auto restoreOwner = [&](Owner id) {
                    if (auto it = path.buffers.find(id); it != path.buffers.end())
                        restored.buffers.insert_or_assign(id, it->second);
                    else
                        restored.buffers.erase(id);
                };
                for (const auto& arg : args)
                    arg.visitOwners(restoreOwner);
                path.result.visitOwners(restoreOwner);
                restored.result = std::move(path.result);
                return restored;
            };
            for (auto& path : failed.paths) {
                auto restored = restore(path);
                auto reason = std::move(restored.result);
                raise(std::move(restored), std::move(reason));
            }
            Flow out;
            for (auto& path : paths.paths)
                out.add(restore(path));
            return out;
        }

        Flow operation(const Node& x, Values args, State state) {
            if (x->op == Op::Tuple)
                return Flow::one(std::move(state), Value::tuple(std::move(args)));
            if (x->op == Op::Binary)
                return Flow::one(std::move(state), Value::literal(x));
            if (x->op == Op::Apply && args.front().closure) {
                auto closure = args.front().closure;
                args.erase(args.begin());
                auto caller = std::move(state.bindings);
                state.bindings = closure->captures;
                Flow failed;
                Frame child{closure->definer, pass, ++pass.invocation,
                            failures ? &failed : nullptr};
                auto paths = child.branches(closure->lambda->clauses, args, std::move(state));
                for (auto& path : paths.paths)
                    path.bindings = caller;
                for (auto& path : failed.paths) {
                    path.bindings = caller;
                    auto reason = std::move(path.result);
                    raise(std::move(path), std::move(reason));
                }
                return paths;
            }
            if (x->op == Op::Apply && args.front().target) {
                auto* target = args.front().target;
                args.erase(args.begin());
                return invoke(x, *target, args, std::move(state));
            }
            if (x->op == Op::Call) {
                if (x->target)
                    return invoke(x, *x->target, args, std::move(state));
                if (x->module == "ebi_mem" ||
                    (x->module == "ebi_slice" &&
                     (x->text == "checked_sub" || x->text == "checked_sub_mut")))
                    return memory(x, args, std::move(state));
                if (auto value = scalarBuiltin(x, args))
                    return Flow::one(std::move(state), std::move(*value));
                if (x->module.empty() || x->module == "erlang") {
                    if ((x->text == "error" || x->text == "exit" || x->text == "throw") &&
                        args.size() == 1) {
                        raise(std::move(state),
                              Value::tuple({Value::atom(x->text), args.front(), {}}));
                        return {};
                    }
                }
            }
            if (x->op == Op::BinaryOp || x->op == Op::Unary) {
                auto [value, failure] = scalarOp(x, args);
                if (failure != Match::No) {
                    // Divisor evaluation has already completed. Integer div
                    // and rem can now raise badarith only for a zero divisor.
                    // A floating-point quotient can also overflow.
                    auto failed = state;
                    if (failure == Match::Maybe && (x->text == "div" || x->text == "rem")) {
                        auto zero = Value::scalar(Extent::known(0));
                        failed.constrain(x->args[1], zero, true);
                        state.constrain(x->args[1], zero, false);
                    }
                    raise(std::move(failed),
                          Value::tuple({Value::atom("error"), Value::atom("badarith"), {}}));
                    if (failure == Match::Yes)
                        return {};
                }
                if (value.kind == Value::Unknown && x->type && subtype(base(x->type), boolean())) {
                    auto yes = state;
                    assume(yes, x, true);
                    assume(state, x, false);
                    if (yes.facts != state.facts || yes.bindings != state.bindings) {
                        auto out = Flow::one(std::move(yes), Value::atom("true"));
                        out.append(Flow::one(std::move(state), Value::atom("false")));
                        return out;
                    }
                }
                return Flow::one(std::move(state), std::move(value));
            }
            if (x->type && x->type->kind == K::Bottom) {
                raise(std::move(state));
                return {};
            }
            return Flow::one(std::move(state), Value::fromType(x->type));
        }

        Flow protect(const Node& x, State state) {
            const auto& xs = x->args;
            auto saved = state.operands;
            Flow failed, unhandled, out;
            auto* enclosing = failures;
            failures = &failed;
            auto normal = eval(xs.front(), std::move(state));
            failures = &unhandled;
            if (x->op == Op::Catch) {
                failures = enclosing;
                for (auto& path : failed.paths) {
                    path.operands = saved;
                    // Erlang catch returns a thrown value unchanged. Errors
                    // and exits yield an EXIT pair, never a bare ok atom.
                    auto error = std::move(path.result);
                    path.result = {};
                    if (error.kind == Value::Tuple && error.fields.size() == 3) {
                        auto& fields = error.fields;
                        if (fields[0].name == "throw")
                            path.result = fields[1];
                        else if (fields[0].name == "error" || fields[0].name == "exit")
                            path.result = Value::tuple(
                                {Value::atom("EXIT"), fields[0].name == "error"
                                                          ? Value::tuple({fields[1], fields[2]})
                                                          : fields[1]});
                    }
                    normal.add(std::move(path));
                }
                return normal;
            }
            if (x->clauses.empty())
                out = std::move(normal);
            else
                for (auto& path : normal.paths) {
                    Values input{path.result};
                    out.append(branches(x->clauses, input, std::move(path), x));
                }
            for (auto& path : failed.paths) {
                path.operands = saved;
                Values input{path.result};
                out.append(branches(xs[1]->clauses, input, std::move(path), xs[1]));
            }
            failures = enclosing;
            auto cleanup = [&](Flow paths) {
                if (xs.size() <= 2)
                    return paths;
                Flow results;
                for (auto& path : paths.paths) {
                    auto value = std::move(path.result);
                    path.operands = saved;
                    auto after = eval(xs[2], std::move(path));
                    for (auto& done : after.paths) {
                        done.result = value;
                        results.add(std::move(done));
                    }
                }
                return results;
            };
            auto escaping = cleanup(std::move(unhandled));
            if (enclosing)
                for (auto& path : escaping.paths) {
                    auto reason = std::move(path.result);
                    raise(std::move(path), std::move(reason));
                }
            return cleanup(std::move(out));
        }

        Flow eval(const Node& x, State state) {
            if (!x || (x->erased && !x->preserveEvaluation))
                return Flow::one(std::move(state));
            const auto& xs = x->args;
            switch (x->op) {
            case Op::Var:
            case Op::Int:
            case Op::Float:
            case Op::Atom: {
                auto v = state.lookup(x);
                return Flow::one(std::move(state), std::move(v));
            }
            case Op::Ref: {
                Value v;
                v.kind = Value::Callback;
                v.target = x->target;
                return Flow::one(std::move(state), std::move(v));
            }
            case Op::Block:
                return sequence(xs, std::move(state));
            case Op::Match: {
                auto rhs = eval(xs[1], std::move(state));
                Flow out;
                for (auto& path : rhs.paths) {
                    std::optional<State> original;
                    if (failures)
                        original = path;
                    PatternMatch pattern;
                    pattern.bind(path, xs[0], path.result);
                    auto match = pattern.outcome;
                    bool literal = xs[0]->op == Op::Atom || xs[0]->op == Op::Int;
                    if (match != Match::Yes && original) {
                        auto failed = std::move(*original);
                        pattern.exclude(failed);
                        if (match == Match::Maybe && literal) {
                            auto expected = failed.lookup(xs[0]);
                            failed.constrain(xs[1], expected, false);
                            failed.constrain(failed.result, expected, false,
                                             xs[1]->type && subtype(base(xs[1]->type), boolean()));
                        }
                        auto reason = Value::tuple({Value::atom("badmatch"), failed.result});
                        raise(std::move(failed),
                              Value::tuple({Value::atom("error"), std::move(reason), {}}));
                    }
                    if (match != Match::No) {
                        if (match == Match::Maybe && literal) {
                            path.result = path.lookup(xs[0]);
                            path.constrain(xs[1], path.result, true);
                        }
                        out.add(std::move(path));
                    }
                }
                return out;
            }
            case Op::Case: {
                auto scrutinee = eval(xs[0], std::move(state));
                Flow out;
                for (auto& path : scrutinee.paths) {
                    Values input{path.result};
                    out.append(branches(x->clauses, input, std::move(path), x));
                }
                return out;
            }
            case Op::If:
                return branches(x->clauses, {}, std::move(state), x);
            case Op::Receive: {
                if (xs.empty())
                    return branches(x->clauses, {}, std::move(state), x, false);
                auto timeout = eval(xs[0], std::move(state));
                Flow out;
                for (auto& path : timeout.paths) {
                    out.append(branches(x->clauses, {}, path, x, false));
                    out.append(eval(xs[1], std::move(path)));
                }
                return out;
            }
            case Op::Try:
            case Op::Catch:
                return protect(x, std::move(state));
            case Op::Comprehension: {
                auto out = Flow::one(state);
                auto qualifiers = sequence(Nodes(xs.begin() + 1, xs.end()), std::move(state));
                for (auto& path : qualifiers.paths)
                    out.append(eval(xs.front(), std::move(path)));
                return out;
            }
            case Op::Lambda: {
                Frame local{fn, pass, ++pass.invocation};
                local.branches(x->clauses, {}, state);
                Value callback;
                callback.kind = Value::Callback;
                callback.closure = std::make_shared<Closure>(fn, x, state.bindings);
                return Flow::one(std::move(state), std::move(callback));
            }
            case Op::BinaryOp:
                if (x->text == "andalso" || x->text == "orelse") {
                    auto left = eval(xs[0], std::move(state));
                    Flow out;
                    for (auto& path : left.paths) {
                        auto shorted = compare(
                            path.result, Value::atom(x->text == "andalso" ? "false" : "true"));
                        if (shorted != Match::No) {
                            auto skipped = path;
                            assume(skipped, xs[0], x->text == "orelse");
                            skipped.result = Value::atom(x->text == "orelse" ? "true" : "false");
                            out.add(std::move(skipped));
                        }
                        if (shorted != Match::Yes) {
                            assume(path, xs[0], x->text == "andalso");
                            out.append(eval(xs[1], std::move(path)));
                        }
                    }
                    return out;
                }
                break;
            default:
                break;
            }

            // Finish every operand before exposing any of them at a call
            // boundary, including arguments to an older checked interface.
            size_t base = state.operands.size();
            auto results = sequence(xs, std::move(state), true);
            Flow out;
            for (auto& path : results.paths) {
                Values args;
                auto first = path.operands.begin() + base;
                std::move(first, path.operands.end(), std::back_inserter(args));
                path.operands.resize(base);
                out.append(operation(x, std::move(args), std::move(path)));
            }
            return out;
        }
    };

    Value inputValue(const Ty& type) {
        auto t = base(type);
        if (t->kind == K::Product) {
            Values fields;
            for (auto& item : t->args)
                fields.push_back(inputValue(item));
            return Value::tuple(std::move(fields));
        }
        auto v = Value::fromType(t);
        if (!v.size.exact() && (v.kind == Value::Integer || v.kind == Value::Bytes ||
                                (v.kind == Value::Unknown && subtype(t, boolean()))))
            v.size.symbol = ++nextSymbol;
        return v;
    }

    void analyze(const Function& fn) {
        if (!fn.contract || fn.external)
            return;
        Frame frame{fn, *this, ++invocation};
        Values params;
        if (fn.sig)
            for (auto& input : fn.sig->inputs)
                params.push_back(inputValue(input));
        active[&fn].push_back(params);
        frame.branches(fn.clauses, params, {});
        active[&fn].pop_back();
    }
};

} // namespace

void checkInitialization(Program& program) {
    auto& legacy = program.packages->legacyBufferInputs;
    for (const auto& package : program.packages->imports)
        for (const auto& name : package.modules)
            if (!package.summary.contains("\n    buffer-input-v1 \"" + name + ":"))
                legacy.insert(name);

    // An actual raw operation always needs the new contract, even if the
    // package claimed to be old. Full signatures and argument positions
    // are independently reconstructed by verifyInterfaces.
    std::set<const Function*> roots;
    for (const auto* fn : program.order)
        walk(fn->clauses, [&](const Node& x) {
            if (raw(x)) {
                roots.insert(fn);
                legacy.erase(fn->module);
            }
        });

    if (!legacy.empty()) {
        for (auto* fn : program.order) {
            std::set<unsigned> sites;
            walk(fn->clauses, [&](const Node& x) {
                if (x->op == Op::Call && x->target && x->target->module != fn->module &&
                    legacy.contains(x->target->module) &&
                    std::ranges::any_of(
                        x->args, [](const Node& arg) { return containsByteBuffer(arg->type); }))
                    sites.insert(x->valueId);
            });
            if (!sites.empty()) {
                auto checked = std::make_shared<FunctionContract>(*fn->contract);
                checked->initializedCalls = std::move(sites);
                fn->contract = std::move(checked);
            }
        }
    }
    if (roots.empty())
        return;
    // A caller may provide the only constant size, even through scalar
    // wrappers which have no resource events themselves.
    std::map<const Function*, std::set<const Function*>> callers;
    for (auto* fn : program.order)
        walk(fn->clauses, [&](const Node& x) {
            if (x->target)
                callers[x->target].insert(fn);
        });
    std::vector<const Function*> work(roots.begin(), roots.end());
    while (!work.empty()) {
        auto* fn = work.back();
        work.pop_back();
        for (auto* caller : callers[fn])
            if (roots.insert(caller).second)
                work.push_back(caller);
    }
    Analysis pass;
    pass.legacy = legacy;
    for (auto* fn : program.order)
        if (roots.contains(fn))
            pass.analyze(*fn);
}
} // namespace ebi
