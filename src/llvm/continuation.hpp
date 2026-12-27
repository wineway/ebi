#pragma once

#include "ebi/flow.hpp"
#include "emitter.hpp"

#include <functional>

namespace ebi::aot {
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
    std::vector<T*> types;
    std::map<V*, unsigned> index;
    V* forwarded{};
    llvm::StructType* frame{};
    uint64_t bytes{};
    V* state{};

    Continuation(Emitter& outer, const RuntimeNode& node, const Env& env);
    void add(V* value);
    V* get(V* value) const;
    void pack();
    llvm::json::Object report(llvm::json::Object info);
    llvm::Function* callback(const RuntimeNode& node, llvm::StringRef suffix,
                             llvm::ArrayRef<T*> inputs) const;
    void start(llvm::Function* fn, llvm::Function* callee, const std::vector<V*>& args) const;
    void resume(llvm::Function* fn, const std::function<void(Env&)>& emit);
};
} // namespace ebi::aot
