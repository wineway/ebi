#pragma once

#include <llvm/IR/Module.h>
#include <llvm/Support/JSON.h>

namespace ebi::aot {
enum class CpuLimit { Baseline, Avx2, Avx512 };

inline constexpr uint64_t minimumDispatchLength = 64;
std::string cpuSelectorName(llvm::StringRef source);

// Each length is the actual slice argument of a checked fast loop.
llvm::json::Object dispatchReductions(llvm::Module& module, llvm::ArrayRef<llvm::Argument*> lengths,
                                      CpuLimit limit);
} // namespace ebi::aot
