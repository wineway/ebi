#pragma once

#include "ebi/stack_plan.hpp"
#include "integer_domain.hpp"
#include "lower.hpp"
#include "native_image.hpp"
#include "record_reuse.hpp"
#include "resource_specialization.hpp"
#include "sequence_plan.hpp"
#include "variant_abi.hpp"
#include "variant_audit.hpp"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/ValueHandle.h>

#include <algorithm>

namespace ebi::aot {
using V = llvm::Value;
using T = llvm::Type;
using Block = llvm::BasicBlock;
using KeyedFunction = std::pair<std::string, Key>;
bool listLookupBody(const std::string& module, const RuntimeFunction& function);
bool indexedVector(const Ty& type);
std::optional<uint64_t> vectorExtent(const Ty& type, const Loc& loc);
bool supportsPendingOwners(const RuntimeFunction& function, bool handle = false,
                           bool tagged = false);
struct LocalClosure;
class RecordReuseIR;

struct Value {
    static constexpr unsigned maxIntegerWidth = 2048;
    enum Kind {
        Int,
        Float,
        Bool,
        Atom,
        Process,
        Aggregate,
        View,
        BufferView,
        Result,
        Buffer,
        Cell,
        Bytes,
        ByteRoot,
        Command,
        Arena,
        StackBuffer,
        StackSlot,
        Variant,
        Callback,
        DeferredSequence,
        Numeric
    } kind;
    // View has the ordinary (pointer, length) ABI. BufferView keeps the
    // opaque handle, byte offset and length within checked code.
    // ByteRoot carries only a process-local root number, including across waits.
    // A result is (status, optional payload). Aggregate fields stay ordered.
    // A numeric union keeps the tag in data and one SSA field per format.
    V* data{};
    bool negative{};
    V* length{};
    Ty type;
    std::vector<Value> fields;
    V* offset{};
    // A finite choice of local targets has an SSA index in data and
    // static environments in fields. No code pointer is materialized.
    bool callbackChoice() const { return kind == Callback && data; }
    bool resourceCallback() const;
    bool consumingCallback() const;
    const TargetFunction* callback{};
    Ty logical;
    // An unchanged private variant may reuse its original bits. For
    // pointer-passed arguments imageType records the exact source layout.
    V* physical{};
    std::shared_ptr<const LocalClosure> closure;
    // Only immutable literal backing storage may cross a local tuple join.
    bool literalBytes{};
    // Write access originates at an allocation or checked exclusive input.
    // Read-only subviews always clear it, even for a writable parent.
    bool writableBytes{};
    // A view of a private stage or of one of its subranges cannot be
    // forwarded when its producer frame is reused or removed.
    bool localSequence{};
    // A planned single-use stage holds its evaluated callback and input
    // until the matching reduction. It cannot be converted to a native view.
    const RuntimeExpr* deferred{};
    // Facts about this particular active SSA value. A consumer's requested
    // type or an unchecked host declaration does not establish membership.
    Ty integerFacts;
    Ty imageType;
    // A handle column synthesized for a missing alternative has no
    // acquisition. Only the tag check can make this column unreachable.
    bool inactiveHandle{};
    // Identify a direct constructor when checking its actual publication.
    const RuntimeExpr* construction{};
    // Only a direct Boolean test may consume the source opt-in.
    const RuntimeExpr* decisionUse{};
    static Value bufferView(V* handle, V* start, V* size, bool writable) {
        Value result{BufferView, handle, false, size, {}, {}, start};
        result.writableBytes = writable;
        return result;
    }
    static Value ok(V* status, Value payload) {
        return {Result, status, false, nullptr, {}, {std::move(payload)}};
    }
    const Ty& domain() const { return logical ? logical : type; }
    Ty tupleHeadDomain() const {
        if (kind != Aggregate || fields.empty())
            return {};
        if (const auto& head = fields.front().domain())
            return head;
        const auto& tuple = domain();
        return tuple && tuple->kind == K::Product && !tuple->args.empty() ? tuple->args.front()
                                                                          : Ty{};
    }
    unsigned width() const { return data->getType()->getIntegerBitWidth(); }
};
// An absent normal edge means emission already terminated this path.
// No tag, placeholder payload or closure is produced in the generated code.
using Normal = std::optional<Value>;
using Values = std::vector<Value>;

// A join either has distinct CFG predecessors, or one set of initialized
// SSA columns selected by mutually exclusive constructor predicates.
struct JoinEdges {
    llvm::ArrayRef<Block*> blocks;
    llvm::ArrayRef<V*> predicates;
    JoinEdges(const std::vector<Block*>& from) : blocks(from) {}
    explicit JoinEdges(llvm::ArrayRef<V*> selected) : predicates(selected) {}
    size_t size() const { return blocks.size() + predicates.size(); }
    V* merge(llvm::IRBuilder<>& builder, T* format, const char* name,
             llvm::function_ref<V*(size_t)> incoming) const;
};

struct Env {
    std::map<unsigned, Value> names;
    // Earlier strict operands live across a later suspending try. They are
    // consumed by their original parent, never published as source bindings.
    std::map<const RuntimeExpr*, Value> evaluated;
};
using OnSuccess = llvm::function_ref<void(const Value&, Env&)>;

// A compile-time environment. Each entry already dominates creation of this
// callback. It has no address in the generated program or public ABI.
struct LocalClosure {
    RuntimeNode source;
    std::map<unsigned, Value> captures;
    const FunctionContract* contract{};
    bool resources{}, consuming{};
    // Bindings and projections into the static environment. Only the
    // owned handle values participate in transfer and cleanup.
    std::vector<std::pair<unsigned, std::vector<size_t>>> owned;
};

struct Definition {
    const RuntimeFunction& source;
    llvm::Function* function;
    Ty payload;
    bool tagged;
    bool boundary;
    bool command{};
    const StackPlan* slots{};
    size_t waitGroup{}; // Strongly connected component of the waiting call graph.
    std::vector<std::optional<VariantLayout>> variantInputs;
    std::optional<VariantLayout> variantOutput;
    std::vector<std::optional<NativeImage>> imageInputs;
    std::optional<NativeImage> imageOutput;
    const RecordReuseSite* update{};
    const RecordReuseChain* writer{};
    const RecordReuseLoop* recordLoop{};
    bool slotInput(unsigned input) const {
        return writer ? writer->input == input : update && update->input == input;
    }
    bool callerSlot() const { return slots && slots->callerSlot; }
};

// This list lives in the compiler. A conditional owner reuses the producing
// operation's success bit. Direct ownership transfers need no runtime flag.
struct Owner {
    Value::Kind kind;
    V* identity;
    V* acquired;
    V* slot{};
    size_t afterDepth{};
    unsigned origin{};
    // A join can give one incoming handle a second SSA name on only
    // some edges. Each such holder has a disjoint acquisition predicate.
    std::vector<V*> aliases;
    bool names(V* value) const {
        return identity == value || std::ranges::contains(aliases, value);
    }
    bool operator==(const Owner&) const = default;
};

// Each native segment has its own SSA predecessors and owner identities.
struct NormalJoin {
    Block* block;
    std::vector<Owner> owners;
    std::vector<Block*> exits;
    Values results;
    std::vector<std::vector<Owner>> closurePaths;
};

// Cleanup prevents a jump but preserves the source tail position. Only
// an actual value use in an enclosing application breaks that path.
enum class ReturnPath { Value, Direct, Cleanup };

// Exception paths can be emitted deep inside a specialized callback.
// Its caller's handler or after clause still belongs to the expansion
// that established it, including its lexical transfer contract.
struct ExpansionContext {
    bool tupleScope{};
    ReturnPath returns{ReturnPath::Direct};
    ReturnPath through(const RuntimeNode& node, bool cleanup = false) const {
        if (!node->tail || returns == ReturnPath::Value)
            return ReturnPath::Value;
        return cleanup ? ReturnPath::Cleanup : returns;
    }
    const FunctionContract* contract{};
    RuntimeNode site;
    std::vector<unsigned> path;
    // Nested continuations may share a concrete bind/2. Re-entering the
    // same checked site with the same target closes a static cycle.
    std::set<std::pair<KeyedFunction, unsigned>> expanding;
    std::set<const RuntimeExpr*> applying;
};

// While the body runs, cleanup and its lexical bindings are active. While
// cleanup runs, a value or exception is pending instead. Neither state may
// refer to the native frame of an earlier invocation after a receive.
struct AfterScope {
    RuntimeNode cleanup;
    Env bindings;
    std::optional<Value> result;
    V* error{};
    // A handler survives suspension, but each continuation has its own
    // basic blocks and owner identities. Only the prefix length is shared.
    std::map<Status, std::vector<const RuntimeClause*>> handlers;
    size_t protectedDepth{};
    std::map<std::pair<llvm::Function*, Status>, Block*> catchBlocks;
    // Valid only while lowering this expression. Resumption blocks are
    // built synchronously, with their own reloaded copies of bindings.
    OnSuccess next{};
    RuntimeNode source;
    bool discarded{};
    std::optional<NormalJoin> join;
    ExpansionContext context;
};

struct Reduction {
    size_t view, index, accumulator;
    uint64_t lengthBound;
    const RuntimeExpr* conversion;
};

class Emitter {
    const RuntimeProgram& program;
    const RuntimeModule& owner;
    llvm::Module& output;
    llvm::LLVMContext& context;
    llvm::IRBuilder<> b;
    bool probe, versionLoops, contextual, processes;
    bool variantLayouts, normalizeMonads, allowInline, fuseSequences;
    const HostInteger* host;
    std::optional<CpuLimit> cpuLimit;
    bool separateUnits;
    ConditionalInputs* conditionalInputs;
    struct Decision {
        llvm::WeakVH test, argument;
        const RuntimeFunction* source;
        unsigned index;
    };
    struct Actual {
        llvm::WeakVH call, value;
        const RuntimeExpr* source;
        unsigned index;
    };
    std::map<llvm::Argument*, unsigned> booleanInputs;
    std::map<const RuntimeExpr*, V*> markedOperands;
    std::vector<Actual> markedCalls;
    std::vector<Decision> pendingDecisions;
    void decision(llvm::Instruction& test, const Value& subject);
    void noteMarkedCall(const RuntimeNode& node, llvm::CallInst& call);
    void finishDecisions();
    llvm::SmallVector<llvm::Argument*> reductionLengths;
    std::set<KeyedFunction> listLookups;
    llvm::json::Array hostCalls;
    llvm::json::Array processCalls;
    V* runtimeContext{};
    std::vector<Owner> owners;
    // A transient SSA use ties a transfer to the precise input, checked
    // recipient and operand. All witnesses are erased before optimization.
    struct Handoff {
        llvm::FreezeInst* marker;
        V* input;
        Loc loc;
        std::string target;
        unsigned operand;
        llvm::PHINode* loop;
    };
    struct Acquisition {
        Loc loc;
        unsigned valueId;
    };
    std::vector<Acquisition> acquisitions;
    std::vector<Handoff> handoffs;
    llvm::json::Array handoffReport;
    void noteHandoff(const Owner& owner, const Loc& loc, unsigned valueId, std::string_view kind,
                     std::string_view target, unsigned operand, const std::string& path = {});
    void checkBinding(const RuntimeNode& pat, const Value& input, const Value& bound,
                      const std::string& path = {});
    void eraseHandoffs();
    std::vector<ResultRead> resultReads;
    std::vector<llvm::Instruction*> localChoices;
    void finishLocalChoices();
    std::vector<AfterScope> afterScopes;
    std::map<KeyedFunction, Definition> definitions;
    // The ordinary call graph keeps its read-only inputs and separate results.
    // A private update is usable only at the specific sites in this plan.
    RecordReuseIR* recordTrace{};
    const RecordReusePlan* recordPlan{};
    std::map<std::string, Definition> localUpdates;
    V* recordChoice{};
    bool recordSelector{};
    void declareLocalUpdates();
    bool forwardRecord(const RuntimeNode& node, const Definition& callee, std::vector<V*>& args);
    llvm::Function* localUpdate(const RuntimeNode& call, const Definition& callee,
                                std::vector<V*>& args, V*& slot, T* type);
    std::map<KeyedFunction, const RuntimeFunction*> inlineBodies;
    std::set<KeyedFunction> tupleBodies;
    ExpansionContext specialization;
    bool specialized() const {
        return !specialization.expanding.empty() || !specialization.applying.empty();
    }
    const FunctionContract* activeContract() const {
        return specialization.contract ? specialization.contract : current->source.contract.get();
    }
    void specializeHandoff(const Value& value, const RuntimeNode& site, const std::string& target,
                           unsigned argument, size_t first = 0, const std::string& path = {},
                           V* condition = nullptr);
    bool specializeArgument(const Value& input, const Ty& formal, const RuntimeNode& call,
                            const std::string& target, size_t index,
                            const FunctionContract* contract, ArgumentPaths& supplied);
    unsigned retainedInstances{}, specializedCalls{}, variantPacks{}, variantUnpacks{};
    llvm::json::Array binds;
    struct TailEdge {
        llvm::Function* callee;
        Loc loc;
        llvm::CallInst* transfer{};
        size_t operation{};
        bool retainsOwners{};
    };
    std::map<llvm::Function*, std::vector<TailEdge>> tailEdges;
    StackPlans stackPlans;
    llvm::json::Array stackSites;
    llvm::json::Array waits;
    llvm::json::Array yields;
    llvm::json::Array invokes;
    struct Resident;
    Resident* resident{};
    void returnStatus(V* status, llvm::CallInst* transfer = nullptr);
    std::set<KeyedFunction> waiters;
    std::set<const RuntimeExpr*> resumableTries;
    std::map<std::string, unsigned> atoms;
    std::map<std::string, Status> errorAtoms;
    std::map<const RuntimeExpr*, SequenceChain> sequencePlans;
    llvm::json::Array sequenceLoops;
    std::map<llvm::Function*, uint64_t> sequenceScratch;
    std::map<size_t, llvm::PHINode*> sequenceLengths;
    Definition* current{};
    Block* head{};
    bool inGuard{};
    bool matchingOnlyClause{};
    std::vector<llvm::PHINode*> loopArgs;
    llvm::json::Array reports;
    llvm::json::Array operations;
    llvm::json::Array ownership;
    llvm::json::Array cells;
    // The checked identity and shape fix all offsets on this module's target.
    std::map<std::pair<std::string, std::string>, llvm::GlobalVariable*> cellDescriptors;
    llvm::json::Array versions;
    const Reduction* active{};

    [[noreturn]] static void reject(const Loc& loc, const std::string& reason);
    Block* block(std::string_view name);
    void branch(V* condition, Block* failure, const Value* subject = nullptr);
    void require(V* condition, unsigned status);
    void propagate(V* status, bool tagged, bool runtimeOnly = false);
    void failBlock(Block* failure, V* status);
    void release(const Owner& owner);
    void releaseLocals(size_t first, const Value& result);
    void unwind();
    void stop(V* status);
    void discard(const RuntimeNode& node, const Value& result);
    void acquire(const Value& value, V* acquired, V* slot = nullptr,
                 const RuntimeExpr* site = nullptr);
    V* transfer(const Value& value, const Loc& loc, V* physical, std::string target,
                unsigned operand, unsigned valueId = 0, llvm::PHINode* loop = nullptr);
    static bool takes(const Ty& raw);
    V* runtimeCall(llvm::StringRef name, llvm::ArrayRef<V*> args);
    V* processError(V* status);
    V* processStatus(V* status);
    V* resourceStatus(V* raw, bool allocation, bool bounds = false, bool regional = false);
    Value memory(const RuntimeNode& node, const Values& args);
    Value cell(const RuntimeNode& node, const Values& args);
    V* cellArray(const Ty& type, const Value& input, const Loc& loc);
    static bool needsImage(const Ty& type);
    NativeImage imageLayout(const Ty& type, const Loc& loc, ImageUse use = ImageUse::Call);
    llvm::json::Object describeImage(const NativeImage& image, const Loc& loc);
    llvm::AllocaInst* imageSlot(const NativeImage& image, const Loc& loc,
                                ImageUse use = ImageUse::Call);
    V* prepareImage(const NativeImage& image, const Value& value, const Loc& loc);
    void writeImage(const NativeImage& image, const Value& value, V* address, const Loc& loc);
    void writeSum(const NativeImage& image, const Value& value, V* address, const Loc& loc);
    Value readImage(const NativeImage& image, V* address, V* live, const Loc& loc,
                    ImageSource source);
    void mergeGuarded(Value& value, Block* before, Block* loaded);
    void checkRecord(const Value& value, const Ty& type, const Loc& loc);
    struct PreparedFields {
        llvm::StructType* layout;
        std::vector<V*> values;
    };
    PreparedFields prepareFields(const Value& value, const Ty& type, const Loc& loc);
    llvm::SmallVector<llvm::StoreInst*> storeFields(const PreparedFields& fields, V* destination,
                                                    const std::set<unsigned>* writes = nullptr);
    Value bytes(const RuntimeNode& node);
    Value byteRootSize(const Value& value);
    llvm::AllocaInst* temporary(T* type);
    T* stackStorage(const Ty& physical, const Loc& loc);
    T* arrayStorage(const Ty& physical, const Loc& loc);
    V* stackDestination(const RuntimeNode& node, const Ty& physical);
    Value stackValue(const Ty& physical, V* destination, const Loc& loc);
    Value stackTuple(const RuntimeNode& node, const Values& fields);
    Value stackArray(const RuntimeNode& node, const Values& evaluated);
    llvm::json::Object describeStack(const Ty& physical, const Loc& loc);
    unsigned atomId(const std::string& name);
    bool literalError(const RuntimeNode& node);
    void collectErrorAtoms();
    Value atomValue(const std::string& name);
    V* atomCode(const Value& value, const Loc& loc);
    Value asResult(const Value& value, const Loc& loc);
    std::optional<VariantLayout> variantLayout(const Ty& type, const Loc& loc);
    V* packVariant(const Value& value, const VariantLayout& layout, const Loc& loc);
    Value unpackVariant(V* packed, const VariantLayout& layout, const Loc& loc);
    llvm::json::Object describeVariant(const VariantLayout& layout);
    static const Ty& variantArm(const Ty& type, size_t i) {
        return type->kind == K::Union ? type->args.at(i) : type;
    }
    static Ty expandTupleHeads(const Ty& type);
    static Ty localShape(const Ty& type, const Loc& loc);
    void refineValue(Value& item, const Ty& domain, const Loc& loc);
    std::optional<VariantShape> columnShape(const Ty& type, const Loc& loc);
    struct VariantSelection {
        V* ordinal{};
        std::map<unsigned, Value> arms;
    };
    V* memberOf(const Value& item, const Ty& source, const Ty& target, const Loc& loc);
    std::pair<V*, Values> tupleAlternatives(const Value& value, const Ty& heads, const Loc& loc);
    VariantSelection selectVariant(const Value& value, llvm::ArrayRef<Ty> targets, const Loc& loc);
    Value asVariant(const Value& value, const Ty& type, const Loc& loc);
    Value logicalTuple(const Value& value, const Loc& loc);
    Value mergeValues(const Values& values, JoinEdges exits, const Ty& type, const Loc& loc,
                      bool localProduct = false);
    using NativeCalls = std::vector<std::pair<const RuntimeModule*, const RuntimeFunction*>>;
    NativeCalls planCalls();
    struct BindVariant {
        RuntimeNode site;
        Ty input, output;
        unsigned success;
        const RuntimeClause* continuation;
    };
    std::optional<BindVariant> recognizeBind(const RuntimeNode& node, const Env& env);
    std::optional<BindVariant> bindPlan(const RuntimeNode& site, const RuntimeClauses& choices,
                                        const Ty& input, const Ty& output, const std::string& tag,
                                        const TargetFunction& next, std::string_view form);
    std::optional<Value> lowerBind(const BindVariant& plan, const Values& inputs,
                                   const Env& outer, bool tail);

    static bool view(const Ty& type);
    static bool booleanType(const Ty& type);
    struct NumericLayout {
        llvm::StructType* slot;
        T* integer;
        unsigned formats;
        std::optional<IntegerStorage> integers;
    };
    struct EncodedNumeric {
        V* tag;
        V* bits;
        llvm::StructType* slot;
    };
    static bool numericUnion(const Ty& type);
    V* numericMember(const Value& value, const Ty& type, const Loc& loc);
    Value numericColumn(Value value, const Ty& type, const Loc& loc);
    NumericLayout numericLayout(const Ty& type, const Loc& loc);
    void describeNumeric(llvm::json::Object& info, const Ty& type, const Loc& loc);
    EncodedNumeric encodeNumeric(const Value& value, const Ty& type, const Loc& loc);
    Value unpackNumeric(const Ty& type, V* tag, V* bits, const Loc& loc, bool validate = false);
    Normal mergeNumeric(const Values& values, JoinEdges exits, const Ty& expected, const Loc& loc);
    Value tupleField(const Value& value, size_t field, llvm::ArrayRef<unsigned> choices,
                     const Loc& loc);
    Value narrowNumeric(Value value, const Ty& type, const Loc& loc);
    V* compareNumeric(const std::string& op, const Value& lhs, const Value& rhs, const Loc& loc);
    Value castNumeric(const RuntimeNode& node, const Value& value);
    T* storage(const Ty& type, const Loc& loc, bool nativeABI = false);
    Ty resultType(const Ty& type, bool& tagged, const Loc& loc);
    Value unpack(const Ty& type, V* scalar, V* length, const Loc& loc);
    std::pair<Value, V*> readPayload(const Ty& payload, T* type, V* dest, V* status, const Loc& loc,
                                     const NativeImage* image = nullptr);
    V* pack(const Value& value, const Ty& type, const Loc& loc);
    V* fits(const Value& value, const Ty& type, const Loc& loc);
    V* fitsStorage(const Value& value, const IntegerStorage& storage, const Ty& facts);
    V* finite(V* value);
    void validateIndices(const Values& inputs);
    Normal indexedLiteral(const RuntimeNode& node, const Ty& type, Env& env);
    bool indexedFold(const Values& inputs);
    void validateInputs(const Values& inputs);
    void scan(const Value& input);
    void declare(const RuntimeModule& module, const RuntimeFunction& function);
    void define(Definition& definition);
    std::optional<Reduction> reduction();
    void loop(const Reduction* proof, const Values& initial);
    Value loopImage(Value value, llvm::PHINode* address);
    void completeLoopImage(const Value& value, const NativeImage& image, const Loc& loc);
    void preserveLoopInputs(const Values& inputs);
    llvm::json::Object describe(const Ty& type, const Loc& loc);

    Value constant(const std::string& text, const Loc& loc);
    V* extend(const Value& value, unsigned width);
    Value arithmetic(const std::string& op, const Value& lhs, const Value& rhs, const Loc& loc);
    V* compare(const std::string& op, const Value& lhs, const Value& rhs, const Loc& loc);
    Normal operation(const RuntimeNode& node, Env& env);
    Value cast(const RuntimeNode& node, const Value& value);
    Value collection(const RuntimeNode& node, const Values& args);
    Value numericSequence(const RuntimeNode& node, const Values& args);
    Normal sequenceCallback(const RuntimeNode& operation, const Value& fn, Value input);
    Value bufferSlice(const RuntimeNode& node, const Value& data, V* valid, V* index, V* size,
                      V* storedByte);

    void pattern(const RuntimeNode& pattern, const Value& value, Env& env, Block* failure,
                 bool direct = false);
    void guards(const RuntimeClause& clause, Env& env, Block* failure);
    void dispatchClauses(const RuntimeClauses& choices, const Values& inputs, const Env& outer,
                         Status miss, llvm::function_ref<void(size_t, Env&)> emit);
    void clauses(const RuntimeClauses& clauses, const Values& inputs, const Env& outer,
                 Status miss = FunctionClause);
    Normal selection(const RuntimeNode& node, Env& env);
    Normal selection(const RuntimeFunction& function, const Values& inputs, const Ty& outputType);
    Value tupleArgument(Value value, const Ty& type, const Loc& loc);
    Normal selectClauses(const RuntimeClauses& clauses, const Values& inputs, Env& env,
                         const std::vector<BindingMerge>& merges, const Ty& type, const Loc& loc,
                         Status miss = FunctionClause, std::optional<size_t> before = {},
                         unsigned control = 0);
    void joinOwners(const std::vector<Owner>& incoming,
                    const std::vector<std::vector<Owner>>& paths, const std::vector<Block*>& exits,
                    const Value& result, const Loc& loc);
    bool emitStatement(const RuntimeNode& node, Env& env);
    Normal blockValue(const RuntimeNodes& body, Env& env);
    void sequence(const RuntimeNodes& body, Env& env);
    void finalizeTailCalls();
    void findWaiters();
    bool mayWait(const RuntimeNode& call) const;
    struct Continuation;
    void invoke(const RuntimeNode& call, const RuntimeNode& pattern, const RuntimeNodes& rest,
                Env& env);
    void receive(const RuntimeNode& node, const Env& env);
    void yield(const RuntimeNode& node, const RuntimeNode& match, const RuntimeNodes& rest,
               const Env& env);
    void bindScope(const RuntimeNode& node, const Env& env, OnSuccess next, bool discarded = false);
    void finishBinds(size_t depth);
    void joinNormal(AfterScope& scope, const Value& result);
    void runAfter(const AfterScope& scope, const Value* result, V* error);
    void bindExpression(const RuntimeNode& node, Env& env, OnSuccess next, bool discarded = false);
    void bindBlock(llvm::ArrayRef<RuntimeNode> body, Env& env, OnSuccess next);
    void bindOperands(llvm::ArrayRef<RuntimeNode> args, Env& env,
                      llvm::function_ref<void(Env&)> ready);
    void emitTail(const RuntimeNode& node, Env& env);
    Normal protectedValue(const RuntimeNode& node, Env& env, bool resultUsed);
    void protectedSequence(const RuntimeNode& node, Env& env);
    void handleError(AfterScope& scope, V* error);
    void completeScope(const Value* result, V* error, const Loc& loc);
    std::optional<Values> operands(llvm::ArrayRef<RuntimeNode> nodes, Env& env);
    Normal expression(const RuntimeNode& node, Env& env, bool resultUsed = true);
    Normal emitExpression(const RuntimeNode& node, Env& env, bool resultUsed);
    Normal call(const RuntimeNode& node, Env& env);
    Value hostCall(const RuntimeNode& node);
    Value processId(const RuntimeNode& node);
    Value spawnProcess(const RuntimeNode& node, Env& env);
    Normal listLookup(const RuntimeNode& node, Env& env);
    std::optional<Value> emitCallback(const RuntimeNode& node, Env& env, bool terminal);
    Normal callback(const RuntimeNode& node, Env& env) { return emitCallback(node, env, false); }
    void closureFields(Value& value);
    void captureFields(LocalClosure& closure);
    Value joinClosures(const Values& values, JoinEdges exits, const Loc& loc);
    Normal applyChoice(const Value& receiver, const RuntimeNode& node, const Values& inputs,
                       bool tail, bool terminal);
    Normal applyClosure(const Value& receiver, const RuntimeNode& node, const Values& inputs,
                        bool tail, bool terminal);
    void prepareCallback(const Values& inputs, bool tail, const Loc& loc);
    // An empty result means the call has already transferred control.
    std::optional<Value> directCall(const RuntimeNode& node, const Definition& callee, Env& env,
                                    bool terminal = false);
    void loopBack(const RuntimeNode& tail, Env& env);
    bool refinedResult(const Definition& callee);
    bool compatibleTail(const Definition& callee);
    bool forwardTail(const RuntimeNode& node, const Definition& callee, std::vector<V*>& args,
                     V* dest);
    enum class CallSite { Loop, Ordinary, Terminal, Waiting };
    struct PreparedCall {
        std::vector<V*> values;
        V* resultSlot{};
    };
    std::optional<PreparedCall> arguments(const RuntimeNode& node, const Definition& target,
                                          Env& env, CallSite site);
    void reportOperation(const RuntimeNode& node, bool tail);
    const Definition& target(const RuntimeNode& node, bool resumable = false) const;
    void finish(const Value& value, const Loc& loc);

public:
    Emitter(const RuntimeProgram& input, const RuntimeModule& module, llvm::Module& result,
            bool testEntries, bool allowVersioning, LoweringOptions options = {},
            const HostInteger* integerSource = nullptr)
        : program(input), owner(module), output(result), context(result.getContext()), b(context),
          probe(testEntries), versionLoops(allowVersioning), contextual(needsContext(input)),
          processes(needsProcesses(input)), variantLayouts(options.layout),
          normalizeMonads(options.normalize), allowInline(options.allowInline),
          fuseSequences(options.sequenceFusion), host(integerSource), cpuLimit(options.dispatch),
          separateUnits(options.separateUnits), conditionalInputs(options.conditionalInputs) {}
    llvm::json::Object generate(RecordReuseIR* trace = nullptr,
                                const RecordReusePlan* selection = nullptr);
    llvm::json::Object generateWithReuse(const LoweringOptions& options);
};
} // namespace ebi::aot
