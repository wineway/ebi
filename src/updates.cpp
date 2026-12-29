#include "ebi/updates.hpp"
#include "ebi/heap.hpp"

#include <algorithm>
#include <charconv>
#include <sstream>

namespace ebi {
std::string_view sourceName(UpdateSource source) {
    switch (source) {
    case UpdateSource::Input:
        return "input";
    case UpdateSource::Fresh:
        return "fresh";
    case UpdateSource::Other:
        return "other";
    case UpdateSource::Mixed:
        return "mixed";
    default:
        return "unknown";
    }
}

std::string_view trafficName(OldPayload traffic) {
    switch (traffic) {
    case OldPayload::None:
        return "no snapshot observed";
    case OldPayload::Snapshot:
        return "snapshot";
    default:
        return "unknown";
    }
}

namespace {
using Source = UpdateSource;

bool buffer(const Ty& type) {
    return type->kind == K::Name && type->name == "buffer" &&
           (type->module == "ebi_mem" || type->module == "ebi");
}

std::optional<size_t> inputOf(const FunctionContract& c) {
    auto output = base(c.output.type);
    if (c.output.permission != Permission::Own || c.output.local ||
        !(buffer(output) || heapCell(output)))
        return {};
    std::optional<size_t> input;
    for (size_t i = 0; i < c.inputs.size(); ++i) {
        auto& p = c.inputs[i];
        if (p.explicitMode && !p.local && p.permission == Permission::Own &&
            equal(base(p.type), output)) {
            if (input)
                return {};
            input = i;
        }
    }
    return input;
}

void combine(std::optional<Source>& result, Source value) {
    if (!result)
        result = value;
    else if (*result != value)
        result = *result == Source::Unknown || value == Source::Unknown ? Source::Unknown
                                                                        : Source::Mixed;
}

void combine(OldPayload& result, OldPayload next) {
    if (next == OldPayload::Snapshot || result == OldPayload::None)
        result = next;
}

bool writeAtInputs(const FunctionContract& contract) {
    const auto& result = contract.output.type;
    if (!buffer(result) || !result->args.empty())
        return false;
    const auto& inputs = contract.inputs;
    auto u64 = ty(K::Range, "u64", {integer(0), integer((mpz_class(1) << 64) - 1)}, "ebi");
    return equal(inputs[0].type, ty(K::Name, "unique", {result}, "ebi")) &&
           equal(inputs[1].type, u64) && equal(inputs[2].type, ty(K::Binary));
}

// Match only the checked language subset whose complete behavior is audited
// below the erasure boundary. Only aliases with distinct binders may intervene.
// The identity proof is obtained independently from the ownership events.
std::optional<CheckedWrite> directWrite(const Function& f, const UpdateRelation& relation) {
    const auto& contract = *f.contract;
    if (relation.result != Source::Input || relation.steps.size() != 1 ||
        relation.steps.front().source != Source::Input || !relation.writesOnReturn ||
        relation.oldPayload != OldPayload::None || relation.unknownCalls || f.clauses.size() != 1 ||
        contract.directForward)
        return {};
    const bool dynamic = contract.inputs.size() == 3;
    if (dynamic) {
        if (relation.cell || relation.input != 0 || !writeAtInputs(contract))
            return {};
    } else if (contract.inputs.size() != 2 || relation.input >= 2)
        return {};
    const size_t data = dynamic ? 2 : 1 - relation.input;
    auto& type = contract.inputs[data].type;
    if (relation.cell) {
        auto cell = base(contract.inputs[relation.input].type);
        if (!heapCell(cell) || !equal(cell->args.front(), type))
            return {};
        if (!heapProofFormat(type))
            return {};
        checkHeapStorage(type, f.loc);
    } else if (base(type)->kind != K::Binary)
        return {};
    auto& c = f.clauses.front();
    if (!c.guards.empty() || c.body.size() < 2 || c.patterns.size() != contract.inputs.size() ||
        !contract.argumentCleanups.empty() || !contract.pendingCleanups.empty() ||
        !contract.boundCleanups.empty() || contract.cleanups.size() != 1)
        return {};
    auto& owner = c.patterns[relation.input];
    auto cleanup = contract.cleanups.find(owner->valueId);
    if (cleanup == contract.cleanups.end() || cleanup->second.size() != 1)
        return {};
    auto& drop = cleanup->second.front();
    if (!drop.exceptionOnly || drop.immediate || !drop.path.empty() ||
        drop.forwarded != std::vector<Path>{{}} || !drop.binding.empty() || !drop.existing.empty())
        return {};
    std::map<unsigned, size_t> variables;
    std::map<std::string, unsigned> current;
    for (size_t i = 0; i < c.patterns.size(); ++i) {
        auto& p = c.patterns[i];
        if (p->op != Op::Var || !p->binding || !variables.emplace(p->binding, i).second ||
            !current.emplace(p->text, p->binding).second)
            return {};
    }
    auto variable = [&](const Node& term) {
        auto it = current.find(term->text);
        return term->op == Op::Var && it != current.end() && it->second == term->binding;
    };
    auto argument = [&](const Node& term, size_t index) {
        return variable(term) && variables.at(term->binding) == index;
    };
    CheckedWrite result{data, 0, c.body.back()->valueId, owner->valueId};
    if (dynamic)
        result.offsetInput = 1;
    if (relation.cell) {
        result.identity = heapIdentity(type);
        result.widths = heapProofWidths(type);
    }
    for (size_t i = 0; i + 1 < c.body.size(); ++i) {
        auto& statement = c.body[i];
        if (statement->op != Op::Match || statement->args.size() != 2)
            return {};
        auto& pattern = statement->args[0];
        auto& rhs = statement->args[1];
        if (variable(rhs) && pattern->op == Op::Var && pattern->binding) {
            // Versions must preserve the exact input. Owner versions involve
            // a handoff and are outside this direct update.
            const auto input = variables.at(rhs->binding);
            if (statement->text == ":=") {
                auto prior = current.find(statement->versionOf);
                if (prior == current.end() || input == relation.input ||
                    variables.at(prior->second) != input)
                    return {};
                current.erase(prior);
            } else if (!statement->versionOf.empty())
                return {};
            if (!variables.emplace(pattern->binding, input).second ||
                !current.emplace(pattern->text, pattern->binding).second)
                return {};
            continue;
        }
        if (result.write || pattern->op != Op::Atom || pattern->text != "ok" ||
            rhs->op != Op::Call || rhs->target || rhs->valueId != relation.steps[0].valueId ||
            rhs->args.size() != (relation.cell ? 2u : 3u) ||
            !argument(rhs->args.front(), relation.input) || !argument(rhs->args.back(), data))
            return {};
        if (relation.cell) {
            if (rhs->module != "ebi_heap" || rhs->text != "store")
                return {};
        } else {
            if (rhs->module != "ebi_mem" || rhs->text != "write")
                return {};
            auto& offset = rhs->args[1];
            if (result.offsetInput) {
                if (!argument(offset, *result.offsetInput))
                    return {};
            } else {
                if (offset->op != Op::Int || offset->type->kind != K::Integer ||
                    offset->type->name != offset->text)
                    return {};
                const auto& text = offset->text;
                auto end = text.data() + text.size();
                auto [last, status] = std::from_chars(text.data(), end, result.offset);
                if (status != std::errc{} || last != end)
                    return {};
            }
        }
        result.write = rhs->valueId;
    }
    if (!result.write || !argument(c.body.back(), relation.input))
        return {};
    return result;
}

// The keys in an ownership event are local to one function. To relate an
// acquisition at a call site to a consumed argument, substitute the actual
// operand's resource(s) into the checked callee's result, never its integer ID.
class Analysis {
    using Key = std::pair<const Function*, size_t>;
    // A borrow_mut helper may return the status of a fallible write. Its
    // caller still has to establish ok on the path that returns the owner.
    struct Summary {
        UpdateRelation relation;
        bool writesOnOk{};
    };
    std::map<Key, Summary> summaries;
    std::set<Key> active;

    struct Invocation {
        Analysis& analysis;
        const Function& f;
        UpdateRelation result;
        std::map<unsigned, std::vector<ResourceId>> acquired, used;
        std::map<ResourceId, Source> sources;
        std::map<ResourceId, Loc> origins;
        std::set<unsigned> checkedWrites, committedWrites;

        Source source(ResourceId id) const {
            auto it = sources.find(id);
            return it == sources.end() ? Source::Unknown : it->second;
        }
        Source operands(const Node& arg) const {
            auto it = used.find(arg->valueId);
            std::optional<Source> value;
            if (it != used.end())
                for (auto id : it->second)
                    combine(value, source(id));
            return value.value_or(Source::Unknown);
        }

        void call(const Node& expr) {
            auto& args = expr->args;
            auto target = expr->target;
            bool intrinsic = expr->op == Op::Call && !target &&
                             (expr->module == "ebi_mem" || expr->module == "ebi_heap");
            auto& op = expr->text;
            auto name = target ? (target->instanceOf ? target->instanceOf : target)->name()
                               : expr->module + ":" + op;
            UpdateStep step{expr->loc, expr->valueId, name, Source::Unknown};
            for (auto& arg : args)
                step.arguments.push_back(arg->valueId);
            Source returned = Source::Unknown;
            OldPayload traffic = OldPayload::None;
            if (intrinsic && (op == "alloc" || op == "alloc_uninit")) {
                returned = step.source = Source::Fresh;
                step.mayAllocate = true;
            } else if (intrinsic && !args.empty()) {
                step.source = operands(args[0]);
                if ((op == "write" && step.source == Source::Input) ||
                    (op == "copy" && args.size() == 5 && operands(args[2]) == Source::Input))
                    checkedWrites.insert(expr->valueId);
                if (op == "store" && step.source == Source::Input)
                    committedWrites.insert(expr->valueId);
                if (op == "read" || op == "copy" || op == "freeze" || op == "load" ||
                    op == "take") {
                    if (step.source == Source::Input)
                        traffic = OldPayload::Snapshot;
                    else if (step.source == Source::Unknown || step.source == Source::Mixed)
                        traffic = OldPayload::Unknown;
                }
            } else {
                bool relevant = resourceType(expr->type);
                std::optional<Source> origin;
                for (size_t i = 0; i < args.size(); ++i) {
                    if (!resourceType(args[i]->type))
                        continue;
                    relevant = true;
                    auto actual = operands(args[i]);
                    combine(origin, actual);
                    bool checked = target && !target->external && target->contract &&
                                   i < target->contract->inputs.size() && expr->op == Op::Call;
                    const auto* facts = checked ? analysis.summary(*target, i) : nullptr;
                    const auto* callee = facts ? &facts->relation : nullptr;
                    if (!callee)
                        result.unknownCalls = true;
                    else {
                        step.mayAllocate |=
                            std::ranges::any_of(callee->steps, &UpdateStep::mayAllocate);
                        result.unknownCalls |= callee->unknownCalls;
                        if (actual == Source::Input) {
                            if (callee->writesOnReturn)
                                committedWrites.insert(expr->valueId);
                            else if (facts->writesOnOk)
                                checkedWrites.insert(expr->valueId);
                        }
                        if (callee->result == Source::Input)
                            returned = actual;
                        else if (callee->result == Source::Fresh)
                            returned = Source::Fresh;
                    }
                    if (actual == Source::Input)
                        combine(traffic, callee ? callee->oldPayload : OldPayload::Unknown);
                    if (actual == Source::Mixed || actual == Source::Unknown)
                        combine(traffic, OldPayload::Unknown);
                }
                // A checked constructor may produce a fresh resource without
                // taking one. Analyze it with no distinguished input.
                if (resourceType(expr->type) && !origin) {
                    const auto* created =
                        target && !target->external && target->contract && expr->op == Op::Call
                            ? analysis.summary(*target, target->contract->inputs.size())
                            : nullptr;
                    if (!created)
                        result.unknownCalls = true;
                    else {
                        step.mayAllocate =
                            std::ranges::any_of(created->relation.steps, &UpdateStep::mayAllocate);
                        result.unknownCalls |= created->relation.unknownCalls;
                        if (created->relation.result == Source::Fresh)
                            returned = Source::Fresh;
                    }
                }
                if (!relevant)
                    return;
                step.source = origin.value_or(Source::Unknown);
            }
            for (auto id : acquired[expr->valueId]) {
                sources.try_emplace(id, returned);
                origins.try_emplace(id, expr->loc);
            }
            combine(result.oldPayload, traffic);
            step.mayCopyOld = traffic == OldPayload::Snapshot;
            result.steps.push_back(std::move(step));
        }

        void visit(const Node& e) {
            if (e->op == Op::Lambda || e->op == Op::Ref)
                return;
            if (e->op == Op::Match)
                visit(e->args[1]);
            else
                for (auto& arg : e->args)
                    visit(arg);
            for (auto& c : e->clauses)
                clause(c);
            if ((e->op == Op::Call || e->op == Op::Apply) && !e->erased)
                call(e);
        }
        void clause(const Clause& c) {
            for (auto& guard : c.guards)
                for (auto& expr : guard)
                    visit(expr);
            for (auto& expr : c.body)
                visit(expr);
        }

        // A write can return {error,bounds}. Keep its result distinct from
        // the fact that an update has already committed. Track only aliases
        // of the whole status, keyed by the checker's lexical binding IDs.
        struct Writes {
            bool always{}, onOk{};
        };
        using Statuses = std::set<unsigned>;

        static bool matchStatus(const Node& pattern, Statuses& statuses) {
            if (pattern->op == Op::Var && pattern->binding)
                statuses.insert(pattern->binding);
            if (pattern->op == Op::Match)
                return matchStatus(pattern->args[0], statuses) ||
                       matchStatus(pattern->args[1], statuses);
            return pattern->op == Op::Atom && pattern->text == "ok";
        }

        // Exclude only disjoint status alternatives. Unknown and generic
        // results must still be checked as potential successes.
        static bool mayBeOk(const Ty& type) {
            if (type->kind == K::Union)
                return std::ranges::any_of(type->args, mayBeOk);
            if (type->kind == K::Literal)
                return type->name == "ok";
            return type->kind != K::Bottom && type->kind != K::Product;
        }

        Writes branches(const Clauses& rows, const Statuses& visible, bool tested) const {
            bool normal = false, success = false;
            Writes common{true, true};
            for (auto& row : rows) {
                auto& last = row.body.back();
                if (last->type->kind == K::Bottom)
                    continue;
                auto local = visible;
                bool matched = tested && matchStatus(row.patterns.front(), local);
                auto arm = matched ? Writes{true, true} : sequence(row.body, local);
                normal = true;
                common.always &= arm.always;
                if (mayBeOk(last->type)) {
                    success = true;
                    common.onOk &= arm.onOk;
                }
            }
            return {normal && common.always, success && common.onOk};
        }

        Writes expression(const Node& e, Statuses& statuses) const {
            if (e->erased)
                return {};
            if (committedWrites.contains(e->valueId))
                return {true, true};
            auto& args = e->args;
            switch (e->op) {
            case Op::Var:
                return {false, statuses.contains(e->binding)};
            case Op::Match: {
                auto rhs = expression(args[1], statuses);
                if (rhs.onOk && matchStatus(args[0], statuses))
                    return {true, true};
                return rhs;
            }
            case Op::Case: {
                auto subject = expression(args.front(), statuses);
                if (subject.always)
                    return {true, true};
                return branches(e->clauses, statuses, subject.onOk);
            }
            case Op::If:
                return branches(e->clauses, statuses, false);
            case Op::Block:
                return sequence(args, statuses);
            case Op::Call:
            case Op::Apply:
            case Op::Tuple:
            case Op::Cons:
                // The last operand's status does not become the call's
                // status. Only an unconditional write survives evaluation.
                if (sequence(args, statuses).always)
                    return {true, true};
                return {false, checkedWrites.contains(e->valueId)};
            default:
                // No inference through handlers or short-circuit operators.
                return {};
            }
        }

        Writes sequence(const Nodes& body, Statuses& statuses) const {
            Writes last;
            for (auto& e : body) {
                last = expression(e, statuses);
                if (last.always)
                    break;
            }
            return last;
        }

        Summary run() {
            auto& contract = *f.contract;
            for (auto& event : contract.events) {
                if (event.action == Action::Acquire)
                    acquired[event.valueId].push_back(event.resource);
                if (event.action == Action::Move || event.action == Action::Read ||
                    event.action == Action::Write)
                    used[event.valueId].push_back(event.resource);
            }
            std::set<unsigned> exits;
            for (auto& c : f.clauses) {
                for (size_t i = 0; i < c.patterns.size(); ++i)
                    for (auto id : acquired[c.patterns[i]->valueId])
                        sources[id] = i == result.input ? Source::Input : Source::Other;
                clause(c);
                exits.insert(c.body.back()->valueId);
            }
            std::optional<Source> returned;
            for (auto& e : contract.events)
                if (e.action == Action::Return && exits.contains(e.valueId)) {
                    auto origin = source(e.resource);
                    if (origin != Source::Input && !result.divergentReturn)
                        result.divergentReturn =
                            origins.contains(e.resource) ? origins.at(e.resource) : e.loc;
                    combine(returned, origin);
                }
            result.returns = returned.has_value();
            result.result = returned.value_or(Source::Unknown);
            auto writes = branches(f.clauses, {}, false);
            result.writesOnReturn = writes.always;
            result.checkedWrite = directWrite(f, result);
            return {std::move(result), writes.onOk};
        }
    };

public:
    const Summary* summary(const Function& f, size_t input) {
        Key key{&f, input};
        if (auto found = summaries.find(key); found != summaries.end())
            return &found->second;
        if (!active.insert(key).second)
            return nullptr; // No circular evidence.
        auto cell = input < f.sig->inputs.size() && heapCell(base(f.sig->inputs[input]));
        auto value = Invocation{*this, f, {input, cell}}.run();
        active.erase(key);
        return &summaries.emplace(key, std::move(value)).first->second;
    }
};

void validate(const Function& f, const UpdateRelation* relation) {
    for (auto name : {"in_place", "no_copy"}) {
        auto request = f.requirements.find(name);
        if (request == f.requirements.end())
            continue;
        auto reject = [&](std::string code, const Loc& site, std::string reason) {
            fail(request->second.front(), std::move(code) + ": " + name + " for " + f.name() +
                                              "\n" + site.str() + ": " + reason);
        };
        if (!relation)
            reject("E_UPDATE_SIGNATURE", f.sig->loc,
                   "expected one matching unique(buffer()) or unique(ebi_heap:cell(T)) input "
                   "and a direct owning result of that type");
        if (!relation->returns)
            reject("E_UPDATE_ORIGIN", f.loc, "no normal owner return");
        if (std::string_view(name) == "in_place") {
            if (relation->result != Source::Input)
                reject(relation->result == Source::Unknown ? "E_UPDATE_EVIDENCE"
                                                           : "E_UPDATE_ORIGIN",
                       relation->divergentReturn.value_or(f.clauses.front().body.back()->loc),
                       "result source " + std::string(sourceName(relation->result)) +
                           ", expected argument " + std::to_string(relation->input + 1));
            if (!relation->writesOnReturn)
                reject("E_UPDATE_EVIDENCE", f.loc,
                       "cannot establish a committed write to argument " +
                           std::to_string(relation->input + 1) + " on every normal return");
        } else {
            for (auto& step : relation->steps)
                if (step.mayCopyOld)
                    reject("E_UPDATE_COPY", step.loc, "old payload snapshot via " + step.operation);
            if (relation->oldPayload == OldPayload::Unknown)
                reject("E_UPDATE_EVIDENCE", f.loc, "unknown old payload use");
        }
    }
}
} // namespace

void inferUpdates(Program& program) {
    Analysis analysis;
    for (auto* f : program.order) {
        auto& c = *f->contract;
        auto input = inputOf(c);
        auto* summary = input ? analysis.summary(*f, *input) : nullptr;
        auto* relation = summary ? &summary->relation : nullptr;
        validate(*f, relation);
        if (!relation || (c.directForward && !f->requirements.contains("no_copy")))
            continue;
        auto next = std::make_shared<FunctionContract>(c);
        next->update = std::make_shared<const UpdateRelation>(*relation);
        f->contract = std::move(next);
    }
}

std::string dumpUpdate(const UpdateRelation& relation) {
    std::ostringstream out;
    out << "  update input=" << relation.input + 1
        << " path=root result=" << sourceName(relation.result)
        << " storage=unbound old-payload=" << trafficName(relation.oldPayload)
        << " scope=checked-entry committed-write=" << (relation.writesOnReturn ? "yes" : "unknown")
        << '\n';
    for (auto& step : relation.steps) {
        out << "    operation " << step.operation << " value=" << step.valueId
            << " source=" << sourceName(step.source) << " operands=[";
        for (size_t i = 0; i < step.arguments.size(); ++i)
            out << (i ? "," : "") << step.arguments[i];
        out << "] " << step.loc.str() << '\n';
    }
    if (relation.checkedWrite) {
        auto& write = *relation.checkedWrite;
        if (relation.cell) {
            out << "    checked store v" << write.write << " cell=" << write.identity
                << " value=arg" << write.data + 1;
            if (write.record())
                out << " widths=" << write.widths;
        } else {
            out << "    checked write v" << write.write << " offset=";
            if (write.offsetInput)
                out << "arg" << *write.offsetInput + 1;
            else
                out << write.offset;
            out << " length=byte_size(arg" << write.data + 1 << ')';
        }
        out << " success=return v" << write.result << " failure=drop v" << write.cleanup
            << " target=pending\n";
    }
    return out.str();
}
} // namespace ebi
