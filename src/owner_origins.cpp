#include "owner_origins.hpp"

#include "contract_types.hpp"

#include <algorithm>
#include <deque>

namespace ebi {
std::string ownerPosition(const Path& path) {
    std::string text;
    for (const auto& step : path) {
        text += "." + std::to_string(step.field + 1) + "/" + std::to_string(step.arity);
        if (step.tag)
            text += "[" + contractAtom(*step.tag) + "]";
    }
    return text;
}

namespace {
// The actual argument may have a more precise tag than the declaration.
bool overlaps(const Path& left, const Path& right) {
    return std::ranges::equal(left, right, [](const Projection& a, const Projection& b) {
        return a.field == b.field && a.arity == b.arity && (!a.tag || !b.tag || a.tag == b.tag);
    });
}

bool propagate(OwnerFlow& caller, const OwnerFlow::Call& call, const OwnerFlow& callee) {
    bool changed = false;
    for (const auto& result : call.results) {
        auto& into = caller.sources[result.identity];
        const auto before = into.size();
        for (const auto& returned : callee.results) {
            if (!overlaps(result.path, returned.path))
                continue;
            auto sources = callee.sources.find(returned.identity);
            if (sources == callee.sources.end())
                continue;
            for (const auto& source : sources->second) {
                if (!source.parameter) {
                    into.insert(source);
                    continue;
                }
                for (const auto& actual : call.arguments) {
                    if (actual.parameter != source.parameter ||
                        !overlaps(actual.field.path, source.path))
                        continue;
                    auto found = caller.sources.find(actual.field.identity);
                    if (found != caller.sources.end() && &found->second != &into)
                        into.insert(found->second.begin(), found->second.end());
                }
            }
        }
        changed |= into.size() != before;
    }
    return changed;
}
} // namespace

void inferOwnerOrigins(OwnerFlows& flows) {
    // Only original input positions and allocation sources enter the sets.
    // Never append a call chain, even when a recursive group permutes owners.
    std::map<const Function*, std::set<const Function*>> callers;
    std::deque<const Function*> work;
    std::set<const Function*> scheduled;
    auto schedule = [&](const Function* f) {
        if (scheduled.insert(f).second)
            work.push_back(f);
    };
    for (const auto& [f, flow] : flows) {
        for (const auto& call : flow.calls)
            callers[call.target].insert(f);
        if (!flow.calls.empty())
            schedule(f);
    }
    while (!work.empty()) {
        auto f = work.front();
        work.pop_front();
        scheduled.erase(f);
        auto& caller = flows.at(f);
        bool changed = false;
        // Nested calls are recorded in evaluation order. A change in a
        // callee needs to revisit only its direct callers.
        for (const auto& call : caller.calls)
            if (auto callee = flows.find(call.target); callee != flows.end())
                changed |= propagate(caller, call, callee->second);
        if (changed)
            for (auto dependent : callers[f])
                schedule(dependent);
    }

    for (const auto& [_, flow] : flows)
        for (const auto& result : flow.results) {
            auto found = flow.sources.find(result.identity);
            if (found == flow.sources.end())
                continue;
            for (const auto& source : found->second) {
                auto origin = source.parameter ? "argument " + std::to_string(source.parameter) +
                                                     ownerPosition(source.path)
                                               : source.operation;
                flow.contract->ownerOrigins.insert("result" + ownerPosition(result.path) + " from " +
                                                   origin);
            }
        }
}
} // namespace ebi
