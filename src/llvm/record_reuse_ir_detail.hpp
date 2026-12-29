#pragma once

#include "record_reuse.hpp"

#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/IR/Instructions.h>

namespace ebi::aot::record_ir {
using IR = llvm::Function;
using Value = llvm::Value;
using Call = llvm::CallInst;
using Store = llvm::StoreInst;
using Struct = llvm::StructType;
using Groups = std::vector<std::vector<Store*>>;

std::optional<unsigned> field(const Value*, const Value*, const Struct*);
bool matches(const llvm::AllocaInst&, Struct*, const Ty&);
const llvm::BranchInst* guard(const Call&);
bool writes(const Store&, const Value&, Struct*, unsigned);
using Accept = llvm::function_ref<bool(const llvm::Instruction*, const Value*)>;
bool directAccess(const Value&, const Value*, const llvm::User*, Struct*, Accept);
bool accesses(const Value&, Struct*, Accept);
bool reader(const Call&, const Value*, Struct*);
bool received(const Call&, Struct*);

// Every store must be a verified scratch argument or part of one immediate
// successful return. A forwarded call must return its own status unchanged.
struct CommitPaths {
    std::set<const llvm::BasicBlock*> written;
    std::set<const Store*> permitted;
    bool add(llvm::ArrayRef<Store*>);
    bool complete(const IR&, const Call* forward = nullptr) const;
};

bool definition(const IR&, Struct*, const Groups&, const RecordReuseSite* update = nullptr,
                bool local = false, llvm::ArrayRef<const Store*> scratch = {});
} // namespace ebi::aot::record_ir
