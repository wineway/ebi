#include "ebi/rocq_memory.hpp"
#include "rocq_storage.hpp"

#include "ebi/contracts.hpp"
#include "ebi/flow.hpp"
#include "ebi/rocq.hpp"

#include <algorithm>
#include <charconv>

namespace ebi::rocq {
struct MemoryTrace {
    struct Operation {
        Op op;
        Loc loc;
        unsigned valueId, binding;
        std::string text;
        Ty type;
        bool operator==(const Operation& other) const {
            return op == other.op && loc == other.loc && valueId == other.valueId &&
                   binding == other.binding && text == other.text && equal(type, other.type);
        }
    };
    std::vector<Operation> operations;
    std::string bindings, requested, reported;
    bool operator==(const MemoryTrace&) const = default;
};

namespace {
struct Selection {
    std::string module, function;
    int line{}, column{}, arity{};
    MemoryModel model{};
};

// The manifest selects an existing template and an exact Core site. No
// strings from it are ever inserted into a proof or executed as tactics.
Selection select(std::string_view row, const fs::path& file) {
    const Loc where{file.string()};
    auto invalid = [&] {
        fail(where,
             "E_MEMORY_MANIFEST: expected one line 'template module:function/arity line:column'");
    };
    if (row.ends_with("\r\n"))
        row.remove_suffix(2);
    else if (row.ends_with('\n'))
        row.remove_suffix(1);
    auto take = [&](std::string_view delimiter) {
        auto end = row.find(delimiter);
        if (end == std::string_view::npos)
            invalid();
        auto value = row.substr(0, end);
        row.remove_prefix(end + delimiter.size());
        return value;
    };
    auto atom = [&](std::string_view value) {
        if (value.empty() || value.front() < 'a' || value.front() > 'z' ||
            !std::ranges::all_of(value, [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                       c == '_' || c == '@';
            }))
            invalid();
        return std::string(value);
    };
    auto number = [&](std::string_view value) {
        int n{};
        auto last = value.data() + value.size();
        auto [end, error] = std::from_chars(value.data(), last, n);
        if (error != std::errc{} || end != last || n < 1)
            invalid();
        return n;
    };
    auto name = take(" ");
    MemoryModel model{};
    if (name == "reserve-v1")
        model = MemoryModel::Reserve;
    else if (name == "cell-swap-v1")
        model = MemoryModel::CellSwap;
    else if (name == "cell-after-v1")
        model = MemoryModel::CellAfter;
    else if (name == "cell-replace-v1")
        model = MemoryModel::CellReplace;
    else if (name == "write-v1")
        model = MemoryModel::Write;
    else if (name == "write-at-v1")
        model = MemoryModel::WriteAt;
    else if (name == "read-at-v1")
        model = MemoryModel::ReadAt;
    else if (name == "write-mut-v1")
        model = MemoryModel::WriteMut;
    else if (name == "slice-put-v1")
        model = MemoryModel::SlicePut;
    else if (name == "encode-v1")
        model = MemoryModel::Encode;
    else
        invalid();
    int arity = memoryArity(model);
    return {atom(take(":")),
            atom(take("/" + std::to_string(arity) + " ")),
            number(take(":")),
            number(row),
            arity,
            model};
}

// Walk both representations. Only the checked tree supplies the certificate.
// Re-reading the lowered tree detects omitted effects, rebinding, reordered
// operations, changed branches and stale cleanup records before emission.
template <class Term>
class Reserve {
    static constexpr bool lowered = std::is_same_v<Term, RuntimeNode>;
    MemoryPlan plan;
    MemoryTrace trace;
    std::map<unsigned, std::string> locals;
    std::set<unsigned> visited;
    Loc successLoc;

    [[noreturn]] void unsupported(const Loc& loc, const std::string& detail) const {
        if constexpr (lowered)
            fail(loc, "E_MEMORY_LOWERING: " + detail);
        fail(loc, "E_MEMORY_UNSUPPORTED: reserve-v1 " + detail);
    }
    [[noreturn]] void invalidPlan(const std::string& detail) const {
        fail(plan.allocation, (lowered ? "E_MEMORY_LOWERING: " : "E_MEMORY_PROOF: ") + detail);
    }
    void checkNode(const Term& x) const {
        if (!x || std::ranges::any_of(x->args, [](const Term& arg) { return !arg; }))
            unsupported(plan.function->loc, "missing operation or operand");
    }
    auto statements(const std::vector<Term>& body) const {
        if constexpr (lowered)
            return body;
        else {
            // Erasure inspects top-level proof calls and their operands.
            for (auto& statement : body)
                checkNode(statement);
            return retainedStatements(body);
        }
    }
    void record(const Term& x, bool full = false) {
        checkNode(x);
        if (!x->valueId || !visited.insert(x->valueId).second || x->target || x->stack ||
            !x->merges.empty() || (!x->module.empty() && x->op != Op::Call) ||
            (x->op != Op::Case && !x->clauses.empty()))
            unsupported(x->loc, "requires distinct, statically resolved operations");
        Ty type = x->type;
        if constexpr (lowered) {
            const bool mayThrow = x->op != Op::Var && x->op != Op::Atom && x->op != Op::Int;
            if (x->fullExpression != full || x->tail || x->maySuspend != (x->op == Op::Call) ||
                x->mayThrow != mayThrow || !x->captures.empty())
                unsupported(x->loc, "changed evaluation boundary");
        } else {
            if (x->erased || x->moduleVariable || x->arenaIntrinsic)
                unsupported(x->loc, "cannot use erased, dynamic or arena operations");
            if (type)
                type = erasedType(type);
        }
        trace.operations.push_back({x->op, x->loc, x->valueId, x->binding, x->text, type});
    }
    void fresh(const Term& x) {
        record(x);
        if (x->op != Op::Var || !x->args.empty() || !x->binding || locals.contains(x->binding))
            unsupported(x->loc, "requires a fresh variable");
    }
    std::string arithmetic(const Term& x) {
        record(x);
        if (x->op == Op::Var && x->args.empty()) {
            auto it = locals.find(x->binding);
            if (it != locals.end())
                return it->second;
        }
        if (x->op == Op::Int && x->args.empty() && !x->text.empty() &&
            x->text.find_first_not_of("0123456789") == std::string::npos)
            return x->text;
        if (x->op == Op::BinaryOp && x->args.size() == 2 && (x->text == "+" || x->text == "*")) {
            auto left = arithmetic(x->args[0]);
            auto right = arithmetic(x->args[1]);
            return std::string(x->text == "+" ? "(ebi_add " : "(ebi_mul ") + left + " " + right +
                   ")";
        }
        unsupported(x->loc, "supports natural variables, literals, addition and multiplication");
    }
    void assignment(const Term& match) {
        record(match, true);
        if (match->op != Op::Match || match->args.size() != 2)
            unsupported(match->loc,
                        "requires straight-line natural bindings before the allocation");
        auto rhs = arithmetic(match->args[1]);
        auto& lhs = match->args[0];
        fresh(lhs);
        auto name = "v" + std::to_string(lhs->binding);
        locals.emplace(lhs->binding, name);
        trace.bindings += "let " + name + " := " + rhs + " in ";
    }
    std::string tag(const Term& pair, bool full) {
        record(pair, full);
        if (pair->op != Op::Tuple || pair->args.size() != 2 || pair->args[0]->op != Op::Atom ||
            !pair->args[0]->args.empty())
            unsupported(pair->loc, "requires a tagged pair");
        record(pair->args[0]);
        return pair->args[0]->text;
    }
    void branch(const auto& row) {
        auto body = statements(row.body);
        if (!row.guards.empty() || row.patterns.size() != 1 || body.size() != 1)
            unsupported(row.loc, "requires a single unguarded result on each path");
        auto& pattern = row.patterns[0];
        auto kind = tag(pattern, false);
        auto& payload = pattern->args[1];
        if (kind == "ok" && payload->text == "_" && payload->op == Op::Var && payload->args.empty())
            record(payload);
        else
            fresh(payload);
        if (kind != tag(body[0], true))
            unsupported(row.loc, "must preserve allocation result tags");
        auto& value = body[0]->args[1];
        if (kind == "ok" && !plan.success) {
            plan.success = pattern->valueId;
            successLoc = pattern->loc;
            trace.reported = arithmetic(value);
        } else if (kind == "error" && !plan.failure) {
            plan.failure = pattern->valueId;
            record(value);
            if (value->op != Op::Var || !value->args.empty() || value->binding != payload->binding)
                unsupported(value->loc, "must return the original allocation error");
        } else
            unsupported(row.loc, "requires exactly one ok arm and one error arm");
    }
    void ownership(const FunctionContract& contract) {
        auto& events = contract.events;
        if (events.empty() || events[0].action != Action::Acquire || !events[0].resource ||
            events[0].valueId != plan.valueId || events[0].loc != plan.allocation)
            invalidPlan("allocation has no matching ownership acquisition");
        plan.resource = events[0].resource;
        if (events.size() > 2 ||
            (events.size() == 2 &&
             (events[1].action != Action::Drop || events[1].valueId != plan.success ||
              events[1].loc != successLoc || events[1].resource != plan.resource)))
            invalidPlan("expected one allocation and its own scope cleanup");
        if (contract.directForward || !contract.forwardDrops.empty() ||
            !contract.resultSources.empty() || !contract.argumentCleanups.empty() ||
            !contract.boundCleanups.empty() || !contract.pendingCleanups.empty())
            invalidPlan("unexpected ownership transfer or additional cleanup path");

        // A stale Drop event cannot release an owner. The executable plan
        // must protect the success payload at both exits. A missing cleanup
        // becomes a genuine no-release execution in the generated theorem.
        if (contract.cleanups.empty())
            return;
        auto it = contract.cleanups.find(plan.success);
        if (contract.cleanups.size() != 1 || it == contract.cleanups.end() ||
            it->second.size() != 1 || events.size() != 2)
            invalidPlan("missing, duplicated or misplaced success cleanup");
        auto& cleanup = it->second.front();
        if (cleanup.path != Path{{1, 2, {"ok"}}} || cleanup.immediate || cleanup.exceptionOnly ||
            !cleanup.binding.empty() || !cleanup.existing.empty() || !cleanup.forwarded.empty())
            invalidPlan("cleanup must release the ok payload at scope exit");
        plan.release = true;
        plan.dropped = cleanup.resource;
    }

public:
    MemoryPlan read(const Function& f, const auto& rows, const FunctionContract& contract) {
        plan.function = &f;
        if (rows.size() != 1 || rows.front().patterns.size() != 1 || !rows.front().guards.empty())
            unsupported(f.loc, "requires one unguarded argument");
        auto& arg = rows.front().patterns.front();
        fresh(arg);
        locals.emplace(arg->binding, "n");
        auto body = statements(rows.front().body);
        if (body.empty())
            unsupported(f.loc, "has no allocation");
        for (size_t i = 0; i + 1 < body.size(); ++i)
            assignment(body[i]);
        auto& choice = body.back();
        record(choice, true);
        if (choice->op != Op::Case || choice->args.size() != 1 || choice->clauses.size() != 2)
            unsupported(choice->loc, "requires a case on one allocation");
        auto& alloc = choice->args.front();
        record(alloc);
        if (alloc->op != Op::Call || alloc->module != "ebi_mem" || alloc->text != "alloc" ||
            alloc->args.size() != 1)
            unsupported(alloc->loc, "requires ebi_mem:alloc/1");
        plan.allocation = alloc->loc;
        plan.valueId = alloc->valueId;
        trace.requested = arithmetic(alloc->args.front());
        for (auto& row : choice->clauses)
            branch(row);
        ownership(contract);
        plan.trace = std::make_shared<const MemoryTrace>(std::move(trace));
        return plan;
    }
};

} // namespace

bool sameMemoryFlow(const ControlFlow& before, const ControlFlow& after) {
    auto samePoint = [](const FlowPoint& a, const FlowPoint& b) {
        auto sameEdge = [](const FlowEdge& x, const FlowEdge& y) {
            return x.kind == y.kind && x.destination == y.destination;
        };
        return a.step == b.step && a.loc == b.loc && a.value == b.value && a.reads == b.reads &&
               a.writes == b.writes && a.suspend == b.suspend && a.tail == b.tail &&
               std::ranges::equal(a.edges, b.edges, sameEdge);
    };
    return before.entries == after.entries && before.live == after.live &&
           std::ranges::equal(before.points, after.points, samePoint);
}

std::pair<std::string, std::string> memorySubject(const fs::path& file, std::string_view row) {
    auto selected = select(row, file);
    auto entry = selected.module + ":" + selected.function + "/" + std::to_string(selected.arity);
    auto site = entry + " " + std::to_string(selected.line) + ":" + std::to_string(selected.column);
    if (row.substr(row.find(' ') + 1) != site)
        fail({file.string()}, "E_INTERFACE_MEMORY: noncanonical retained selection");
    return {std::move(selected.module), std::move(entry)};
}

MemoryPlan memoryPlan(const Program& program, const fs::path& manifest) {
    std::string request;
    try {
        request = readFile(manifest);
    } catch (const Error& err) {
        fail({manifest.string()}, "E_MEMORY_MANIFEST: " + std::string(err.what()));
    }
    return memoryPlan(program, manifest, request);
}

MemoryPlan memoryPlan(const Program& program, const fs::path& manifest, std::string_view request) {
    auto selected = select(request, manifest);
    auto module = program.modules.find(selected.module);
    if (module == program.modules.end() || module->second.header)
        fail({manifest.string()}, "E_MEMORY_MANIFEST: unknown module " + selected.module);
    auto& functions = module->second.functions;
    auto it = functions.find({selected.function, selected.arity});
    if (it == functions.end())
        fail({manifest.string()}, "E_MEMORY_MANIFEST: unknown function " + selected.function + "/" +
                                      std::to_string(selected.arity));
    auto& f = it->second;
    if (selected.model != MemoryModel::Reserve) {
        auto plan = storagePlan(program, f, selected.model);
        if (plan.allocation.line != selected.line || plan.allocation.col != selected.column)
            fail({manifest.string()}, "E_MEMORY_MANIFEST: " + f.name() + " " + plan.name() +
                                          " operation at " + plan.allocation.str());
        return plan;
    }
    if (f.external || f.pure() || !f.contract || !f.sig || f.sig->inputs.size() != 1 ||
        !f.sig->inputs.front() || !equal(erasedType(f.sig->inputs.front()), natural()))
        fail(f.loc,
             "E_MEMORY_UNSUPPORTED: reserve-v1 requires a runtime function of a natural number");
    auto plan = Reserve<Node>().read(f, f.clauses, *f.contract);
    plan.wordBits = program.wordBits;
    if (plan.allocation.line != selected.line || plan.allocation.col != selected.column)
        fail({manifest.string()},
             "E_MEMORY_MANIFEST: " + f.name() + " allocates at " + plan.allocation.str());
    return plan;
}

std::string memoryStatement(const MemoryPlan& plan) {
    if (plan.model != MemoryModel::Reserve)
        return storageStatement(plan);
    auto& trace = *plan.trace;
    return "forall n : nat, " + trace.bindings + "EbiReserve.valid n " + trace.requested + " " +
           trace.reported + " " + std::to_string(plan.resource) + " " +
           std::to_string(plan.valueId) + (plan.release ? " true " : " false ") +
           std::to_string(plan.dropped);
}

std::string memoryDeclaration(const MemoryPlans& plans, size_t index) {
    auto name = plans.at(index)->theorem();
    if (plans.size() > 1)
        name += "_" + std::to_string(index + 1);
    return name;
}

void emitMemory(const MemoryPlan& plan, Document& doc, std::string name) {
    if (name.empty())
        name = plan.theorem();
    if (!doc.memory.emplace(name, plan.model).second)
        fail(plan.allocation, "E_PROOF_EVIDENCE: duplicate memory declaration " + name);
    if (plan.model != MemoryModel::Reserve)
        return emitStorage(plan, doc, name);
    auto type = memoryStatement(plan);
    doc.claim(name, type, plan.allocation, "E_MEMORY_PROOF");
    doc.add("Theorem " + name + " : " + type +
                ".\n"
                "Proof. intro n. cbv zeta. apply EbiReserve.certify; ebi_auto. Qed.",
            plan.allocation, "E_MEMORY_PROOF");
}

void checkMemoryLowering(const MemoryPlan& plan, const RuntimeProgram& runtime) {
    if (plan.model != MemoryModel::Reserve)
        return checkStorageLowering(plan, runtime);
    auto& fn = *plan.function;
    if (!fn.sig || fn.sig->inputs.size() != 1 || !fn.sig->inputs.front() ||
        !equal(erasedType(fn.sig->inputs.front()), natural()))
        fail(plan.allocation, "E_MEMORY_LOWERING: missing or changed source signature");
    const RuntimeFunction* target = nullptr;
    for (auto& module : runtime.modules) {
        if (module.name != fn.module)
            continue;
        for (auto& f : module.functions) {
            if (f.sourceKey != fn.key && f.key != fn.runtimeKey())
                continue;
            if (target)
                fail(plan.allocation, "E_MEMORY_LOWERING: duplicated verified function");
            target = &f;
        }
    }
    if (!runtime.needsMemory || runtime.wordBits != plan.wordBits || !target ||
        target->sourceKey != fn.key || target->key != fn.runtimeKey() || !target->contract ||
        !target->flow || target->loc != fn.loc || target->exported != fn.exported ||
        target->checkedExport != fn.checkedExport || target->inputs.size() != 1 ||
        !equal(target->inputs.front(), fn.sig->inputs.front()) ||
        !equal(target->output, fn.sig->output))
        fail(plan.allocation, "E_MEMORY_LOWERING: missing or changed verified function");
    auto actual = Reserve<RuntimeNode>().read(fn, target->clauses, *target->contract);
    if (actual.valueId != plan.valueId || actual.resource != plan.resource ||
        actual.success != plan.success || actual.failure != plan.failure || !actual.release ||
        !plan.release || actual.dropped != plan.resource || actual.dropped != plan.dropped ||
        *actual.trace != *plan.trace)
        fail(plan.allocation,
             "E_MEMORY_LOWERING: allocation or cleanup differs from verified plan");
    if (!sameMemoryFlow(*controlFlow(*target), *target->flow))
        fail(plan.allocation,
             "E_MEMORY_LOWERING: evaluation or exit edges differ from the runtime tree");
}
} // namespace ebi::rocq
