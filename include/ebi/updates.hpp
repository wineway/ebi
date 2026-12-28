#pragma once

#include "ebi/contracts.hpp"

namespace ebi {
// Source identity, old-payload traffic and target storage are independent.
// A source return from Input never vouches for the storage behind a handle.
enum class UpdateSource { Input, Fresh, Other, Unknown, Mixed };
enum class OldPayload { None, Snapshot, Unknown };

struct UpdateStep {
    Loc loc;
    unsigned valueId{};
    std::string operation;
    UpdateSource source{};
    // Operand value IDs, in source order. The output projection is root.
    std::vector<unsigned> arguments;
    bool mayCopyOld{}, mayAllocate{};
    bool operator==(const UpdateStep&) const = default;
};

struct CheckedWrite {
    size_t data{}; // zero-based parameter index
    unsigned write{}, result{}, cleanup{};
    uint64_t offset{};
    // Empty for a binary write. A cell supplies the declaration and the
    // ordered field widths, independent of the target's physical offsets.
    std::string identity, widths;
    // A parameter offset has no literal component. Its index is zero-based.
    std::optional<size_t> offsetInput{};
    bool record() const { return identity.starts_with("record."); }
    unsigned bits(size_t i) const { return 8u * (widths.at(i) - '0'); }
    bool operator==(const CheckedWrite&) const = default;
};

struct UpdateRelation {
    size_t input{}; // zero-based, before erasure
    bool cell{};
    UpdateSource result{UpdateSource::Unknown};
    OldPayload oldPayload{OldPayload::None};
    std::vector<UpdateStep> steps;
    // Only this exact sequence has an independent native artifact audit.
    std::optional<CheckedWrite> checkedWrite;
    bool returns{}, unknownCalls{}, writesOnReturn{};
    std::optional<Loc> divergentReturn;
    bool operator==(const UpdateRelation&) const = default;
};

std::string_view sourceName(UpdateSource source);
std::string_view trafficName(OldPayload traffic);
std::string dumpUpdate(const UpdateRelation& relation);
void inferUpdates(Program& program);
} // namespace ebi
