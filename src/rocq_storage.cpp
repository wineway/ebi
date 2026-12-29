#include "rocq_storage.hpp"

#include "ebi/contracts.hpp"
#include "ebi/effects.hpp"
#include "ebi/flow.hpp"
#include "ebi/heap.hpp"
#include "ebi/layout.hpp"
#include "ebi/rocq.hpp"
#include "ebi/updates.hpp"

#include <algorithm>
#include <sstream>

namespace ebi::rocq {
namespace {
bool borrowsInput(MemoryModel model) {
    return model == MemoryModel::ReadAt || model == MemoryModel::WriteMut ||
           model == MemoryModel::SlicePut;
}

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

// The explicit failure result is the only variant constructed in the
// slice template. In particular, the checked view must never be projected
// through an annotation or relabeled as a success on the failure path.
bool boundsResult(const RuntimeExpr& term, const Ty& output) {
    const auto& info = term.variant;
    if (!info || info->op != VariantOp::Construct || info->source != term.valueId || info->field ||
        !info->edges.empty() || info->alternative != 1 ||
        !sameType(info->shape.origins.selected, output->origins.selected) ||
        !std::ranges::equal(info->shape.origins.possible, output->origins.possible, sameType))
        return false;
    const auto& arms = info->shape.alternatives;
    return arms.size() == 2 && !arms[0].tuple && arms[0].tag == "ok" && arms[0].fields.empty() &&
           arms[1].tuple && arms[1].tag == "error" && arms[1].fields.size() == 1 &&
           sameType(arms[1].fields[0], atom("bounds"));
}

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
    MemoryModel model{};

    template <class Term>
    void record(const Term& x, bool full = false, bool tail = false) {
        constexpr bool lowered = std::is_same_v<Term, RuntimeNode>;
        auto reject = [&](std::string message) {
            fail(x ? x->loc : loc,
                 (lowered ? "E_MEMORY_LOWERING: " : "E_MEMORY_UNSUPPORTED: ") + message);
        };
        const bool slice = model == MemoryModel::SlicePut;
        const bool strict = slice || model == MemoryModel::CellAfter;
        if (!x || !x->valueId || x->stack || x->gc || !x->merges.empty() ||
            (strict && x->op != Op::Var && x->binding) ||
            (x->op != Op::Case && !x->clauses.empty()) ||
            (x->op != Op::Call && (!x->module.empty() || x->target)))
            reject("invalid storage operation or unexpected control flow");
        if (slice && (!x->type || !x->loc.line || !x->loc.col || x->loc.file != loc.file ||
                      ((x->op == Op::Tuple || x->op == Op::Case) && !x->text.empty())))
            reject("changed slice operand, location or control flow");
        Operation item{x->op,      x->loc,     x->module,      x->text,
                       x->valueId, x->binding, x->args.size(), x->type};
        if constexpr (lowered) {
            if (model == MemoryModel::CellAfter && x->variant)
                reject("unexpected variant projection in protected cell computation");
            if (slice &&
                (full && x->op == Op::Tuple ? !boundsResult(*x, output) : bool(x->variant)))
                reject("changed bounds result or unexpected slice projection");
            if (x->fullExpression != full || x->tail != tail || !x->captures.empty() ||
                x->maySuspend != (x->op == Op::Call) ||
                x->mayThrow != (x->op != Op::Var && x->op != Op::Atom && x->op != Op::Int))
                reject("changed evaluation boundary");
            if (x->target)
                item.target.emplace(x->target->module, x->target->key, x->target->checked,
                                    x->target->external);
        } else {
            if (strict && (!x->versionOf.empty() || x->preserveEvaluation ||
                           x->explicitAllocation || x->layoutQuery))
                reject("unexpected binding or operand in storage computation");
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
            clause(row, slice);
    }
    void clause(const auto& row, bool directResult = false) {
        for (auto& p : row.patterns)
            record(p);
        for (auto& x : row.body)
            record(x, true, directResult && (model != MemoryModel::SlicePut || x->op == Op::Call));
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
    struct Operand {
        unsigned parameter, binding, value, source;
    };
    std::vector<Operand> operands;
    LoanId loan{};
    unsigned division{};
    unsigned branch{};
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
        // Freeze the checked operands independently of the contract that
        // erasure carries into the runtime program.
        if (contract.update)
            body.expected.update = std::make_shared<const UpdateRelation>(*contract.update);
        body.model = plan.model;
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
        Path path = tagged ? Path{{1, 2, {"ok"}}} : Path{};
        auto paths = forwarded ? std::vector<Path>{{}} : std::vector<Path>{};
        proof(drop.resource == id && drop.path == path && drop.exceptionOnly == exception &&
                  !drop.immediate && drop.forwarded == paths && drop.binding.empty() &&
                  drop.existing.empty(),
              subject->loc, "cleanup does not match the checked owner, projection or exit");
    }

    static Ty unsigned64() {
        return ty(K::Range, "u64", {integer(0), integer((mpz_class(1) << 64) - 1)}, "ebi");
    }

    void operand(const Node& formal, const Node& use, const Ty& expected) {
        variable(use, formal);
        proof(sameType(formal->type, expected) && sameType(use->type, expected), use->loc,
              "binding or operand has the wrong type");
        trace.operands.push_back({formal->valueId, formal->binding, use->valueId, use->binding});
    }

    void inputLoan(const FunctionContract& contract, const Clause& c, const Node& op, bool write) {
        count(contract, 2, 0);
        plan.resource = event(contract, 0, Action::Acquire, c.patterns[0]);
        event(contract, 1, write ? Action::Write : Action::Read, op->args[0], plan.resource);
        const auto& first = contract.events[0];
        const auto& borrow = contract.events[1];
        proof(!first.loan && first.source == "argument 1" && borrow.loan &&
                  borrow.source == op->module + ":" + op->text,
              op->loc, "missing input identity or primitive borrow");
        anchor(op);
        trace.acquire = first.valueId;
        trace.loan = borrow.loan;
    }

    void borrowedAccess(const Function& f, const Clause& c) {
        const bool write = plan.model == MemoryModel::WriteMut;
        const auto& contract = *f.contract;
        const auto& sig = *f.sig;
        require(c.body.size() == 1, f.loc,
                "expected a direct primitive with no additional effects");
        const auto& op = c.body.front();
        call(op, "ebi_mem", write ? "write" : "read", 3);
        const auto primitive = memorySignature(op);
        require(primitive && sameType(sig.inputs[0], primitive->inputs[0]) &&
                    sameType(sig.inputs[1], unsigned64()) &&
                    sameType(sig.inputs[2], write ? primitive->inputs[2] : unsigned64()) &&
                    sameType(sig.output, primitive->output),
                f.loc,
                write ? "requires (borrow_mut(buffer()), u64(), binary()) -> ok | {error, bounds}"
                      : "requires (buffer(), u64(), u64()) -> {ok, binary()} | {error, bounds}");
        proof(contract.inputs.size() == 3 && !contract.update && contract.resultSources.empty() &&
                  sameMode(contract.output, {sig.output, Permission::Value}) &&
                  sameType(op->type, sig.output) && contract.initializedCalls.empty(),
              f.loc, "borrow must return the primitive result without an ownership transfer");
        const auto access = write ? Permission::Write : Permission::Read;
        for (size_t i = 0; i < sig.inputs.size(); ++i) {
            const auto& formal = c.patterns[i];
            const auto& arg = op->args[i];
            ParameterContract expected{sig.inputs[i], i == 0 ? access : Permission::Value,
                                       i == 0 && write};
            operand(formal, arg, expected.type);
            proof(sameMode(contract.inputs[i], expected), formal->loc,
                  "parameter has the wrong type or permission");
        }
        inputLoan(contract, c, op, write);
        if (write)
            trace.write = op->valueId;
        else
            trace.read = op->valueId;
        // Both tagged alternatives come from the same call. The caller keeps
        // its own resource on exceptions too. No local cleanup is authoritative.
        plan.success = plan.failure = op->valueId;
    }

    // Only the range check borrows the original buffer. The write still
    // needs its own resource effect at the use of the successful view.
    void sliceEffects(const Function& f, const Node& check, const Node& put) const {
        auto resource = [](const EffectExpr& effect, const Node& op) {
            const auto& terms = effect.terms;
            if (terms.size() != 1 || !terms.contains("resource"))
                return false;
            const auto& origin = terms.at("resource");
            return origin && !origin->next && !origin->parameter && !origin->exceptionOnly &&
                   origin->loc == op->loc && origin->operation == "ebi_slice:" + op->text + "/3";
        };
        const auto& operations = trace.functions.front().operations;
        proof(f.effects && f.effects->latent.empty() &&
                  builtinEffect(*check) == BuiltinEffect::Memory &&
                  builtinEffect(*put) == BuiltinEffect::Memory,
              f.loc, "missing primitive slice effect");
        auto invocation = [&](const InvocationEffects& effects) {
            proof(!effects.lambda && effects.child.terms.empty() && resource(effects.now, check) &&
                      effects.expressions.size() == operations.size(),
                  f.loc, "unexpected effects or missing operands in slice computation");
            for (const auto& item : operations) {
                auto it = effects.expressions.find(item.id);
                proof(it != effects.expressions.end() && sameType(it->second.type, item.type),
                      item.loc, "missing or mistyped slice effect operand");
                const auto& now = it->second.now;
                const bool access = item.op == Op::Case || item.op == Op::Call;
                proof(access ? resource(now, item.id == put->valueId ? put : check)
                             : now.terms.empty(),
                      item.loc, "changed resource effect or extra computation");
            }
        };
        invocation(*f.effects);
        for (const auto& context : f.effects->contexts)
            invocation(context);
    }

    void slicePut(const Function& f, const Clause& c) {
        const auto& sig = *f.sig;
        const auto& contract = *f.contract;
        const auto u64 = unsigned64();
        const auto byte = ty(K::Range, "u8", {integer(0), integer(255)}, "ebi");
        const auto buffer = ty(K::Name, "buffer", {}, "ebi_mem");
        const auto exclusive = ty(K::Name, "borrow_mut", {buffer}, "ebi");
        const auto slice = ty(K::Name, "slice", {byte}, "ebi");
        const auto ok = atom("ok"), error = atom("error"), bounds = atom("bounds");
        const auto selected = ty(K::Product, {}, {ok, slice});
        const auto failed = ty(K::Product, {}, {error, bounds});
        const auto result = unionOf({ok, failed});
        const Types inputs{exclusive, u64, u64, u64, byte};
        require(!f.exported && c.loc == f.loc && c.body.size() == 1 &&
                    std::ranges::equal(sig.inputs, inputs, sameType) &&
                    sameType(sig.output, result),
                f.loc, "requires a single case on a borrowed buffer, three u64 inputs and a u8");
        proof(contract.inputs.size() == inputs.size() && contract.mayThrow && !contract.pure &&
                  !contract.total && !contract.update && contract.resultSources.empty() &&
                  contract.initializedCalls.empty() &&
                  sameMode(contract.output, {result, Permission::Value}),
              f.loc, "expected exclusive access without transfer, cleanup or update evidence");

        const auto& choice = c.body.front();
        shape(choice, Op::Case, 1);
        const auto& check = choice->args.front();
        call(check, "ebi_slice", "checked_sub_mut", 3);
        require(choice->clauses.size() == 2, choice->loc, "expected two slice alternatives");
        for (const auto& row : choice->clauses)
            require(row.patterns.size() == 1 && row.body.size() == 1 &&
                        row.loc == row.patterns.front()->loc,
                    row.loc, "expected one slice pattern and one direct result");
        const auto& good = choice->clauses[0];
        const auto& bad = choice->clauses[1];
        const auto& pattern = good.patterns.front();
        const auto& view = pair(pattern, "ok");
        variable(view);
        const auto& put = good.body.front();
        call(put, "ebi_slice", "put", 3);
        proof(sameType(check->type, unionOf({selected, failed})) &&
                  sameType(pattern->type, selected) && sameType(pattern->args[0]->type, ok) &&
                  sameType(choice->type, result) && sameType(put->type, result),
              choice->loc, "changed checked range, successful view or write result");
        for (const auto& term : {bad.patterns.front(), bad.body.front()}) {
            atomIs(pair(term, "error"), "bounds");
            proof(sameType(term->type, failed) && sameType(term->args[0]->type, error) &&
                      sameType(term->args[1]->type, bounds),
                  term->loc, "changed bounds pattern or result type");
        }
        for (size_t i = 0; i < inputs.size(); ++i) {
            const ParameterContract expected{inputs[i], i ? Permission::Value : Permission::Write,
                                             i == 0};
            proof(sameMode(contract.inputs[i], expected), c.patterns[i]->loc,
                  "changed slice parameter type or permission");
            operand(c.patterns[i], i < 3 ? check->args[i] : put->args[i - 2], inputs[i]);
        }
        operand(view, put->args.front(), slice);
        // Freshness is checked when each formal and operation is recorded.
        // Their relative order also determines the source sites in Gallina.
        require(std::ranges::is_sorted(trace.operands, {}, &StorageTrace::Operand::binding) &&
                    std::ranges::is_sorted(trace.functions.front().operations, {}, &Operation::id),
                f.loc, "changed slice binding order or operation order");
        sliceEffects(f, check, put);
        inputLoan(contract, c, check, true);
        trace.read = check->valueId;
        trace.write = put->valueId;
        trace.branch = choice->valueId;
        plan.success = put->valueId;
        plan.failure = bad.body.front()->valueId;
    }

    void writeAtInputs(const Function& f, const Clause& c) const {
        const auto& sig = *f.sig;
        const auto& contract = *f.contract;
        const auto& buffer = sig.output;
        const auto u64 = unsigned64();
        require(buffer->kind == K::Name && buffer->name == "buffer" && buffer->args.empty() &&
                    (buffer->module == "ebi_mem" || buffer->module == "ebi") &&
                    sameType(sig.inputs[0], ty(K::Name, "unique", {buffer}, "ebi")) &&
                    sameType(sig.inputs[1], u64) && sameType(sig.inputs[2], ty(K::Binary)),
                f.loc, "requires (unique(buffer()), u64(), binary()) -> buffer()");
        for (size_t i = 0; i < sig.inputs.size(); ++i) {
            ParameterContract expected{sig.inputs[i], i == 0 ? Permission::Own : Permission::Value,
                                       i == 0};
            proof(sameType(c.patterns[i]->type, sig.inputs[i]) &&
                      sameMode(contract.inputs[i], expected),
                  c.patterns[i]->loc, "parameter type or permission differs from the signature");
        }
        const auto& relation = *contract.update;
        proof(relation.input == 0 && relation.returns && !relation.divergentReturn &&
                  (!relation.checkedWrite || relation.checkedWrite->offsetInput == 1) &&
                  sameMode(contract.output, {buffer, Permission::Own}) &&
                  contract.resultSources == std::set<std::string>{"argument 1"},
              f.loc, "wrong owner, result source or constant-offset evidence");
    }

    void write(const Function& f, const Clause& c) {
        auto& contract = *f.contract;
        const bool cell = plan.model == MemoryModel::CellReplace;
        const bool dynamic = plan.model == MemoryModel::WriteAt;
        require(contract.update && contract.update->cell == cell && c.body.size() >= 2 &&
                    contract.update->steps.size() == 1 && contract.update->writesOnReturn &&
                    contract.update->oldPayload == OldPayload::None &&
                    contract.update->result == UpdateSource::Input &&
                    !contract.update->unknownCalls,
                f.loc, "requires a single checked write followed by direct owner return");
        auto& relation = *contract.update;
        proof(relation.input < c.patterns.size() && contract.inputs.size() == c.patterns.size(),
              f.loc, "wrong input index");
        if (dynamic)
            writeAtInputs(f, c);
        auto& owner = contract.inputs[relation.input];
        auto type = base(f.sig->inputs[relation.input]);
        trace.input = relation.input + 1;
        const size_t dataIndex = dynamic ? 2 : 1 - relation.input;
        auto& b = c.patterns[relation.input];
        auto& data = c.patterns[dataIndex];
        proof(owner.permission == Permission::Own && owner.explicitMode && !owner.local &&
                  contract.output.permission == Permission::Own && !contract.output.local &&
                  sameType(base(owner.type), type) && sameType(base(f.sig->output), type),
              f.loc, "wrong ownership or result type");
        if (cell) {
            require(heapCell(type) && sameType(type->args.front(), f.sig->inputs[dataIndex]), f.loc,
                    "expected a unique cell and a replacement of the same type");
            descriptor(type->args.front(), b->loc);
        } else
            require(f.sig->inputs[dataIndex]->kind == K::Binary, f.loc,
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
                auto source = prior == current.end() ? Node{} : aliases.at(prior->second);
                require((source == data || (dynamic && source == c.patterns[1])) &&
                            rhs->op == Op::Var && aliases.contains(rhs->binding) &&
                            aliases.at(rhs->binding) == source,
                        step->loc,
                        dynamic ? "version binding must preserve the input parameter"
                                : "version binding must alias the new-value parameter");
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
                if (dynamic)
                    same(rhs->args[1], c.patterns[1]);
                else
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
        plan.success = c.body.back()->valueId;
        plan.failure = b->valueId;
        proof(trace.write, f.loc, "missing write");
        CheckedWrite expected{dataIndex, trace.write, plan.success, plan.failure,
                              cell ? 0 : trace.amount};
        if (dynamic) {
            expected.offsetInput = 1;
            trace.acquire = b->valueId;
            const auto& borrow = contract.events[1];
            proof(borrow.loan && borrow.source == "ebi_mem:write", borrow.loc,
                  "missing exclusive write borrow");
        } else if (cell) {
            expected.identity = trace.identity;
            expected.widths = heapProofWidths(f.sig->inputs[dataIndex]);
        }
        proof(relation.checkedWrite == expected, f.loc, "wrong write, return or cleanup");
        cleanup(contract, 2, b, plan.resource, false, true, true);
        event(contract, 3, Action::Return, c.body.back(), plan.resource);
        count(contract, 4, 1);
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
        require(heapProofFormat(t), loc, "payload outside the flat storage proof fragment");
        auto format = solveLayout(t, layoutAbi(program.wordBits, program.layoutAbiName), loc);
        trace.identity = heapIdentity(t);
        std::vector<unsigned> widths, offsets;
        for (auto ch : heapProofWidths(t))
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

    void cellAfter(const Function& f, const Clause& c) {
        const auto& contract = *f.contract;
        const mpz_class max = (mpz_class(1) << 32) - 1;
        const auto u32 = ty(K::Range, "u32", {integer(0), integer(max)}, "ebi");
        const auto quotient = range(0, max);
        require((f.exported || f.checkedExport) && c.body.size() == 2 &&
                    sameType(f.sig->inputs[0], u32) && sameType(f.sig->inputs[1], u32) &&
                    sameType(f.sig->output, u32),
                f.loc, "requires an exported (u32(), u32()) -> u32() allocation and try-after");
        const ParameterContract scalar{u32, Permission::Value};
        proof(contract.inputs.size() == 2 && sameMode(contract.inputs[0], scalar) &&
                  sameMode(contract.inputs[1], scalar) && sameMode(contract.output, scalar) &&
                  contract.mayThrow && !contract.pure && !contract.update &&
                  contract.resultSources.empty() && contract.initializedCalls.empty(),
              f.loc, "expected a throwing computation with plain scalar inputs and result");

        const auto& match = c.body.front();
        shape(match, Op::Match, 2);
        const auto& pattern = match->args[0];
        const auto& cell = pair(pattern, "ok");
        variable(cell);
        const auto& alloc = match->args[1];
        call(alloc, "ebi_heap", "alloc", 1);
        const auto allocation = heapSignature(alloc->loc, "alloc", u32).output;
        const auto unique = heapSignature(alloc->loc, "free", u32).inputs.front();
        const auto ok = atom("ok");
        proof(match->text == "=" && sameType(match->type, allocation) &&
                  sameType(alloc->type, allocation) && sameType(pattern->args[0]->type, ok) &&
                  sameType(pattern->type, ty(K::Product, {}, {ok, unique})),
              match->loc, "expected a successful allocation pattern for a unique u32 cell");
        const auto payload = heapPayload(alloc->type, {}, true);
        proof(sameType(payload, u32), alloc->loc, "unexpected cell payload type");
        descriptor(payload, alloc->loc);
        proof(trace.identity == "u32" && trace.amount == 4, alloc->loc,
              "expected a four-byte u32 payload");

        const auto& attempt = c.body.back();
        shape(attempt, Op::Try, 3);
        const auto& body = attempt->args[0];
        const auto& handler = attempt->args[1];
        const auto& after = attempt->args[2];
        shape(body, Op::Block, 1);
        shape(handler, Op::Catch, 0);
        shape(after, Op::Block, 1);
        const auto& division = body->args.front();
        shape(division, Op::BinaryOp, 2);
        require(division->text == "div", division->loc, "expected division of the loaded cell");
        const auto& load = division->args.front();
        const auto& release = after->args.front();
        call(load, "ebi_heap", "load", 1);
        call(release, "ebi_heap", "free", 1);
        proof(sameType(load->type, u32) && sameType(division->type, quotient) &&
                  sameType(body->type, quotient) && sameType(attempt->type, quotient) &&
                  !handler->type && sameType(after->type, ok) && sameType(release->type, ok),
              attempt->loc, "changed protected result, load or explicit release type");
        operand(c.patterns[0], alloc->args[0], u32);
        operand(c.patterns[1], division->args[1], u32);
        operand(cell, load->args[0], unique);
        operand(cell, release->args[0], unique);

        count(contract, 4, 1);
        plan.resource = event(contract, 0, Action::Acquire, alloc);
        event(contract, 1, Action::Read, load->args[0], plan.resource);
        event(contract, 2, Action::Move, release->args[0], plan.resource);
        // This guard protects only the matched owner on exceptional exits.
        // The explicit Move consumes it before either saved outcome resumes.
        cleanup(contract, 3, match, plan.resource, true, true);
        const auto& events = contract.events;
        proof(!events[0].loan && events[0].source == "ebi_heap:alloc" && events[1].loan &&
                  events[1].source == "ebi_heap:load" && !events[2].loan &&
                  events[2].source == "ebi_heap:free" && !events[3].loan &&
                  events[3].source == "exception",
              match->loc, "changed allocation, read loan, release or exception guard");
        anchor(alloc);
        trace.acquire = alloc->valueId;
        trace.read = load->valueId;
        trace.consume = release->valueId;
        trace.division = division->valueId;
        trace.loan = events[1].loan;
        plan.failure = match->valueId;
        plan.success = attempt->valueId;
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
        auto& c = function(f, memoryArity(model));
        switch (model) {
        case MemoryModel::CellAfter:
            cellAfter(f, c);
            break;
        case MemoryModel::CellSwap:
            swap(f, c);
            break;
        case MemoryModel::CellReplace:
        case MemoryModel::Write:
        case MemoryModel::WriteAt:
            write(f, c);
            break;
        case MemoryModel::Encode:
            encode(f, c);
            break;
        case MemoryModel::ReadAt:
        case MemoryModel::WriteMut:
            borrowedAccess(f, c);
            break;
        case MemoryModel::SlicePut:
            slicePut(f, c);
            break;
        default:
            unsupported(f.loc, "unknown template");
        }
        // Each recognizer validated this exact primary handler against the
        // event list. Lowering will check it again, including nested handlers.
        if (!borrowsInput(model)) {
            plan.release = true;
            auto key =
                writesInput(model) || model == MemoryModel::CellAfter ? plan.failure : plan.success;
            plan.dropped = f.contract->cleanups.at(key).front().resource;
        }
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
    case MemoryModel::CellAfter:
        return "cell-after-v1";
    case MemoryModel::CellSwap:
        return "cell-swap-v1";
    case MemoryModel::CellReplace:
        return "cell-replace-v1";
    case MemoryModel::Write:
        return "write-v1";
    case MemoryModel::WriteAt:
        return "write-at-v1";
    case MemoryModel::ReadAt:
        return "read-at-v1";
    case MemoryModel::WriteMut:
        return "write-mut-v1";
    case MemoryModel::SlicePut:
        return "slice-put-v1";
    case MemoryModel::Encode:
        return "encode-v1";
    default:
        return "reserve-v1";
    }
}

std::string MemoryPlan::theorem() const {
    switch (model) {
    case MemoryModel::CellAfter:
        return "ebi_memory_cell_after";
    case MemoryModel::CellSwap:
        return "ebi_memory_cell_swap";
    case MemoryModel::CellReplace:
        return "ebi_memory_cell_replace";
    case MemoryModel::Write:
        return "ebi_memory_write";
    case MemoryModel::WriteAt:
        return "ebi_memory_write_at";
    case MemoryModel::ReadAt:
        return "ebi_memory_read_at";
    case MemoryModel::WriteMut:
        return "ebi_memory_write_mut";
    case MemoryModel::SlicePut:
        return "ebi_memory_slice_put";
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
    if (model == MemoryModel::CellSwap || model == MemoryModel::CellReplace ||
        model == MemoryModel::CellAfter)
        scope += " type=" + s.identity + " bytes=" + std::to_string(s.amount);
    if (model == MemoryModel::CellAfter) {
        scope += " initial=input-1 divisor=input-2 protection=try-after release=explicit-free"
                 " failures=allocation,load,badarith";
    } else if (model == MemoryModel::CellSwap) {
        if (s.field)
            scope += " field=" + std::to_string(*s.field + 1);
        if (s.moved)
            scope += " handoff=" + s.functions.at(1).module + ":" + label(s.functions.at(1).key);
        scope += " release=take-or-exception";
    } else if (model == MemoryModel::ReadAt) {
        scope +=
            " input=1:borrow offset=input-2:u64 length=input-3:u64 loan=" + std::to_string(s.loan) +
            " permissions=split-and-rejoin owner=preserved release=none"
            " snapshot=independent failures=bounds,uninitialized,snapshot";
    } else if (model == MemoryModel::WriteMut) {
        scope +=
            " input=1:borrow_mut offset=input-2:u64 binary-input=3 loan=" + std::to_string(s.loan) +
            " permissions=exclusive-write owner=preserved release=none"
            " trace=logical success-commits=1 failure-commits=0 failures=bounds,store";
    } else if (model == MemoryModel::SlicePut) {
        scope += " input=1:borrow_mut offset=input-2:u64 length=input-3:u64 index=input-4:u64"
                 " byte-input=5 loan=" +
                 std::to_string(s.loan) +
                 " permissions=exclusive-write owner=preserved release=none"
                 " trace=logical success-commits=1 failure-commits=0"
                 " failures=bounds,uninitialized,store";
    } else if (writesInput(model)) {
        if (model == MemoryModel::Write)
            scope += " offset=" + std::to_string(s.amount);
        if (model == MemoryModel::WriteAt)
            scope += " offset=input-2:u64 binary-input=3";
        scope += " success=return failure=drop input=" + std::to_string(s.input) +
                 " separation=if-disjoint-at-entry trace=logical success-commits=1"
                 " failure-cleanups=1 old-snapshot-bytes=0 committed-bytes=";
        scope += model == MemoryModel::CellReplace ? "sum(field-widths)" : "length(data)";
        scope += " failed-bytes=0";
    } else
        scope += " capacity=" + std::to_string(s.amount) + " release=freeze-or-drop";
    return scope + " runtime=unbound";
}

static std::string storageRule(MemoryModel model) {
    switch (model) {
    case MemoryModel::CellAfter:
        return "cell_after";
    case MemoryModel::CellReplace:
        return "replace";
    case MemoryModel::CellSwap:
        return "swap";
    case MemoryModel::Write:
        return "write";
    case MemoryModel::WriteAt:
        return "write_at";
    case MemoryModel::ReadAt:
        return "read_at";
    case MemoryModel::WriteMut:
        return "write_mut";
    case MemoryModel::SlicePut:
        return "slice_put";
    case MemoryModel::Encode:
        return "encode";
    default:
        throw Error("E_MEMORY_PROOF: unknown storage template");
    }
}

std::string storageStatement(const MemoryPlan& plan) {
    auto& s = *plan.storage;
    std::ostringstream out;
    out << "EbiStorage." << storageRule(plan.model) << "_contract ";
    if (plan.model == MemoryModel::ReadAt)
        out << "(EbiStorage.ReadSites ";
    if (plan.model == MemoryModel::WriteMut)
        out << "(EbiStorage.MutSites ";
    if (plan.model == MemoryModel::SlicePut)
        out << "(EbiStorage.SliceSites ";
    const bool after = plan.model == MemoryModel::CellAfter;
    if (after)
        out << "(EbiStorage.AfterSites ";
    out << "(EbiStorage.Sites " << plan.resource << " " << s.acquire << " " << s.read << " "
        << s.write << " " << s.consume << " " << (plan.release ? plan.dropped : 0) << ")";
    if (borrowsInput(plan.model) || after) {
        out << " " << s.loan;
        if (after)
            out << " " << plan.failure << " " << plan.success << " " << s.division;
        if (plan.model == MemoryModel::SlicePut)
            out << " " << s.branch << " " << plan.failure;
        for (auto operand : s.operands)
            out << " (EbiStorage.Operand " << operand.parameter << " " << operand.binding << " "
                << operand.value << " " << operand.source << ")";
        out << ")";
        if (after)
            out << " " << s.layout;
        return out.str();
    }
    if (plan.model == MemoryModel::WriteAt)
        return out.str();
    out << " ";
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

void emitStorage(const MemoryPlan& plan, Document& doc, const std::string& name) {
    auto type = storageStatement(plan);
    doc.claim(name, type, plan.allocation, "E_MEMORY_PROOF");
    auto rule = storageRule(plan.model);
    auto proof = "apply EbiStorage.certify_" + rule +
                 (plan.model == MemoryModel::SlicePut ? ". reflexivity."
                                                      : "; first [reflexivity | cbn; lia].");
    doc.add("Theorem " + name + " : " + type + ".\nProof. " + proof + " Qed.", plan.allocation,
            "E_MEMORY_PROOF");
}

// Check the protected exits independently of regenerating the compiler's
// graph. Both pending outcomes must pass through the very same free, and
// allocation failure must bypass it. Point indices are local to the graph.
static void checkAfterFlow(const MemoryPlan& plan, const RuntimeFunction& function) {
    const auto& flow = *function.flow;
    const auto& s = *plan.storage;
    const auto& input = s.operands[0];
    const auto& divisor = s.operands[1];
    const auto& load = s.operands[2];
    const auto& release = s.operands[3];
    const unsigned block = function.clauses.front().body.back()->args.front()->valueId;
    auto require = [&](bool ok) {
        if (!ok)
            fail(plan.allocation, "E_MEMORY_LOWERING: cell-after-v1 changed protected exits");
    };
    auto point = [&](PointId id, Step step, unsigned value) -> const FlowPoint& {
        require(id < flow.points.size());
        const auto& p = flow.points[id];
        require(p.step == step && p.value == value);
        const bool terminal = step == Step::Return || step == Step::Unwind;
        const bool branching =
            step == Step::Match || step == Step::Resume ||
            (step == Step::Evaluate &&
             (value == s.acquire || value == s.read || value == s.division || value == s.consume));
        require(p.edges.size() == (terminal ? 0 : branching ? 2 : 1));
        return p;
    };
    auto edge = [&](PointId id, Step step, unsigned value, Edge kind) {
        const auto& p = point(id, step, value);
        auto it = std::ranges::find(p.edges, kind, &FlowEdge::kind);
        require(it != p.edges.end());
        return it->destination;
    };

    require(flow.entries.size() == 1);
    auto args = edge(flow.entries[0], Step::Entry, 0, Edge::Next);
    auto unwind = edge(args, Step::Match, input.parameter, Edge::Failure);
    point(unwind, Step::Unwind, 0);
    auto x = edge(args, Step::Match, input.parameter, Edge::Success);
    auto alloc = edge(x, Step::Evaluate, input.value, Edge::Next);
    require(edge(alloc, Step::Evaluate, s.acquire, Edge::Exception) == unwind);
    auto match = edge(alloc, Step::Evaluate, s.acquire, Edge::Resume);
    require(edge(match, Step::Match, plan.failure, Edge::Failure) == unwind);
    auto discard = edge(match, Step::Match, plan.failure, Edge::Success);
    auto owner = edge(discard, Step::Discard, plan.failure, Edge::Next);
    auto read = edge(owner, Step::Evaluate, load.value, Edge::Next);
    auto error = edge(read, Step::Evaluate, s.read, Edge::Exception);
    auto n = edge(read, Step::Evaluate, s.read, Edge::Resume);
    auto div = edge(n, Step::Evaluate, divisor.value, Edge::Next);
    require(edge(div, Step::Evaluate, s.division, Edge::Exception) == error);
    auto result = edge(div, Step::Evaluate, s.division, Edge::Next);
    auto done = edge(result, Step::Result, block, Edge::Next);
    auto normal = edge(done, Step::Result, plan.success, Edge::Next);
    auto cleanup = edge(normal, Step::Pending, plan.success, Edge::Success);
    require(normal != error &&
            edge(error, Step::Pending, plan.success, Edge::Exception) == cleanup);
    const LogicalRef saved{LogicalRef::Pending, plan.success};
    const LogicalRefs pending{saved};
    const LogicalRefs value{{LogicalRef::Value, plan.success}};
    require(flow.points[normal].reads == value && flow.points[error].reads.empty() &&
            flow.points[normal].writes == pending && flow.points[error].writes == pending);
    auto call = edge(cleanup, Step::Evaluate, release.value, Edge::Next);
    auto live = flow.live.find(call);
    require(live != flow.live.end() && live->second.contains(saved) &&
            live->second.contains({LogicalRef::Value, plan.failure}) &&
            edge(call, Step::Evaluate, s.consume, Edge::Exception) == unwind);
    auto dropped = edge(call, Step::Evaluate, s.consume, Edge::Resume);
    auto resume = edge(dropped, Step::Discard, s.consume, Edge::Next);
    require(edge(resume, Step::Resume, plan.success, Edge::Rethrow) == unwind &&
            flow.points[resume].reads == pending && flow.points[resume].writes == value);
    auto returned = edge(resume, Step::Resume, plan.success, Edge::Deliver);
    point(returned, Step::Return, plan.success);
}

// Follow the two concrete continuations. A failed range check must bypass
// the index and the write, and exceptions from either call must unwind.
static void checkSliceFlow(const MemoryPlan& plan, const RuntimeFunction& function) {
    const auto& flow = *function.flow;
    const auto& s = *plan.storage;
    const auto& rows = function.clauses.front().body.front()->clauses;
    auto require = [&](bool ok) {
        if (!ok)
            fail(plan.allocation, "E_MEMORY_LOWERING: slice-put-v1 changed slice exits");
    };
    auto point = [&](PointId id, Step step, unsigned value) -> const FlowPoint& {
        require(id < flow.points.size());
        const auto& p = flow.points[id];
        require(p.step == step && p.value == value);
        return p;
    };
    auto edge = [&](PointId id, Step step, unsigned value, Edge kind) {
        const auto& p = point(id, step, value);
        auto it = std::ranges::find(p.edges, kind, &FlowEdge::kind);
        require(it != p.edges.end());
        return it->destination;
    };
    require(flow.entries.size() == 1);
    auto entry = edge(flow.entries.front(), Step::Entry, 0, Edge::Next);
    auto unwind = edge(entry, Step::Match, s.acquire, Edge::Failure);
    point(unwind, Step::Unwind, 0);
    auto call = [&](PointId id, unsigned site, std::initializer_list<size_t> inputs) {
        for (auto i : inputs) {
            const auto& arg = s.operands[i];
            require(point(id, Step::Evaluate, arg.value).reads ==
                    LogicalRefs{{LogicalRef::Binding, arg.binding}});
            id = edge(id, Step::Evaluate, arg.value, Edge::Next);
        }
        require(edge(id, Step::Evaluate, site, Edge::Exception) == unwind);
        return edge(id, Step::Evaluate, site, Edge::Resume);
    };
    auto finish = [&](PointId id, unsigned result) {
        require(point(id, Step::Result, s.branch).reads ==
                LogicalRefs{{LogicalRef::Value, result}});
        return edge(id, Step::Result, s.branch, Edge::Next);
    };
    auto args = edge(entry, Step::Match, s.acquire, Edge::Success);
    auto checked = call(args, s.read, {0, 1, 2});
    auto success = rows[0].patterns.front()->valueId;
    require(point(checked, Step::Match, success).writes ==
            LogicalRefs{{LogicalRef::Binding, s.operands[5].binding}});
    auto view = edge(checked, Step::Match, success, Edge::Success);
    auto returned = finish(call(view, s.write, {5, 3, 4}), s.write);
    point(returned, Step::Return, s.branch);
    auto failed = edge(checked, Step::Match, success, Edge::Failure);
    auto bounds = rows[1].patterns.front()->valueId;
    require(edge(failed, Step::Match, bounds, Edge::Failure) == unwind);
    auto tuple = edge(failed, Step::Match, bounds, Edge::Success);
    for (const auto& atom : rows[1].body.front()->args)
        tuple = edge(tuple, Step::Evaluate, atom->valueId, Edge::Next);
    require(edge(tuple, Step::Evaluate, plan.failure, Edge::Exception) == unwind &&
            finish(edge(tuple, Step::Evaluate, plan.failure, Edge::Next), plan.failure) ==
                returned);
}

void checkStorageLowering(const MemoryPlan& plan, const RuntimeProgram& runtime) {
    auto expect = [&](bool ok, const std::string& reason) {
        if (!ok)
            fail(plan.allocation, "E_MEMORY_LOWERING: " + plan.name() + " " + reason);
    };
    const bool borrowed = borrowsInput(plan.model);
    expect(plan.storage && selection(plan) == plan.storage->selected && runtime.needsMemory &&
               plan.wordBits == runtime.wordBits && plan.release != borrowed &&
               plan.dropped == (borrowed ? 0 : plan.resource),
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
                   contract.initializedCalls == original.initializedCalls &&
                   contract.resultSources == original.resultSources &&
                   std::ranges::equal(contract.inputs, original.inputs, sameMode) &&
                   sameMode(contract.output, original.output) &&
                   (contract.update == original.update ||
                    (contract.update && original.update && *contract.update == *original.update)),
               "changed owner, operation, update or exit cleanup");
        if (frozen.model == MemoryModel::CellAfter)
            expect(contract.mayThrow && !contract.pure, "changed protected exit contract");
        const bool slice = frozen.model == MemoryModel::SlicePut;
        if (slice)
            expect(target->clauses.front().loc == frozen.loc &&
                       target->tupleExpansion == TupleExpansion::None &&
                       contract.mayThrow == original.mayThrow &&
                       contract.mayDiverge == original.mayDiverge &&
                       contract.pure == original.pure && contract.total == original.total,
                   "changed exclusive slice entry or effects");
        Body body{frozen.module, frozen.key, frozen.runtimeKey, frozen.loc};
        body.model = frozen.model;
        body.output = frozen.output;
        body.clause(target->clauses.front(), borrowed && !slice);
        expect(body.operations == frozen.operations,
               "binding, layout, operation or path differs from the proof");
        if (borrowed && !slice) {
            const auto& row = target->clauses.front();
            const auto& call = row.body.front();
            auto variant = [](const RuntimeNode& term) {
                return bool(term->variant);
            };
            expect(!variant(call) && std::ranges::none_of(row.patterns, variant) &&
                       std::ranges::none_of(call->args, variant),
                   "unexpected projection or tag on direct primitive result");
        }
        if (frozen.model == MemoryModel::CellAfter)
            checkAfterFlow(plan, *target);
        if (slice)
            checkSliceFlow(plan, *target);
        expect(sameMemoryFlow(*controlFlow(*target), *target->flow),
               "changed evaluation or exit edge");
    }
}
} // namespace ebi::rocq
