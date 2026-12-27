#include "rocq_storage.hpp"

#include "ebi/contracts.hpp"
#include "ebi/flow.hpp"
#include "ebi/heap.hpp"
#include "ebi/layout.hpp"
#include "ebi/rocq.hpp"
#include "ebi/updates.hpp"

#include <algorithm>
#include <sstream>

namespace ebi::rocq {
namespace {
// Layout identity in ordinary type equality refers to a declaration. At
// the erasure boundary compare that declaration's field data as well.
bool sameType(const Ty& a, const Ty& b) {
    if (a == b)
        return true;
    if (!equal(a, b))
        return false;
    if (a->layout != b->layout) {
        if (!a->layout || !b->layout || a->layout->fieldNames != b->layout->fieldNames ||
            !std::ranges::equal(a->layout->fieldStorage, b->layout->fieldStorage, equal))
            return false;
    }
    return std::ranges::equal(a->args, b->args, sameType);
}

bool sameMode(const ParameterContract& a, const ParameterContract& b) {
    return sameType(a.type, b.type) && a.permission == b.permission && a.local == b.local &&
           a.once == b.once && a.explicitMode == b.explicitMode;
}

auto selection(const MemoryPlan& p) {
    return std::tuple{p.model,   p.function, p.allocation, p.valueId, p.resource,
                      p.success, p.failure,  p.wordBits,   p.dropped, p.release};
}

// Freeze the exact tree inspected by the template recognizer. All selected
// functions are first order, with no ghost arguments, guards or erased calls.
// Child counts, clause boundaries and fresh binding IDs distinguish different
// programs with the same linear sequence of effects.
struct Operation {
    Op op;
    Loc loc;
    std::string module, text;
    unsigned id, binding;
    size_t arity;
    Ty type;
    std::vector<std::tuple<Loc, size_t, size_t>> branches;
    std::optional<std::tuple<std::string, Key, bool, bool>> target;
    bool operator==(const Operation& o) const {
        return op == o.op && loc == o.loc && module == o.module && text == o.text && id == o.id &&
               binding == o.binding && arity == o.arity && sameType(type, o.type) &&
               branches == o.branches && target == o.target;
    }
};

struct Body {
    std::string module;
    Key key, runtimeKey;
    Loc loc;
    bool exported, checked;
    Types inputs;
    Ty output;
    std::vector<Operation> operations;
    FunctionContract expected;
    std::map<std::string, std::vector<Loc>> requirements;

    template <class Term>
    void record(const Term& x, bool full = false) {
        constexpr bool lowered = std::is_same_v<Term, RuntimeNode>;
        auto reject = [&](std::string message) {
            fail(x ? x->loc : loc,
                 (lowered ? "E_MEMORY_LOWERING: " : "E_MEMORY_UNSUPPORTED: ") + message);
        };
        if (!x || !x->valueId || x->stack || !x->merges.empty() ||
            (x->op != Op::Case && !x->clauses.empty()) ||
            (x->op != Op::Call && (!x->module.empty() || x->target)))
            reject("invalid storage operation or unexpected control flow");
        Operation item{x->op,      x->loc,     x->module,      x->text,
                       x->valueId, x->binding, x->args.size(), x->type};
        if constexpr (lowered) {
            if (x->fullExpression != full || x->tail || !x->captures.empty() ||
                x->maySuspend != (x->op == Op::Call) ||
                x->mayThrow != (x->op != Op::Var && x->op != Op::Atom && x->op != Op::Int))
                reject("changed evaluation boundary");
            if (x->target)
                item.target.emplace(x->target->module, x->target->key, x->target->checked,
                                    x->target->external);
        } else {
            if (x->erased || x->arenaIntrinsic || x->moduleVariable || x->abstractCall || x->origin)
                reject("erased, dynamic or untrusted storage operation");
            if (x->target)
                item.target.emplace(x->target->module, x->target->runtimeKey(),
                                    x->target->checkedExport, x->target->external);
            if (x->type)
                item.type = erasedType(x->type);
        }
        for (auto& row : x->clauses) {
            if (!row.guards.empty())
                reject("unmodeled guard in storage plan");
            item.branches.emplace_back(row.loc, row.patterns.size(), row.body.size());
        }
        operations.push_back(std::move(item));
        if (x->op == Op::Match && x->args.size() == 2) {
            record(x->args[1]);
            record(x->args[0]);
        } else
            for (auto& arg : x->args)
                record(arg, x->op == Op::Block);
        for (auto& row : x->clauses)
            clause(row);
    }
    void clause(const auto& row) {
        for (auto& p : row.patterns)
            record(p);
        for (auto& x : row.body)
            record(x, true);
    }
};

bool simple(const FunctionContract& c) {
    return !c.directForward && c.forwardDrops.empty() && c.argumentCleanups.empty() &&
           c.boundCleanups.empty() && c.pendingCleanups.empty() && !c.validateResult;
}

std::string naturals(const std::vector<unsigned>& values) {
    // Only integers generated by the compiler may enter Gallina terms.
    std::string out;
    for (auto value : values)
        out += "(cons " + std::to_string(value) + " ";
    return out + "(@nil nat)" + std::string(values.size(), ')');
}

std::string nameTerm(const std::string& name) {
    std::vector<unsigned> bytes;
    for (unsigned char c : name)
        bytes.push_back(c);
    return naturals(bytes);
}
} // namespace

struct StorageTrace {
    std::vector<Body> functions;
    decltype(selection(MemoryPlan{})) selected;
    unsigned acquire{}, read{}, write{}, consume{};
    uint64_t amount{};
    size_t input{};
    std::string layout, identity;
    std::optional<unsigned> field;
    bool moved{};
};

namespace {
class Recognizer {
    const Program& program;
    MemoryPlan plan;
    StorageTrace trace;
    mutable std::set<unsigned> declared;

    [[noreturn]] void unsupported(const Loc& loc, const std::string& message) const {
        fail(loc, "E_MEMORY_UNSUPPORTED: " + plan.name() + " " + message);
    }
    void require(bool ok, const Loc& loc, const std::string& why) const {
        if (!ok)
            unsupported(loc, why);
    }
    void proof(bool ok, const Loc& loc, const std::string& why) const {
        if (!ok)
            fail(loc, "E_MEMORY_PROOF: " + plan.name() + " " + why);
    }

    const Clause& function(const Function& f, unsigned arity) {
        require(f.sig && f.contract && !f.pure() && !f.external && f.sig->inputs.size() == arity &&
                    f.clauses.size() == 1 && f.clauses[0].patterns.size() == arity &&
                    f.clauses[0].guards.empty(),
                f.loc, "requires one unguarded runtime clause");
        auto& c = f.clauses.front();
        auto& contract = *f.contract;
        proof(simple(contract), f.loc, "unsupported owner transfer or additional cleanup");
        Body body{f.module,   f.key,           f.runtimeKey(), f.loc,
                  f.exported, f.checkedExport, f.sig->inputs,  f.sig->output,
                  {},         contract,        f.requirements};
        body.clause(c);
        std::set<unsigned> ids, bindings;
        for (auto& item : body.operations)
            require(ids.insert(item.id).second, item.loc, "duplicated operation identity");
        for (auto& arg : c.patterns) {
            variable(arg);
            require(bindings.insert(arg->binding).second, arg->loc, "repeated parameter");
        }
        trace.functions.push_back(std::move(body));
        return c;
    }

    void shape(const Node& x, Op op, size_t arity) const {
        require(x->op == op && x->args.size() == arity, x->loc, "unexpected operation or arity");
    }
    void variable(const Node& x, const Node& expected = {}) const {
        shape(x, Op::Var, 0);
        if (!expected)
            require(declared.insert(x->binding).second, x->loc, "binding is not fresh");
        require(x->binding &&
                    (!expected || (x->binding == expected->binding && x->text == expected->text)),
                x->loc, "wrong input, object or snapshot binding");
    }
    void atomIs(const Node& x, std::string_view value) const {
        shape(x, Op::Atom, 0);
        require(x->text == value, x->loc, "unexpected result tag");
    }
    void call(const Node& x, std::string_view module, std::string_view name, unsigned arity) const {
        shape(x, Op::Call, arity);
        require(!x->target && x->module == module && x->text == name, x->loc,
                "requires the checked " + std::string(module) + ":" + std::string(name) +
                    " operation");
    }
    uint64_t literal(const Node& x) const {
        shape(x, Op::Int, 0);
        mpz_class value(x->text);
        require(equal(x->type, integer(value)) && value >= 0 && value.fits_sint_p(), x->loc,
                "expected a bounded natural literal");
        return value.get_ui();
    }
    uint64_t writeOffset(const Node& x) const {
        require(x->op == Op::Int && x->args.empty(), x->loc,
                "write offset requires a nonnegative integer literal");
        // Independently recover the exact typed value, including on hosts
        // where unsigned long is narrower than the resource ABI.
        proof(x->type && x->type->kind == K::Integer && x->type->name == x->text, x->loc,
              "write offset differs from its checked type");
        auto value = *lower(x->type);
        require(value >= 0 && mpz_sizeinbase(value.get_mpz_t(), 2) <= 64, x->loc,
                "write offset must be in 0..18446744073709551615");
        uint64_t result{};
        mpz_export(&result, nullptr, 1, sizeof(result), 0, 0, value.get_mpz_t());
        return result;
    }
    const Node& pair(const Node& x, std::string_view tag) const {
        shape(x, Op::Tuple, 2);
        atomIs(x->args[0], tag);
        return x->args[1];
    }

    // Check both the new conditional pattern and its explicit case form.
    // A catch-all before the success branch would make success unreachable.
    const Clause& split(const Node& choice, bool allocation) {
        shape(choice, Op::Case, 1);
        require(choice->clauses.size() == 2, choice->loc, "expected exactly two result paths");
        for (auto& row : choice->clauses)
            require(row.patterns.size() == 1, row.loc, "expected a single result pattern");
        auto first = choice->clauses.front().patterns.front();
        const bool errorFirst = allocation && first->op == Op::Tuple && first->args.size() == 2 &&
                                first->args[0]->op == Op::Atom && first->args[0]->text == "error";
        auto& good = choice->clauses[errorFirst ? 1 : 0];
        auto& bad = choice->clauses[errorFirst ? 0 : 1];
        auto& pattern = bad.patterns.front();
        require(bad.body.size() == 1, bad.loc, "extra effects on the failure path");
        if (allocation && pattern->op == Op::Tuple) {
            auto& reason = pair(pattern, "error");
            variable(reason);
            variable(pair(bad.body.front(), "error"), reason);
        } else {
            variable(pattern);
            variable(bad.body.front(), pattern);
        }
        if (allocation) {
            variable(pair(good.patterns.front(), "ok"));
            plan.success = good.patterns.front()->valueId;
            plan.failure = pattern->valueId;
        } else
            atomIs(good.patterns.front(), "ok");
        return good;
    }

    void anchor(const Node& x) {
        plan.allocation = x->loc;
        plan.valueId = x->valueId;
    }
    ResourceId event(const FunctionContract& c, size_t i, Action action, const Node& term,
                     ResourceId resource = 0) const {
        proof(i < c.events.size(), term->loc, "missing ownership event");
        auto& e = c.events[i];
        proof(e.action == action && e.valueId == term->valueId && e.loc == term->loc &&
                  e.resource && (!resource || e.resource == resource),
              term->loc, "ownership event differs from the actual operation");
        return e.resource;
    }
    void count(const FunctionContract& c, size_t n, size_t drops) const {
        proof(c.events.size() == n && c.cleanups.size() == drops, plan.function->loc,
              "missing, duplicated or unexpected ownership event or cleanup");
    }
    void cleanup(const FunctionContract& c, size_t i, const Node& subject, ResourceId id,
                 bool tagged, bool exception, bool forwarded = false) const {
        event(c, i, Action::Drop, subject, id);
        auto it = c.cleanups.find(subject->valueId);
        proof(it != c.cleanups.end() && it->second.size() == 1, subject->loc,
              "missing or duplicated cleanup");
        auto& drop = it->second.front();
        Path path = tagged ? Path{{1, 2, "ok"}} : Path{};
        auto paths = forwarded ? std::vector<Path>{{}} : std::vector<Path>{};
        proof(drop.resource == id && drop.path == path && drop.exceptionOnly == exception &&
                  !drop.immediate && drop.forwarded == paths && drop.binding.empty() &&
                  drop.existing.empty(),
              subject->loc, "cleanup does not match the checked owner, projection or exit");
    }

    void write(const Function& f, const Clause& c) {
        auto& contract = *f.contract;
        const bool cell = plan.model == MemoryModel::CellReplace;
        require(contract.update && contract.update->cell == cell && c.body.size() >= 2 &&
                    contract.update->steps.size() == 1 && contract.update->writesOnReturn &&
                    contract.update->oldPayload == OldPayload::None &&
                    contract.update->result == UpdateSource::Input &&
                    !contract.update->unknownCalls,
                f.loc, "requires a single checked write followed by direct owner return");
        auto& relation = *contract.update;
        proof(relation.input < 2 && contract.inputs.size() == 2, f.loc, "wrong input index");
        auto& owner = contract.inputs[relation.input];
        auto type = base(f.sig->inputs[relation.input]);
        trace.input = relation.input + 1;
        const size_t second = 1 - relation.input;
        auto& b = c.patterns[relation.input];
        auto& data = c.patterns[second];
        proof(owner.permission == Permission::Own && owner.explicitMode && !owner.local &&
                  contract.output.permission == Permission::Own && !contract.output.local &&
                  sameType(base(owner.type), type) && sameType(base(f.sig->output), type),
              f.loc, "wrong ownership or result type");
        if (cell) {
            require(heapCell(type) && sameType(type->args.front(), f.sig->inputs[second]), f.loc,
                    "expected a unique cell and a replacement of the same type");
            descriptor(type->args.front(), b->loc);
        } else
            require(f.sig->inputs[second]->kind == K::Binary, f.loc,
                    "expected a buffer and binary");
        std::map<unsigned, Node> aliases;
        std::map<std::string, unsigned> current;
        for (auto& p : c.patterns) {
            aliases.emplace(p->binding, p);
            current.emplace(p->text, p->binding);
        }
        auto same = [&](const Node& x, const Node& expected) {
            require(x->op == Op::Var && x->args.empty() && aliases.contains(x->binding) &&
                        aliases.at(x->binding) == expected && current.contains(x->text) &&
                        current.at(x->text) == x->binding && sameType(x->type, expected->type),
                    x->loc, "changed input or result source");
        };
        for (size_t i = 0; i + 1 < c.body.size(); ++i) {
            auto& step = c.body[i];
            shape(step, Op::Match, 2);
            auto& lhs = step->args[0];
            auto& rhs = step->args[1];
            if (step->text == ":=") {
                auto prior = current.find(step->versionOf);
                require(prior != current.end() && aliases.at(prior->second) == data &&
                            rhs->op == Op::Var && aliases.contains(rhs->binding) &&
                            aliases.at(rhs->binding) == data,
                        step->loc, "version binding must alias the new-value parameter");
            } else
                require(step->versionOf.empty(), step->loc, "unexpected version binding");
            if (rhs->op == Op::Var && aliases.contains(rhs->binding)) {
                variable(lhs);
                auto& source = aliases.at(rhs->binding);
                same(rhs, source);
                // The right side sees the old version. Retire its name only
                // after checking the source and keep the new ID distinct.
                if (!step->versionOf.empty())
                    current.erase(step->versionOf);
                require(sameType(lhs->type, source->type) &&
                            aliases.emplace(lhs->binding, source).second &&
                            current.emplace(lhs->text, lhs->binding).second,
                        step->loc, "changed alias type or repeated alias binding");
                continue;
            }
            atomIs(lhs, "ok");
            if (cell)
                call(rhs, "ebi_heap", "store", 2);
            else {
                call(rhs, "ebi_mem", "write", 3);
                trace.amount = writeOffset(rhs->args[1]);
            }
            same(rhs->args.front(), b);
            same(rhs->args.back(), data);
            UpdateStep expected{rhs->loc, rhs->valueId, rhs->module + ":" + rhs->text,
                                UpdateSource::Input};
            for (auto& arg : rhs->args)
                expected.arguments.push_back(arg->valueId);
            proof(!trace.write && relation.steps.front() == expected, rhs->loc,
                  "missing, changed or repeated write");
            anchor(rhs);
            trace.write = rhs->valueId;
            plan.resource = event(contract, 0, Action::Acquire, b);
            event(contract, 1, Action::Write, rhs->args[0], plan.resource);
        }
        same(c.body.back(), b);
        CheckedWrite expected{second, trace.write, c.body.back()->valueId, b->valueId,
                              cell ? 0 : trace.amount};
        if (cell) {
            expected.identity = trace.identity;
            expected.widths = heapWidths(f.sig->inputs[second]);
        }
        proof(trace.write && relation.checkedWrite == expected, f.loc,
              "wrong write, return or cleanup");
        cleanup(contract, 2, b, plan.resource, false, true, true);
        event(contract, 3, Action::Return, c.body.back(), plan.resource);
        count(contract, 4, 1);
        plan.success = expected.result;
        plan.failure = expected.cleanup;
    }

    void encode(const Function& f, const Clause& c) {
        auto& contract = *f.contract;
        require(f.sig->inputs.front()->kind == K::Binary && c.body.size() == 1, f.loc,
                "expected one binary argument and a single allocation case");
        auto& choice = c.body.front();
        auto& ok = split(choice, true);
        auto& alloc = choice->args.front();
        call(alloc, "ebi_mem", "alloc", 1);
        anchor(alloc);
        trace.acquire = plan.valueId;
        trace.amount = literal(alloc->args.front());
        auto& pattern = ok.patterns.front();
        auto& b = pattern->args[1];
        require(ok.body.size() == 1, ok.loc, "expected write case");
        auto& inner = ok.body.front();
        auto& success = split(inner, false);
        auto& op = inner->args.front();
        call(op, "ebi_mem", "write", 3);
        variable(op->args[0], b);
        require(literal(op->args[1]) == 0, op->loc, "expected write at offset zero");
        variable(op->args[2], c.patterns[0]);
        trace.write = op->valueId;
        require(success.body.size() == 1, success.loc, "expected one successful result");
        auto& freeze = pair(success.body.front(), "ok");
        call(freeze, "ebi_mem", "freeze", 1);
        variable(freeze->args[0], b);
        trace.consume = freeze->valueId;
        plan.resource = event(contract, 0, Action::Acquire, alloc);
        event(contract, 1, Action::Write, op->args[0], plan.resource);
        event(contract, 2, Action::Move, freeze->args[0], plan.resource);
        cleanup(contract, 3, pattern, plan.resource, true, false);
        count(contract, 4, 1);
    }

    void descriptor(const Ty& t, const Loc& loc) {
        checkHeapStorage(t, loc);
        auto format = solveLayout(t, layoutAbi(program.wordBits, program.layoutAbiName), loc);
        trace.identity = heapIdentity(t);
        std::vector<unsigned> widths, offsets;
        for (auto ch : heapWidths(t))
            widths.push_back(ch - '0');
        for (auto& [name, offset] : format.offsets) {
            require(offset.fits_uint_p(), loc, "field offset outside this proof fragment");
            offsets.push_back(offset.get_ui());
        }
        if (t->kind != K::Product)
            offsets.push_back(0);
        require(format.size.fits_uint_p(), loc, "payload outside this proof fragment");
        trace.amount = format.size.get_ui();
        trace.layout = "(EbiStorage.Layout " + nameTerm(trace.identity) + " " + naturals(widths) +
                       " " + naturals(offsets) + " " + std::to_string(format.alignment) + " " +
                       format.size.get_str() + ")";
    }

    // The optional Move call is part of the proof scope. Re-read its body,
    // owner handoff and exceptional destructor. An identical signature alone
    // does not establish a store or prove the returned cell's identity.
    void replacement(const Node& rhs, const Node& b, const Node& input, const Ty& cell) {
        shape(rhs, Op::Call, 2);
        require(rhs->target && rhs->target != plan.function, rhs->loc, "unknown replacement");
        variable(rhs->args[0], b);
        variable(rhs->args[1], input);
        auto& f = *rhs->target;
        auto& c = function(f, 2);
        auto& contract = *f.contract;
        require(c.body.size() == 2 && contract.inputs.size() == 2 &&
                    contract.inputs[0].permission == Permission::Own &&
                    equal(base(f.sig->inputs[0]), cell) && equal(f.sig->inputs[1], input->type) &&
                    equal(base(f.sig->output), cell),
                f.loc, "invalid replacement contract");
        shape(c.body[0], Op::Match, 2);
        atomIs(c.body[0]->args[0], "ok");
        auto& op = c.body[0]->args[1];
        call(op, "ebi_heap", "store", 2);
        variable(op->args[0], c.patterns[0]);
        variable(op->args[1], c.patterns[1]);
        variable(c.body[1], c.patterns[0]);
        auto resource = event(contract, 0, Action::Acquire, c.patterns[0]);
        event(contract, 1, Action::Write, op->args[0], resource);
        cleanup(contract, 2, c.patterns[0], resource, false, true, true);
        event(contract, 3, Action::Return, c.body[1], resource);
        count(contract, 4, 1);
        trace.write = op->valueId;
        trace.moved = true;
    }

    void fieldUpdate(const Node& expression, const Node& old, const Node& input,
                     const Ty& payload) {
        shape(expression, Op::Block, 2);
        auto& saved = expression->args[0];
        shape(saved, Op::Match, 2);
        auto& tmp = saved->args[0];
        variable(tmp);
        variable(saved->args[1], old);
        auto& rebuilt = expression->args[1];
        shape(rebuilt, Op::Tuple, payload->args.size());
        atomIs(rebuilt->args[0], payload->args[0]->name);
        for (unsigned i = 1; i < rebuilt->args.size(); ++i) {
            auto& field = rebuilt->args[i];
            if (field->op == Op::Var) {
                variable(field, input);
                require(!trace.field &&
                            equal(base(input->type), payload->layout->fieldStorage.at(i - 1)),
                        field->loc, "expected one changed field with its declared machine type");
                trace.field = i - 1;
            } else {
                call(field, "erlang", "element", 2);
                require(literal(field->args[0]) == i + 1, field->loc, "changed field projection");
                variable(field->args[1], tmp);
            }
        }
        require(trace.field.has_value(), expression->loc, "missing field update");
    }

    void swap(const Function& f, const Clause& c) {
        auto& contract = *f.contract;
        require(c.body.size() == 1, f.loc, "expected one allocation case");
        auto& choice = c.body.front();
        auto& ok = split(choice, true);
        auto& alloc = choice->args.front();
        call(alloc, "ebi_heap", "alloc", 1);
        anchor(alloc);
        trace.acquire = alloc->valueId;
        variable(alloc->args[0], c.patterns[0]);
        auto& input = c.patterns[1];
        auto payload = heapPayload(alloc->type, {}, true);
        require(payload && equal(payload, base(f.sig->inputs[0])), alloc->loc,
                "unexpected cell layout");
        descriptor(payload, alloc->loc);
        bool record = payload->kind == K::Product;
        require(ok.body.size() == 3 || (!record && ok.body.size() == 4), ok.loc,
                "expected load, store and take");
        auto& pattern = ok.patterns.front();
        auto& b = pattern->args[1];
        require(heapCell(base(b->type)) && equal(base(b->type)->args.front(), payload), b->loc,
                "wrong owner type");
        auto& load = ok.body[0];
        shape(load, Op::Match, 2);
        auto& old = load->args[0];
        variable(old);
        auto& read = load->args[1];
        call(read, "ebi_heap", "load", 1);
        variable(read->args[0], b);
        trace.read = read->valueId;
        auto& store = ok.body[1];
        shape(store, Op::Match, 2);
        auto& op = store->args[1];
        auto& lhs = store->args[0];
        Node current = b;
        if (!record)
            require(equal(payload, base(f.sig->inputs[1])), input->loc,
                    "expected matching scalar input types");
        if (op->target && !record) {
            variable(lhs);
            replacement(op, b, input, base(b->type));
            current = lhs;
        } else {
            atomIs(lhs, "ok");
            call(op, "ebi_heap", "store", 2);
            variable(op->args[0], b);
            if (record)
                fieldUpdate(op->args[1], old, input, payload);
            else
                variable(op->args[1], input);
            trace.write = op->valueId;
        }
        auto& result = pair(ok.body.back(), "ok");
        Node take = result;
        if (!record) {
            shape(result, Op::Tuple, 2);
            variable(result->args[0], old);
            take = result->args[1];
            if (ok.body.size() == 4) {
                auto& assignment = ok.body[2];
                shape(assignment, Op::Match, 2);
                variable(assignment->args[0]);
                variable(take, assignment->args[0]);
                take = assignment->args[1];
            }
        }
        call(take, "ebi_heap", "take", 1);
        variable(take->args[0], current);
        trace.consume = take->valueId;
        plan.resource = event(contract, 0, Action::Acquire, alloc);
        event(contract, 1, Action::Read, read->args[0], plan.resource);
        if (trace.moved) {
            event(contract, 2, Action::Move, op->args[0], plan.resource);
            auto next = event(contract, 3, Action::Acquire, op);
            event(contract, 4, Action::Move, take->args[0], next);
            cleanup(contract, 5, pattern, plan.resource, true, true);
            cleanup(contract, 6, store, next, false, true);
            count(contract, 7, 2);
        } else {
            event(contract, 2, Action::Write, op->args[0], plan.resource);
            event(contract, 3, Action::Move, take->args[0], plan.resource);
            cleanup(contract, 4, pattern, plan.resource, true, true);
            count(contract, 5, 1);
        }
    }

public:
    explicit Recognizer(const Program& p) : program(p) {}
    MemoryPlan inspect(const Function& f, MemoryModel model) {
        plan.model = model;
        plan.function = &f;
        plan.wordBits = program.wordBits;
        auto& c = function(f, model == MemoryModel::Encode ? 1 : 2);
        switch (model) {
        case MemoryModel::CellSwap:
            swap(f, c);
            break;
        case MemoryModel::CellReplace:
        case MemoryModel::Write:
            write(f, c);
            break;
        case MemoryModel::Encode:
            encode(f, c);
            break;
        default:
            unsupported(f.loc, "unknown template");
        }
        // Each recognizer validated this exact primary handler against the
        // event list. Lowering will check it again, including nested handlers.
        plan.release = true;
        auto key = model == MemoryModel::Write || model == MemoryModel::CellReplace ? plan.failure
                                                                                    : plan.success;
        plan.dropped = f.contract->cleanups.at(key).front().resource;
        trace.selected = selection(plan);
        plan.storage = std::make_shared<const StorageTrace>(std::move(trace));
        return plan;
    }
};
} // namespace

MemoryPlan storagePlan(const Program& p, const Function& f, MemoryModel model) {
    return Recognizer(p).inspect(f, model);
}

std::string MemoryPlan::name() const {
    switch (model) {
    case MemoryModel::CellSwap:
        return "cell-swap-v1";
    case MemoryModel::CellReplace:
        return "cell-replace-v1";
    case MemoryModel::Write:
        return "write-v1";
    case MemoryModel::Encode:
        return "encode-v1";
    default:
        return "reserve-v1";
    }
}

std::string MemoryPlan::theorem() const {
    switch (model) {
    case MemoryModel::CellSwap:
        return "ebi_memory_cell_swap";
    case MemoryModel::CellReplace:
        return "ebi_memory_cell_replace";
    case MemoryModel::Write:
        return "ebi_memory_write";
    case MemoryModel::Encode:
        return "ebi_memory_encode";
    default:
        return "ebi_memory_reserve";
    }
}

std::string MemoryPlan::scope() const {
    if (model == MemoryModel::Reserve)
        return "single-local-allocation quota=logical failures=enomem,system_limit "
               "release=scope-exit";
    auto& s = *storage;
    std::string scope = "single-owner source-semantics quota=logical";
    if (model == MemoryModel::CellSwap || model == MemoryModel::CellReplace)
        scope += " type=" + s.identity + " bytes=" + std::to_string(s.amount);
    if (model == MemoryModel::CellSwap) {
        if (s.field)
            scope += " field=" + std::to_string(*s.field + 1);
        if (s.moved)
            scope += " handoff=" + s.functions.at(1).module + ":" + label(s.functions.at(1).key);
        scope += " release=take-or-exception";
    } else if (model == MemoryModel::CellReplace || model == MemoryModel::Write) {
        if (model == MemoryModel::Write)
            scope += " offset=" + std::to_string(s.amount);
        scope += " success=return failure=drop input=" + std::to_string(s.input) +
                 " separation=if-disjoint-at-entry trace=logical success-commits=1"
                 " failure-cleanups=1 old-snapshot-bytes=0 committed-bytes=";
        scope += model == MemoryModel::Write ? "length(data)" : "sum(field-widths)";
        scope += " failed-bytes=0";
    } else
        scope += " capacity=" + std::to_string(s.amount) + " release=freeze-or-drop";
    return scope + " runtime=unbound";
}

static std::string storageRule(MemoryModel model) {
    switch (model) {
    case MemoryModel::CellReplace:
        return "replace";
    case MemoryModel::CellSwap:
        return "swap";
    case MemoryModel::Write:
        return "write";
    case MemoryModel::Encode:
        return "encode";
    default:
        throw Error("E_MEMORY_PROOF: unknown storage template");
    }
}

std::string storageStatement(const MemoryPlan& plan) {
    auto& s = *plan.storage;
    std::ostringstream out;
    out << "EbiStorage." << storageRule(plan.model) << "_contract (EbiStorage.Sites "
        << plan.resource << " " << s.acquire << " " << s.read << " " << s.write << " " << s.consume
        << " " << (plan.release ? plan.dropped : 0) << ") ";
    if (plan.model == MemoryModel::CellSwap || plan.model == MemoryModel::CellReplace)
        out << s.layout << " ";
    // The theorem is universal in the offset. Instantiate it with a compact
    // binary integer, without asking the kernel to enumerate successors.
    if (plan.model == MemoryModel::Write)
        out << "(Z.to_nat " << s.amount << "%Z)";
    else
        out << s.amount;
    if (plan.model == MemoryModel::CellSwap) {
        if (s.field)
            out << " (Some " << *s.field << ")";
        else
            out << " None";
    }
    return out.str();
}

void emitStorage(const MemoryPlan& plan, Document& doc) {
    auto type = storageStatement(plan);
    doc.memory = plan.theorem();
    doc.claim(doc.memory, type, plan.allocation, "E_MEMORY_PROOF");
    auto rule = storageRule(plan.model);
    doc.add("Theorem " + doc.memory + " : " + type + ".\nProof. apply EbiStorage.certify_" + rule +
                "; first [reflexivity | cbn; lia]. Qed.",
            plan.allocation, "E_MEMORY_PROOF");
}

void checkStorageLowering(const MemoryPlan& plan, const RuntimeProgram& runtime) {
    auto expect = [&](bool ok, const std::string& reason) {
        if (!ok)
            fail(plan.allocation, "E_MEMORY_LOWERING: " + plan.name() + " " + reason);
    };
    expect(plan.storage && selection(plan) == plan.storage->selected && runtime.needsMemory &&
               plan.wordBits == runtime.wordBits && plan.release && plan.dropped == plan.resource,
           "changed logical ABI or owner");
    for (auto& frozen : plan.storage->functions) {
        const RuntimeFunction* target{};
        for (auto& module : runtime.modules)
            if (module.name == frozen.module)
                for (auto& candidate : module.functions)
                    if (candidate.sourceKey == frozen.key || candidate.key == frozen.runtimeKey) {
                        expect(!target, "duplicate function");
                        target = &candidate;
                    }
        expect(target && target->key == frozen.runtimeKey && target->sourceKey == frozen.key &&
                   target->loc == frozen.loc && target->exported == frozen.exported &&
                   target->checkedExport == frozen.checked && target->contract && target->flow &&
                   target->clauses.size() == 1 && target->clauses.front().guards.empty() &&
                   target->clauses.front().patterns.size() == frozen.inputs.size() &&
                   target->requirements == frozen.requirements &&
                   std::ranges::equal(target->inputs, frozen.inputs, sameType) &&
                   sameType(target->output, frozen.output),
               "changed function, parameter or result");
        auto& contract = *target->contract;
        auto& original = frozen.expected;
        expect(simple(contract) && contract.events == original.events &&
                   contract.cleanups == original.cleanups &&
                   contract.resultSources == original.resultSources &&
                   std::ranges::equal(contract.inputs, original.inputs, sameMode) &&
                   sameMode(contract.output, original.output) &&
                   (contract.update == original.update ||
                    (contract.update && original.update && *contract.update == *original.update)),
               "changed owner, operation, update or exit cleanup");
        Body body{frozen.module, frozen.key, frozen.runtimeKey, frozen.loc};
        body.clause(target->clauses.front());
        expect(body.operations == frozen.operations,
               "binding, layout, operation or path differs from the proof");
        expect(sameMemoryFlow(*controlFlow(*target), *target->flow),
               "changed evaluation or exit edge");
    }
}
} // namespace ebi::rocq
