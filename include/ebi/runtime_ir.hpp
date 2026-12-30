#pragma once

#include "ebi/interface.hpp"
#include "ebi/variants.hpp"

namespace ebi {
class Verified;
struct ControlFlow;

// The runtime tree owns its terms. Neither references into the mutable Core
// nor target-specific types, offsets or calling conventions cross this boundary.
struct RuntimeExpr;
using RuntimeNode = std::shared_ptr<const RuntimeExpr>;
using RuntimeNodes = std::vector<RuntimeNode>;

struct RuntimeClause {
    Loc loc;
    RuntimeNodes patterns;
    std::vector<RuntimeNodes> guards;
    RuntimeNodes body;
};
using RuntimeClauses = std::vector<RuntimeClause>;

struct TargetFunction {
    std::string module;
    Key key;
    bool checked{}, external{};
};

struct RuntimeExpr {
    Op op;
    Loc loc;
    std::string text;
    RuntimeNodes args;
    std::string module;
    RuntimeClauses clauses;
    Ty type;
    unsigned valueId{}, binding{};
    std::optional<TargetFunction> target;
    bool tail{}, mayThrow{}, maySuspend{}, fullExpression{};
    bool unpredictable{};
    std::vector<unsigned> captures;
    std::vector<BindingMerge> merges;
    // Only the explicitly marked allocation, never a nested operand.
    std::optional<Loc> stack, gc;
    std::shared_ptr<const VariantAnnotation> variant;

    bool yields() const {
        return op == Op::Call && !target && module == "erlang" && text == "yield" && args.empty();
    }
};

// Only resolved template instances receive this marker. Source names alone
// cannot identify an expansion or a particular Applicative implementation.
enum class TupleExpansion { None, All, Sequence };

// A single direct introduction participates in Monad normalization
// even when optional inlining is disabled. Other proven introductions
// are candidates only for the budgeted producer pass.
enum class MonadBody { Ordinary, Operation, DirectIntroduction, Introduction };
struct RuntimeFunction {
    Key key;
    Loc loc;
    bool exported{};
    RuntimeClauses clauses;
    Key sourceKey;
    bool checkedExport{};
    std::map<std::string, std::vector<Loc>> requirements;
    Types inputs;
    Ty output;
    std::shared_ptr<const FunctionContract> contract;
    std::shared_ptr<const ControlFlow> flow;
    bool requested{}, instance{};
    // Keep selected Behaviour heads separate from structural value shapes.
    Subst constructorBindings;
    TupleExpansion tupleExpansion{TupleExpansion::None};
    // Both the general body and its checked length instances identify the
    // general entry in this module. A private ordinal has no source identity.
    std::optional<Key> indexTemplate;
    // Checked operation or wrapper with a resolved Monad implementation.
    // This identity does not depend on the layout of its result.
    MonadBody monadBody{};
    bool introducesMonad() const {
        return monadBody == MonadBody::DirectIntroduction || monadBody == MonadBody::Introduction;
    }
};

struct RuntimeModule {
    std::string name;
    Loc loc;
    std::vector<RuntimeFunction> functions;
    // Publication metadata only, including exported templates erased from the runtime tree.
    std::string exportedContracts;
};

// An interface, source annotation or user-supplied report cannot construct
// this witness. It is issued only after proof replay and the independent
// source-to-runtime comparison for the very same function contract.
class VerifiedUpdate {
    friend class Verified;
    VerifiedUpdate(const Function& f, unsigned site, std::string rule,
                   std::string declaration, std::shared_ptr<const std::string> source)
        : module(f.module), key(f.runtimeKey()), contract(f.contract), operation(site),
          model(std::move(rule)), theorem(std::move(declaration)), checkedSource(std::move(source)) {}

public:
    const std::string module;
    const Key key;
    const std::shared_ptr<const FunctionContract> contract;
    const unsigned operation;
    const std::string model, theorem;
    const std::shared_ptr<const std::string> checkedSource;
};

struct RuntimeProgram {
    std::vector<RuntimeModule> modules;
    std::string entry;
    unsigned wordBits{64};
    bool needsMemory{};
    bool sendsMessages{};
    std::optional<Loc> firstGcSite;
    std::optional<Loc> firstAllocationSite;
    std::map<std::pair<std::string, Key>, std::shared_ptr<const VerifiedUpdate>> verifiedUpdates;
    // Publication metadata only. It cannot authorize a native update.
    std::vector<MemoryRequest> memoryRequests;
    // Symbolic entities and constants observed by the checked source. Each
    // selected ABI must solve them again before emission.
    std::vector<LayoutSubject> layoutSubjects;
    std::vector<LayoutQuery> layoutQueries;
    // Closed proofs of the form q(T) = q(T) constrain the two expressions
    // within each ABI, without exposing the constant to other code.
    std::vector<std::pair<LayoutQuery,LayoutQuery>> layoutIdentities;
    std::string dump() const;
};

RuntimeProgram lower(Verified checked);
} // namespace ebi
