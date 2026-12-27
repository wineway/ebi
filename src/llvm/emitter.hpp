#pragma once

#include "ebi/stack_plan.hpp"
#include "lower.hpp"

#include <llvm/IR/IRBuilder.h>

namespace ebi::aot {
using V = llvm::Value;
using T = llvm::Type;
using Block = llvm::BasicBlock;
using KeyedFunction = std::pair<std::string, Key>;

struct Value {
    enum Kind {
        Int,
        Float,
        Bool,
        Atom,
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
        StackSlot
    } kind;
    // View has the ordinary (pointer, length) ABI. BufferView is local to
    // this function and keeps the opaque handle, byte offset and length.
    // ByteRoot carries only a process-local root number, including across waits.
    // A result is (status, optional payload). Aggregate fields stay ordered.
    V* data{};
    bool negative{};
    V* length{};
    Ty type;
    std::vector<Value> fields;
    V* offset{};
    static Value bufferView(V* handle, V* start, V* size) {
        return {BufferView, handle, false, size, {}, {}, start};
    }
    static Value ok(V* status, Value payload) {
        return {Result, status, false, nullptr, {}, {std::move(payload)}};
    }
    unsigned width() const { return data->getType()->getIntegerBitWidth(); }
};
using Values = std::vector<Value>;
using Env = std::map<unsigned, Value>;

struct Definition {
    const RuntimeFunction& source;
    llvm::Function* function;
    Ty payload;
    bool tagged;
    bool boundary;
    bool command{};
    const StackPlan* slots{};
    size_t waitGroup{}; // Strongly connected component of the waiting call graph.
    bool callerSlot() const { return slots && slots->callerSlot; }
};

// This list lives in the compiler. A conditional owner reuses the producing
// operation's success bit. Direct ownership transfers need no runtime flag.
struct Owner {
    Value::Kind kind;
    V* identity;
    V* acquired;
    V* slot{};
    bool operator==(const Owner&) const = default;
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
    std::map<Status, const RuntimeClause*> handlers;
    size_t protectedDepth{};
    std::map<std::pair<llvm::Function*, Status>, Block*> catchBlocks;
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
    bool probe, versionLoops, contextual;
    V* runtimeContext{};
    std::vector<Owner> owners;
    std::vector<AfterScope> afterScopes;
    std::map<KeyedFunction, Definition> definitions;
    struct TailEdge {
        llvm::Function* callee;
        Loc loc;
        bool direct;
    };
    std::map<llvm::Function*, std::vector<TailEdge>> stackTails;
    StackPlans stackPlans;
    llvm::json::Array stackSites;
    llvm::json::Array waits;
    llvm::json::Array yields;
    llvm::json::Array invokes;
    std::set<KeyedFunction> waiters;
    std::map<std::string, unsigned> atoms;
    Definition* current{};
    Block* head{};
    Block* failedGuard{};
    std::vector<llvm::PHINode*> loopArgs;
    llvm::json::Array reports;
    llvm::json::Array operations;
    llvm::json::Array ownership;
    llvm::json::Array cells;
    llvm::json::Array versions;
    const Reduction* active{};

    [[noreturn]] static void reject(const Loc& loc, const std::string& reason);
    Block* block(std::string_view name);
    void branch(V* condition, Block* failure);
    void require(V* condition, unsigned status);
    void propagate(V* status, bool tagged);
    void failBlock(Block* failure, V* status);
    void release(const Owner& owner);
    void unwind();
    void stop(V* status);
    void discard(const RuntimeNode& node, const Value& result);
    void acquire(const Value& value, V* acquired, V* slot = nullptr);
    void transfer(const Value& value, const Loc& loc);
    static bool buffer(const Ty& type);
    static bool handle(const Ty& type);
    static bool takes(const Ty& raw);
    V* runtimeCall(llvm::StringRef name, llvm::ArrayRef<V*> args);
    V* processError(V* status);
    V* resourceStatus(V* raw, bool allocation, bool bounds = false, bool regional = false);
    Value memory(const RuntimeNode& node, const Values& args);
    Value cell(const RuntimeNode& node, const Values& args);
    void storeFields(const Value& value, const Ty& type, V* destination, const Loc& loc);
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
    Value atomValue(const std::string& name);

    static bool view(const Ty& type);
    static bool booleanType(const Ty& type);
    static bool record(const Ty& type);
    static bool signedInt(const Ty& type);
    T* storage(const Ty& type, const Loc& loc, bool nativeABI = false);
    Ty resultType(const Ty& type, bool& tagged, const Loc& loc);
    Value unpack(const Ty& type, V* scalar, V* length, const Loc& loc);
    V* pack(const Value& value, const Ty& type, const Loc& loc);
    V* fits(const Value& value, const Ty& type, const Loc& loc);
    V* finite(V* value);
    void validateIndices(const Values& inputs);
    void validateInputs(const Values& inputs);
    void scan(const Value& input);
    void declare(const RuntimeModule& module, const RuntimeFunction& function);
    void define(Definition& definition);
    std::optional<Reduction> reduction();
    void loop(const Reduction* proof);
    llvm::json::Object describe(const Ty& type, const Loc& loc);

    Value constant(const std::string& text, const Loc& loc);
    V* extend(const Value& value, unsigned width);
    Value arithmetic(const std::string& op, const Value& lhs, const Value& rhs, const Loc& loc);
    V* compare(const std::string& op, const Value& lhs, const Value& rhs, const Loc& loc);
    Value operation(const RuntimeNode& node, Env& env);
    Value cast(const RuntimeNode& node, const Value& value);
    Value collection(const RuntimeNode& node, const Values& args);
    Value bufferSlice(const RuntimeNode& node, const Value& data, V* valid, V* index, V* size);

    void pattern(const RuntimeNode& pattern, const Value& value, Env& env, Block* failure);
    void guards(const RuntimeClause& clause, Env& env, Block* failure);
    Env enterClause(const RuntimeClause& clause, const Values& inputs, const Env& outer,
                    Block* failure);
    void clauses(const RuntimeClauses& clauses, const Values& inputs, const Env& outer);
    Value selection(const RuntimeNode& node, Env& env);
    Value blockValue(const RuntimeNodes& body, Env& env);
    void sequence(const RuntimeNodes& body, Env& env);
    void checkTailCycles() const;
    void findWaiters();
    bool mayWait(const RuntimeNode& call) const;
    struct Continuation;
    void invoke(const RuntimeNode& call, const RuntimeNode& pattern, const RuntimeNodes& rest,
                Env& env);
    void receive(const RuntimeNode& node, const Env& env);
    void yield(const RuntimeNode& node, const RuntimeNode& match, const RuntimeNodes& rest,
               const Env& env);
    void protectedSequence(const RuntimeNode& node, Env& env);
    void handleError(AfterScope& scope, V* error);
    void completeScope(const Value* result, V* error, const Loc& loc);
    Value expression(const RuntimeNode& node, Env& env, bool resultUsed = true);
    Value call(const RuntimeNode& node, Env& env);
    std::vector<V*> arguments(const RuntimeNode& node, const Definition& target, Env& env,
                              V** resultSlot = nullptr);
    const Definition& target(const RuntimeNode& node, bool resumable = false) const;
    void finish(const Value& value, const Loc& loc);

public:
    Emitter(const RuntimeProgram& input, const RuntimeModule& module, llvm::Module& result,
            bool testEntries, bool allowVersioning)
        : program(input), owner(module), output(result), context(result.getContext()), b(context),
          probe(testEntries), versionLoops(allowVersioning), contextual(needsContext(input)) {}
    llvm::json::Object generate();
};
} // namespace ebi::aot
