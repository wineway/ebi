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
// Aliases share an identity. A reborrow of a writer has its own lifetime
// and remembers which loan supplied its permission.
struct SliceLoan {
    unsigned id{};
    ResourceId owner{};
    unsigned argument{};
    Loc created, acquired;
    bool conditional{};
    bool exclusive{};
    unsigned selection{};
    // Exceptional exits can outlive the child and intermediate subviews.
    std::vector<unsigned> ancestors;
    bool sameStorage(const SliceLoan& other) const {
        return id && other.id && owner == other.owner && (owner || argument == other.argument);
    }
    bool operator==(const SliceLoan&) const = default;
};

struct SliceEffect {
    Loc loc;
    std::string operation;
    bool consumes{};
    SliceBound begin, count;
    bool read{};
    unsigned selection{};
    bool operator==(const SliceEffect&) const = default;
    bool disjoint(const SliceBound& start, const SliceBound& size) const;
};

struct SliceState {
    std::map<unsigned, SliceLoan> active;
    std::map<unsigned, std::vector<SliceEffect>> effects;

    void join(const SliceState& other);
    void exclude(const SliceLoan& loan);
    void invalidate(ResourceId owner, const SliceEffect& effect);
    void access(const SliceLoan& through, const SliceEffect& effect);
    void suspend(const Loc& loc);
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
    SliceLoan parameter(unsigned argument, const Loc& loc, SliceState& state);
    SliceLoan reborrow(const SliceLoan& source, const Node& call, SliceState& state,
                       bool conditional, bool exclusive);
    void call(const Node& expr, SliceState& state) const;
    void cleanup(const Node& anchor, SliceState& state, bool immediate) const;
};
} // namespace ebi
