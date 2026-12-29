#pragma once

#include "ebi/contracts.hpp"

namespace ebi {
// A requirement belongs to a parameter, even when the eventual application
// happens in a wrapper or in a closure. Evidence belongs to a particular
// actual argument. Do not turn a function type into a guarantee of purity.
enum class CallbackEffect { Runtime, Pure, Total };
std::string_view callbackEffectName(CallbackEffect effect);

struct CallbackRequirement {
    size_t parameter; // zero-based
    CallbackEffect effect;
    Loc call;
    std::string owner;
    bool onResult{};
};
struct CallbackEvidence {
    Loc argument, call;
    CallbackEffect effect;
    std::string target;
};
// Paths use positions in the checked signature. Local variable names and
// compilation-local value IDs never identify a dependency in an interface.
struct CallbackForward {
    std::string source, operation, argument;
    bool single{};
    auto operator<=>(const CallbackForward&) const = default;
};
// Structural paths for the ownership checker. The printed paths above
// are for interface comparison and never parsed back into permissions.
struct CallbackSlot {
    size_t parameter;
    Path fields;
    auto operator<=>(const CallbackSlot&) const = default;
};
struct CallbackResult {
    CallbackSlot source;
    Path fields;
    bool captured{};
    auto operator<=>(const CallbackResult&) const = default;
};
enum class CallbackAccess { Transfer, Exclusive, Copy, ReadOnly, Borrowed };
std::string_view callbackAccessName(CallbackAccess access);
struct CallbackUse {
    unsigned calls{};
    std::set<CallbackResult> retained;
    std::set<CallbackAccess> access;
};
// Concrete closure produced by a call, possibly by invoking a callback
// through one or more forwarding functions. This is local evidence only.
struct CallbackCreation {
    const Function* owner;
    unsigned lambda;
    Path fields;
    auto operator<=>(const CallbackCreation&) const = default;
};
using CallbackCreations = std::map<unsigned, std::set<CallbackCreation>>;
// A checked projection can depend on both a symbolic input and a
// concrete closure supplied through a chain of forwarding calls.
struct CallbackProjection {
    std::map<const Function*, std::set<CallbackSlot>> inputs;
    std::set<CallbackCreation> closures;
    bool unknown{};
};
struct CallbackContract {
    std::vector<CallbackRequirement> requirements;
    std::vector<CallbackEvidence> evidence;
    std::set<size_t> returned, captured;
    std::map<size_t, unsigned> maximumCalls; // 2 denotes two or more
    std::map<CallbackForward, unsigned> forwards;
    std::map<CallbackSlot, unsigned> calls;
    std::map<CallbackSlot, std::set<CallbackAccess>> access;
    std::set<CallbackResult> results;
    // Instantiated uses of local closures, including indirect calls to a
    // known receiver. Value IDs are local to the rechecked program.
    std::map<unsigned, std::map<CallbackSlot, CallbackUse>> sites;
    std::map<unsigned, CallbackProjection> projections;
    CallbackCreations created;
    std::map<size_t, CallbackCreations> instantiated;
    std::set<unsigned> returnedByLambda;
    std::optional<CallbackUse> use(unsigned site, const CallbackSlot& slot,
                                   const CallbackContract* receiver) const;
    std::set<unsigned> escapingLambdas, uncheckedLambdas;
    bool pure{};
};

struct EffectGraph;
EffectGraph checkCallbacks(Program& program);
std::string dumpCallbacks(const Function& function);
} // namespace ebi
