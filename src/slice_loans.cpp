#include "ebi/slice_loans.hpp"

#include <algorithm>

namespace ebi {
bool byteBuffer(const Ty& type) {
    if (!type)
        return false;
    auto t = base(type);
    return t->kind == K::Name && t->module == "ebi_mem" && t->name == "buffer" && t->args.empty();
}

bool containsByteBuffer(const Ty& type) {
    if (!type)
        return false;
    auto t = base(type);
    return byteBuffer(t) || ((t->kind == K::Product || t->kind == K::Union) &&
                             std::ranges::any_of(t->args, containsByteBuffer));
}

namespace {
SliceBound extent(const Node& x) {
    if (!x->type)
        return {};
    auto t = base(x->type);
    return t->kind == K::Integer ? lower(t) : SliceBound{};
}
} // namespace

// A fixed-width binary literal proves the amount written. A string in bit
// syntax expands to one segment per code point. UTF segments and variable
// widths conservatively provide no proof.
SliceBound literalBytes(const Node& x) {
    if (x->op != Op::Binary)
        return {};
    mpz_class bits{};
    for (const auto& part : x->args) {
        if (part->text.find("utf") != std::string::npos)
            return {};
        auto& value = part->args.front();
        auto repetitions = value->op == Op::String ? codepoints(value->text, value->loc).size() : 1;
        bool binary = part->text.find("binary") != std::string::npos ||
                      part->text.find("bytes") != std::string::npos;
        if (part->args.size() == 2) {
            auto size = extent(part->args[1]);
            if (!size || *size < 0)
                return {};
            mpz_class unit = binary ? 8 : 1;
            if (auto pos = part->text.find("unit:"); pos != std::string::npos) {
                if ((pos && part->text[pos - 1] != '-') ||
                    part->text.find("unit:", pos + 5) != std::string::npos)
                    return {};
                auto end = part->text.find('-', pos);
                if (unit.set_str(part->text.substr(pos + 5, end - pos - 5), 10) != 0 || unit < 1 ||
                    unit > 256)
                    return {};
            }
            bits += *size * unit * repetitions;
        } else if (binary || part->text.find("bits") != std::string::npos ||
                   part->text.find("unit") != std::string::npos) {
            return {};
        } else {
            bits += repetitions * (part->text.find("float") == std::string::npos ? 8 : 64);
        }
    }
    if (bits % 8 != 0)
        return {};
    return bits / 8;
}

bool SliceEffect::disjoint(const SliceBound& start, const SliceBound& size) const {
    if (consumes)
        return false;
    if (count == 0 || size == 0)
        return true;
    if (!begin || !start)
        return false;
    return (count && *begin + *count <= *start) || (size && *start + *size <= *begin);
}

void SliceState::join(const SliceState& other) {
    active.insert(other.active.begin(), other.active.end());
    for (auto& [id, changes] : other.effects)
        for (auto& change : changes)
            if (std::ranges::find(effects[id], change) == effects[id].end())
                effects[id].push_back(change);
}

void SliceState::exclude(const SliceLoan& loan) {
    if (!loan.conditional)
        return;
    active.erase(loan.id);
    // A failing checked range did not acquire even a temporary permission.
    if (loan.selection)
        for (auto& [_, history] : effects)
            std::erase_if(history, [&](const auto& x) { return x.selection == loan.selection; });
}

void SliceState::invalidate(ResourceId owner, const SliceEffect& effect) {
    for (auto& [id, source] : active)
        if (source.owner == owner && (!effect.read || source.exclusive))
            effects[id].push_back(effect);
}

void SliceState::access(const SliceLoan& through, const SliceEffect& effect) {
    if (!through.id)
        return;
    // A child exercises its parent's permission. Access through a parent
    // while a child is still live must instead be checked against the child.
    for (const auto& [id, loan] : active)
        if (id != through.id && through.sameStorage(loan) && (!effect.read || loan.exclusive) &&
            std::ranges::find(through.ancestors, id) == through.ancestors.end())
            effects[id].push_back(effect);
}

void SliceState::suspend(const Loc& loc) {
    for (const auto& [id, loan] : active)
        if (loan.exclusive || !loan.ancestors.empty())
            effects[id].push_back({loc, "suspension", true});
}

// Only reject an intervening access if an alias is used on a subsequent
// path. A write or destruction after the last use needs no explicit end marker.
void SliceState::use(const SliceLoan& loan, const SliceBound& begin, const SliceBound& count,
                     const Loc& lastUse) const {
    if (!loan.id)
        return;
    auto it = effects.find(loan.id);
    if (it == effects.end())
        return;
    for (auto& effect : it->second)
        if (!effect.disjoint(begin, count))
            fail(effect.loc, "E_BORROW_CONFLICT: " + effect.operation +
                                 (effect.consumes ? " invalidates"
                                  : effect.read   ? " may read"
                                                  : " may overwrite") +
                                 " the buffer borrowed at " + loan.created.str() + "\n" +
                                 loan.acquired.str() + ": buffer acquired here\n" + lastUse.str() +
                                 ": view still in use here");
}

SliceLoans::SliceLoans(const Function& f) : contract(*f.contract) {
    for (auto& event : contract.events) {
        events[event.valueId].push_back(&event);
        if (event.action == Action::Acquire)
            acquisitions.try_emplace(event.resource, event.loc);
    }
    if (events.empty())
        return;
    for (auto& clause : f.clauses) {
        for (unsigned i = 0; i < clause.patterns.size(); ++i) {
            auto& input = contract.inputs.at(i);
            if (!byteBuffer(input.type) || input.permission == Permission::Own || input.local)
                continue;
            for (auto event : events[clause.patterns[i]->valueId])
                if (event->action == Action::Acquire)
                    parameters.emplace(event->resource, i + 1);
        }
    }
    walk(f.clauses, [&](const Node& x) {
        if (x->op != Op::Call || x->module != "ebi_mem" ||
            (x->text != "alloc" && x->text != "alloc_uninit") || x->args.size() != 2)
            return;
        for (auto arena : events[x->args[0]->valueId])
            if (arena->action == Action::Read)
                for (auto child : events[x->valueId])
                    if (child->action == Action::Acquire)
                        children[arena->resource].insert(child->resource);
    });
}

std::vector<SliceLoan> SliceLoans::borrow(const Node& call, const Node& arg, SliceState& state,
                                          bool conditional) {
    std::vector<SliceLoan> result;
    for (auto event : events[arg->valueId]) {
        if (event->action != Action::Read && event->action != Action::Write)
            continue;
        auto owner = event->resource;
        auto it = parameters.find(owner);
        auto argument = it == parameters.end() ? 0u : it->second;
        const bool view = !call->target && call->module == "ebi_slice";
        const bool exclusive = view && call->text == "checked_sub_mut";
        if (exclusive && event->action != Action::Write)
            fail(call->loc, "E_SLICE_PERMISSION: a mutable view requires a writable buffer");
        result.push_back({++nextId, owner, argument, call->loc, acquisitions.at(owner), conditional,
                          exclusive, view ? call->valueId : 0});
        state.active.emplace(nextId, result.back());
    }
    if (result.empty())
        fail(call->loc, "E_SLICE_ORIGIN: buffer view requires a live borrowed owner");
    return result;
}

SliceLoan SliceLoans::parameter(unsigned argument, const Loc& loc, SliceState& state) {
    SliceLoan result{++nextId, 0, argument, loc, loc, false, true};
    state.active.emplace(result.id, result);
    return result;
}

SliceLoan SliceLoans::reborrow(const SliceLoan& source, const Node& call, SliceState& state,
                               bool conditional, bool exclusive) {
    if (!source.exclusive)
        fail(call->loc, "E_SLICE_PERMISSION: a read-only view cannot grant write access");
    SliceLoan result{
        ++nextId,        source.owner, source.argument, call->loc,
        source.acquired, conditional,  exclusive,       call->target ? 0 : call->valueId,
        source.ancestors};
    result.ancestors.push_back(source.id);
    state.active.emplace(result.id, result);
    return result;
}

void SliceLoans::call(const Node& expr, SliceState& state) const {
    if (state.active.empty())
        return;
    for (auto& arg : expr->args) {
        auto it = events.find(arg->valueId);
        if (it == events.end())
            continue;
        for (auto event : it->second) {
            if (expr->arenaIntrinsic && expr->text == "__close_arena") {
                if (auto group = children.find(event->resource); group != children.end())
                    for (auto child : group->second)
                        state.invalidate(child, {expr->loc, "arena exit", true});
                continue;
            }
            if (event->action != Action::Move && event->action != Action::Write &&
                event->action != Action::Read)
                continue;
            SliceEffect effect{expr->loc, event->source, event->action == Action::Move};
            effect.read = event->action == Action::Read;
            if (expr->module == "ebi_mem" && expr->text == "write") {
                effect.begin = extent(expr->args[1]);
                effect.count = literalBytes(expr->args[2]);
            } else if ((expr->module == "ebi_mem" && expr->text == "read") ||
                       (expr->module == "ebi_slice" && !expr->target &&
                        (expr->text == "checked_sub" || expr->text == "checked_sub_mut"))) {
                effect.begin = extent(expr->args[1]);
                effect.count = extent(expr->args[2]);
                if (expr->module == "ebi_slice")
                    effect.selection = expr->valueId;
            } else if (expr->module == "ebi_mem" && expr->text == "copy") {
                effect.begin = extent(expr->args[effect.read ? 1 : 3]);
                effect.count = extent(expr->args[4]);
            }
            state.invalidate(event->resource, effect);
        }
    }
}

void SliceLoans::cleanup(const Node& anchor, SliceState& state, bool immediate) const {
    if (state.active.empty())
        return;
    for (auto plans : {&contract.cleanups, &contract.boundCleanups}) {
        auto it = plans->find(anchor->valueId);
        if (it == plans->end())
            continue;
        for (auto& plan : it->second)
            if (!plan.exceptionOnly && plan.immediate == immediate)
                state.invalidate(plan.resource, {anchor->loc, "scope exit", true});
    }
}
} // namespace ebi
