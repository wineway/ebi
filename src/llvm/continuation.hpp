#pragma once

#include "ebi/flow.hpp"
#include "emitter.hpp"

#include <functional>

namespace ebi::aot {
// One layout spans the entry and every continuation of an activation.
// Slot discovery follows checked liveness. Fix up the activation size only
// after all branches have contributed their slots.
struct Emitter::Resident {
    // A read of an owned image defines its bytes once. An array field
    // names a fixed subrange that can be addressed from any segment.
    struct Image {
        llvm::AllocaInst* storage;
        unsigned source;
        uint64_t bytes, offset{};
    };
    struct Projection {
        size_t image;
        uint64_t offset;
        Ty type;
        V* length;
    };
    Emitter& emitter;
    llvm::Instruction* entry{};
    size_t receipts, yields, invokes;
    uint64_t extent{};
    std::map<V*, uint64_t> offsets;
    std::vector<Image> images;
    std::map<V*, Projection> projections;
    std::vector<std::pair<llvm::CallInst*, unsigned>> registrations;
    std::vector<llvm::Instruction*> exits;

    explicit Resident(Emitter& outer);
    V* base(llvm::Function* segment) const;
    void reserve(V* value);
    V* reload(llvm::IRBuilder<>& builder, V* frame, V* value);
    void snapshot(llvm::AllocaInst* storage, unsigned source, const Value& result, const Loc& loc);
    const Projection* projection(const Value& value) const;
    void reserveImage(size_t index);
    V* project(llvm::IRBuilder<>& builder, V* frame, const Projection& view);
    void finish(const Values& inputs);

private:
    uint64_t slot(uint64_t size, llvm::Align align);
    void placeImages();
    void push(const Values& inputs);
    void pop(llvm::Instruction* before);
};

// A single segment of Ebi execution. Preserve each distinct SSA value
// once, including the identity shared by an acquisition and its cleanup.
// Only process slots survive by address. The final destination belongs
// to the caller and is supplied anew to each callback.
struct Emitter::Continuation {
    Emitter& emitter;
    const Loc& loc;
    Env bindings;
    std::vector<AfterScope> scopes;
    llvm::json::Array kept;
    std::vector<V*> values;
    std::map<V*, unsigned> index;
    std::map<size_t, std::set<uint64_t>> imageViews;
    V* forwarded{};
    V* state{};

    Continuation(Emitter& outer, const RuntimeNode& node, const Env& env);
    void add(V* value);
    V* get(V* value) const;
    size_t afterDepth() const;
    V* schedule(llvm::StringRef name, llvm::ArrayRef<V*> inputs, llvm::ArrayRef<V*> callbacks);
    llvm::json::Object report(llvm::json::Object info);
    llvm::Function* callback(const RuntimeNode& node, llvm::StringRef suffix,
                             llvm::ArrayRef<T*> inputs) const;
    void start(llvm::Function* fn, llvm::Function* callee, const std::vector<V*>& args) const;
    void resume(llvm::Function* fn, const std::function<void(Env&)>& emit);
};
} // namespace ebi::aot
