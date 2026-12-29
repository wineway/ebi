#pragma once

#include "ebi/contracts.hpp"

#include <algorithm>
#include <span>

namespace ebi {
// Only a closed domain of literal atoms can rule out another tag.
inline Projection::Tags headTags(const Ty& head) {
    if (head && head->kind == K::Literal)
        return {head->name};
    Projection::Tags tags;
    if (head && head->kind == K::Union) {
        for (const auto& arm : head->args) {
            if (arm->kind != K::Literal)
                return {};
            tags.insert(arm->name);
        }
    }
    return tags;
}
inline Projection::Tags tupleTags(const Ty& t) {
    if (t && t->kind == K::Product && !t->args.empty())
        return headTags(t->args.front());
    return {};
}
template <typename Term>
Projection::Tags tupleTags(const Term& p) {
    if (p.op == Op::Match) {
        if (auto tags = tupleTags(*p.args[0]); !tags.empty())
            return tags;
        return tupleTags(*p.args[1]);
    }
    if (p.op == Op::Tuple && !p.args.empty() && p.args[0]->op == Op::Atom)
        return {p.args.front()->text};
    return tupleTags(p.type);
}
inline Projection tuplePosition(const Ty& type, unsigned field) {
    return {field, static_cast<unsigned>(type->args.size()), tupleTags(type)};
}
template <typename Term>
Projection tuplePosition(const Term& term, unsigned field) {
    return {field, static_cast<unsigned>(term.args.size()), tupleTags(term)};
}
inline bool compatibleShapes(const Projection& a, const Projection& b) {
    if (a.arity && b.arity && a.arity != b.arity)
        return false;
    return a.tags.empty() || b.tags.empty() ||
           std::ranges::any_of(a.tags, [&](const auto& name) { return b.tags.contains(name); });
}

// Both positions have already been proved compatible. A missing bound
// contributes no information, never an empty intersection.
inline void narrowProjection(Projection& step, const Projection& other) {
    if (!step.arity)
        step.arity = other.arity;
    if (step.tags.empty())
        step.tags = other.tags;
    else if (!other.tags.empty())
        std::erase_if(step.tags, [&](const auto& tag) { return !other.tags.contains(tag); });
}
inline bool compatibleProjections(const Projection& a, const Projection& b) {
    return a.field == b.field && compatibleShapes(a, b);
}
inline bool matchesProjection(const Ty& type, const Projection& step) {
    return type && type->kind == K::Product && step.field < type->args.size() &&
           compatibleShapes(step, tuplePosition(type, step.field));
}

// Refine a use locally, preserving the incoming path in the environment.
// A union can exclude a path only if every alternative excludes it. Keep
// the union of surviving tag domains at each boundary. This may forget
// correlations, but can never rule out a feasible path.
inline bool refinePath(const Ty& type, std::span<Projection> path) {
    if (!type || path.empty())
        return true;
    if (modeType(type))
        return refinePath(type->args.front(), path);
    if (type->kind == K::Union) {
        Path joined;
        for (const auto& arm : type->args) {
            Path next(path.begin(), path.end());
            if (!refinePath(arm, next))
                continue;
            if (joined.empty()) {
                joined = std::move(next);
                continue;
            }
            for (size_t i = 0; i < next.size(); ++i) {
                auto& step = joined[i];
                if (step.arity != next[i].arity)
                    step.arity = 0;
                if (next[i].tags.empty())
                    step.tags.clear();
                else if (!step.tags.empty())
                    step.tags.merge(next[i].tags);
            }
        }
        if (joined.empty())
            return false;
        std::ranges::move(joined, path.begin());
        return true;
    }
    if (type->kind != K::Product)
        return type->kind != K::Literal;
    auto& step = path.front();
    if (!matchesProjection(type, step))
        return false;
    narrowProjection(step, tuplePosition(type, step.field));
    return refinePath(type->args[step.field], path.subspan(1));
}

inline bool mayProject(const Ty& type, Path path) {
    return refinePath(type, path);
}

// Two projections are mutually exclusive only when the same enclosing
// value would have to have two incompatible shapes. Different field numbers
// alone do not prove exclusivity: both fields of a tuple exist together.
inline bool exclusive(const Path& a, const Path& b) {
    for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        if (!compatibleShapes(a[i], b[i]))
            return true;
        if (a[i].field != b[i].field)
            break;
    }
    return false;
}
// The actual argument may have a more precise tag than the declaration.
inline bool compatiblePaths(const Path& left, const Path& right) {
    return std::ranges::equal(left, right, compatibleProjections);
}
} // namespace ebi
