#pragma once

#include "ebi/contracts.hpp"
#include "projections.hpp"

namespace ebi {
// Value denotes an unannotated position. Locality is an independent
// lifetime constraint and cannot by itself grant access to a resource.
struct PositionMode {
    Permission explicitMode{Permission::Value};
    bool local{};

    Permission permission(Permission fallback) const {
        return explicitMode == Permission::Value ? fallback : explicitMode;
    }
};

Permission permissionQualifier(const Ty& mode);
PositionMode stripModes(Ty& type, PositionMode enclosing = {});
void validatePositionModes(const Ty& type);

struct ResourceAccess {
    Permission permission{Permission::Value};
    bool local{}, conditional{};
};

// Both source checking and native specialization select the convention
// at the same logical field path, independent of its SSA representation.
ResourceAccess resourceAccess(const Ty& type, std::span<const Projection> path);

// Propagate a wrapper down its own branch. It only contributes a
// requirement after the entire path has reached a matching leaf.
template <typename Visit>
void visitPosition(Ty type, std::span<const Projection> path, const Visit& visit,
                   PositionMode mode = {}, Path* matched = nullptr) {
    mode = stripModes(type, mode);
    if (type && type->kind == K::Union) {
        for (const auto& arm : type->args)
            visitPosition(arm, path, visit, mode, matched);
        return;
    }
    if (path.empty() || !type || type->kind == K::Var || type->kind == K::Meta ||
        type->kind == K::Hkt || type->kind == K::Any) {
        visit(type, mode);
        return;
    }
    if (!matchesProjection(type, path.front()))
        return;
    if (matched)
        matched->push_back(tuplePosition(type, path.front().field));
    visitPosition(type->args[path.front().field], path.subspan(1), visit, mode, matched);
    if (matched)
        matched->pop_back();
}

// Match an unknown tag to the compatible positions in the declaration.
// Keep one conservative path if any matching positions can coexist.
std::vector<Path> argumentPositions(const Ty& formal, const Path& path);

// A receiver is the callable at this path. Its explicit mode governs
// the environment only. Parameter modes start afresh at invocation.
template <typename Visit>
void receiverModes(const Ty& type, std::span<const Projection> path, const Visit& visit) {
    visitPosition(type, path, [&](const Ty& field, PositionMode mode) {
        if (field && mode.explicitMode != Permission::Value &&
            (field->kind == K::Fun || field->kind == K::Var || field->kind == K::Hkt ||
             field->kind == K::Meta || field->kind == K::Any))
            visit(mode.explicitMode);
    });
}

// Select callback parameter conventions before computing an instance key.
// Return the original type at each inferred position so a recursive
// caller can revisit it. Null entries are fixed by the declaration.
Subst callbackModes(const Node& call, const Signature& sig, const Types& concrete);
Types inferPayloadModes(const Clauses& clauses, Types& inputs, const Ty& output,
                        const Types* generic = nullptr);
void propagatePayloadModes(std::map<Function*, Types>& parameters);
std::set<std::string> permissionRelations(const Function& function);
} // namespace ebi
