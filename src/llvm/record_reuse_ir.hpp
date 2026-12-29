#pragma once

#include "record_reuse.hpp"

#include <llvm/ADT/ArrayRef.h>

namespace llvm {
class CallInst;
class Function;
class Module;
class StoreInst;
} // namespace llvm

namespace ebi::aot {
// Short-lived witnesses from one emission. Nothing in a report, interface
// or previous specialization can create a proof for another LLVM module.
class RecordReuseIR {
    using Site = std::pair<const RuntimeFunction*, const RuntimeExpr*>;
    using Stores = std::vector<llvm::StoreInst*>;
    const llvm::Module* emission{};
    std::string layout, target;
    bool matchesEmission(const llvm::Module&) const;
    std::set<Site> tuples, statuses;
    std::map<Site, llvm::CallInst*> calls;
    std::map<std::pair<Site, unsigned>, Stores> arguments;
    std::map<const llvm::Function*, std::vector<Stores>> commits;

public:
    void bind(const llvm::Module&);
    void recordTuple(const RuntimeFunction&, const RuntimeExpr&);
    void recordStatus(const RuntimeFunction&, const RuntimeExpr&);
    void noteCall(const RuntimeFunction&, const RuntimeExpr&, llvm::CallInst&);
    void noteCommit(const RuntimeFunction&, llvm::Function&, llvm::ArrayRef<llvm::StoreInst*>);
    void noteArgument(const RuntimeFunction&, const RuntimeExpr&, unsigned,
                      llvm::ArrayRef<llvm::StoreInst*>);
    SuspensionMap suspension(const RuntimeProgram&, const llvm::Module&) const;
    bool valid(const RuntimeModule&, const llvm::Module&, const RecordReusePlan&, bool local,
               std::set<const RuntimeExpr*>* failed = nullptr) const;
};
} // namespace ebi::aot
