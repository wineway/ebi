#pragma once

#include "record_reuse.hpp"

#include <llvm/ADT/ArrayRef.h>

#include <tuple>

namespace llvm {
class BasicBlock;
class CallInst;
class Function;
class Module;
class PHINode;
class StoreInst;
class StructType;
class Value;
} // namespace llvm

namespace ebi::aot {
// Short-lived witnesses from one emission. Nothing in a report, interface
// or previous specialization can create a proof for another LLVM module.
class RecordReuseIR {
    using Site = std::pair<const RuntimeFunction*, const RuntimeExpr*>;
    using Emitted = std::tuple<const RuntimeFunction*, const RuntimeExpr*, const llvm::Function*>;
    using Stores = std::vector<llvm::StoreInst*>;
    const llvm::Module* emission{};
    std::string layout, target;
    bool matchesEmission(const llvm::Module&) const;
    std::set<Site> tuples, statuses;
    std::map<Emitted, llvm::CallInst*> calls;
    std::map<Emitted, llvm::Value*> choices;
    std::map<std::pair<Emitted, unsigned>, Stores> arguments;
    std::map<const llvm::Function*, std::vector<Stores>> commits;
    std::map<const llvm::Function*, std::vector<const RuntimeExpr*>> constructions;
    std::map<const RuntimeFunction*, std::set<const llvm::Function*>> implementations;
    struct Loop {
        const RuntimeExpr* tail{};
        llvm::BasicBlock* latch{};
        std::vector<llvm::PHINode*> inputs;
        bool duplicate{};
    };
    std::map<const RuntimeFunction*, Loop> loops;
    bool counted(const RuntimeFunction&, const llvm::Function&, const RecordCountdown&) const;
    llvm::StructType* loopStorage(const RuntimeFunction&, llvm::Function&, const RecordReusePlan&,
                                  const RecordReuseSite&, bool local) const;
    bool fixedTuple(const RuntimeFunction&, const llvm::Function&) const;
    bool chain(const RuntimeModule&, const llvm::Module&, const RecordReuseSite&, llvm::StructType*,
               bool local) const;

public:
    void bind(const llvm::Module&);
    void recordTuple(const RuntimeFunction&, const RuntimeExpr&);
    void recordStatus(const RuntimeFunction&, const RuntimeExpr&);
    void noteCall(const RuntimeFunction&, const RuntimeExpr&, llvm::CallInst&);
    void noteLoop(const RuntimeFunction&, llvm::ArrayRef<llvm::PHINode*>);
    void noteBackedge(const RuntimeFunction&, const RuntimeExpr&, llvm::BasicBlock&);
    void noteChoice(const RuntimeFunction&, const RuntimeExpr&, llvm::Function&, llvm::Value&);
    void noteCommit(const RuntimeFunction&, llvm::Function&, llvm::ArrayRef<llvm::StoreInst*>,
                    const RuntimeExpr* construction);
    void noteArgument(const RuntimeFunction&, const RuntimeExpr&, unsigned,
                      llvm::ArrayRef<llvm::StoreInst*>);
    SuspensionMap suspension(const RuntimeProgram&, const llvm::Module&) const;
    bool valid(const RuntimeModule&, const llvm::Module&, const RecordReusePlan&, bool local,
               std::set<const RuntimeExpr*>* failed = nullptr) const;
    void planLoopInlining(const RuntimeModule&, llvm::Module&, const RecordReusePlan&) const;
};
} // namespace ebi::aot
