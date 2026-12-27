#pragma once

#include "ebi/contracts.hpp"

namespace ebi {
bool byteBuffer(const Ty& type);
// A checked interface records the capability once per parameter, even when
// multiple buffer owners occur in projections of that parameter.
bool containsByteBuffer(const Ty& type);

using SliceBound = std::optional<mpz_class>;
SliceBound literalBytes(const Node& x);

// Each creation gets its own identity, even when the owner and bounds match.
// Projecting or subslicing the value retains the identity and changes its range.
struct SliceLoan {
    unsigned id{};
    ResourceId owner{};
    unsigned argument{};
    Loc created, acquired;
    bool conditional{};
    bool operator==(const SliceLoan&) const = default;
};

struct SliceEffect {
    Loc loc;
    std::string operation;
    bool consumes{};
    SliceBound begin, count;
    bool operator==(const SliceEffect&) const = default;
};

struct SliceState {
    std::map<unsigned, ResourceId> active;
    std::map<unsigned, std::vector<SliceEffect>> effects;

    void join(const SliceState& other);
    void exclude(const SliceLoan& loan);
    void invalidate(ResourceId owner, const SliceEffect& effect);
    void use(const SliceLoan& loan, const SliceBound& begin, const SliceBound& count,
             const Loc& lastUse) const;
};

// Interpret the already checked ownership plan. No second set of rules for
// argument permissions, forwarding, alias identities or cleanup is required.
class SliceLoans {
    const FunctionContract& contract;
    std::map<unsigned, std::vector<const ResourceEvent*>> events;
    std::map<ResourceId, Loc> acquisitions;
    std::map<ResourceId, unsigned> parameters;
    std::map<ResourceId, std::set<ResourceId>> children;
    unsigned nextId{};

public:
    explicit SliceLoans(const Function& f);
    std::vector<SliceLoan> borrow(const Node& call, const Node& arg, SliceState& state,
                                  bool conditional);
    void call(const Node& expr, SliceState& state) const;
    void cleanup(const Node& anchor, SliceState& state, bool immediate) const;
};
} // namespace ebi
