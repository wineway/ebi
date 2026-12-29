#pragma once

#include "ebi/core.hpp"

namespace ebi {
enum class Permission { Value, Read, Write, Own };
std::string_view permissionName(Permission permission);
enum class Action { Acquire, Read, Write, Move, Return, Drop };
using ResourceId = unsigned;
using LoanId = unsigned;

// One projection is one source tuple boundary. An empty set supplies
// no constraint on the head. Keep finite domains factored by position.
struct Projection {
    using Tags = std::set<std::string>;
    unsigned field{}, arity{};
    Tags tags;
    bool tagged(std::string_view name) const { return tags.size() == 1 && *tags.begin() == name; }
    auto operator<=>(const Projection&) const = default;
};
using Path = std::vector<Projection>;

struct ResourceEvent {
    Action action;
    ResourceId resource;
    unsigned valueId;
    Loc loc;
    LoanId loan{};
    std::string source;
    bool operator==(const ResourceEvent&) const = default;
};
struct ExistingOwner {
    std::string binding;
    Path path;
    bool operator==(const ExistingOwner&) const = default;
};
struct Cleanup {
    ResourceId resource;
    Path path;
    // Check only these result projections for a transferred owner. Empty
    // means this expression does not deliver the resource to the caller.
    std::vector<Path> forwarded;
    bool immediate{}, exceptionOnly{};
    // A branch can also publish an Erlang variable independent of its value.
    std::string binding;
    // A temporary can also be a reference to an existing owner on another
    // path. Never drop the latter as if this expression had acquired it.
    std::vector<ExistingOwner> existing;
    bool operator==(const Cleanup&) const = default;
};

struct ParameterContract {
    Ty type;
    Permission permission{};
    bool explicitMode{};
    bool local{}, once{};
};

struct UpdateRelation;

// One field of a statically known closure environment. Storage is
// acquired when the closure is built. Invocation has its own convention.
struct ResourceCapture {
    unsigned binding;
    Path path;
    Permission storage, invocation;
    ResourceId resource;
    bool operator==(const ResourceCapture&) const = default;
};
struct ClosureResult {
    Path path;
    Permission invocation;
    std::string source;
    size_t parameter{}; // one-based input, zero denotes a local producer
    Path sourcePath;
    auto operator<=>(const ClosureResult&) const = default;
};

struct FunctionContract {
    static constexpr unsigned version = 2;
    std::vector<ParameterContract> inputs;
    ParameterContract output;
    std::set<std::string> resultSources;
    // Stable correspondence between returned owners and their inputs.
    std::set<std::string> ownerOrigins;
    // Direct return of an input permits only the independently required
    // destructors, in the order specified here. Verify both after emission.
    std::optional<size_t> directForward;
    std::vector<size_t> forwardDrops;
    // A write may retain logical identity without being a direct transfer.
    std::shared_ptr<const UpdateRelation> update;
    std::shared_ptr<const CallbackContract> callbacks;
    std::map<unsigned, std::vector<ResourceCapture>> captures;
    std::set<ClosureResult> closureResults;
    // Projection sites that rely on a callback containing no resource.
    std::map<unsigned, Loc> plainProjections;
    std::set<std::string> permissions;
    std::vector<ResourceEvent> events;
    // Before ownership is committed, an older interface must see only
    // complete initialized buffers. Call sites are local to this program.
    std::set<unsigned> initializedCalls;
    std::map<unsigned, std::vector<Cleanup>> cleanups, argumentCleanups, pendingCleanups;
    // A named binding inside an operand survives the call which uses it.
    std::map<unsigned, std::vector<Cleanup>> boundCleanups;
    // A declaration on an unchecked call cannot vouch for the returned data.
    bool validateResult{};
    bool pure{}, total{};
    bool mayThrow{true}, mayDiverge{true};
};

// These predicates classify a single field after its modes have been
// resolved. An arena has a separate scope and cannot be handed off.
bool resourceBuffer(const Ty& t);
bool resourceHandle(const Ty& t);
bool resourceType(const Ty& t);
bool modeType(const Ty& t);
std::optional<Signature> memorySignature(const Node& x);
void checkContracts(Program& program);
void checkInitialization(Program& program);
struct LocalResults;
struct OwnerFlow;
void checkOwnership(const Function& f, OwnerFlow& flow, const LocalResults& locals);
std::string normalizedContract(const Function& f);
std::string dumpContract(const Function& f);
std::string closureContract(const Function& f);
} // namespace ebi
