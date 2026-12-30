#pragma once

#include "cpu_dispatch.hpp"
#include "ebi/driver.hpp"

#include <llvm/IR/Module.h>
#include <llvm/Support/JSON.h>

namespace ebi::aot {
// Explicit test ABI status codes. The prototype cannot propagate Erlang exception
// objects. User-defined Result reasons occupy a disjoint range in the ABI report.
enum Status : unsigned {
    Success = 0,
    BadArithmetic = 1,
    BadArgument = 2,
    NoMatch = 3,
    IntegerLimit = 4,
    Length = 5,
    Nonfinite = 6,
    ResourceTrap = 7,
    NotOwner = 8,
    Closed = 9,
    AbiMismatch = 10,
    OutOfMemory = 11,
    SystemLimit = 12,
    Waiting = 13,
    FunctionClause = 14,
    IfClause = 15,
    FirstReason = 16,
    // The two lowest signed codes describe tuple reasons. Literal error
    // atoms count down from -1 and ordinary Result reasons start at 16.
    CaseClause = 0x80000000u,
    TryClause = 0x80000001u
};

std::string symbol(const std::string& module, const Key& key);
Ty scalarDomain(const Ty& source);
bool needsStack(const RuntimeProgram& program);
bool mayParkHere(const RuntimeFunction& function);
bool record(const Ty& type);
bool statusUnion(const Ty& type);
bool needsMailbox(const RuntimeProgram& program);
bool needsProcesses(const RuntimeProgram& program);
bool needsContext(const RuntimeProgram& program);
bool runtimeSymbol(llvm::StringRef name);
struct HostInteger {
    std::string module, name, symbol;
};
HostInteger hostInteger(std::string_view selection);
struct RecordReuseResult;
class ConditionalInputs;
struct LoweringOptions {
    bool layout{true};
    bool normalize{true};
    bool allowInline{true};
    bool sequenceFusion{true};
    std::optional<CpuLimit> dispatch;
    bool separateUnits{};
    RecordReuseResult* recordReuse{};
    ConditionalInputs* conditionalInputs{};
};
bool auditCells(const RuntimeProgram& program, const llvm::Module& ir, bool optimized,
                const LoweringOptions& options = {});
llvm::json::Object translate(const RuntimeProgram& program, const RuntimeModule& owner,
                             llvm::Module& output, bool probe, bool versionLoops,
                             LoweringOptions lowering = {}, const HostInteger* host = nullptr);
} // namespace ebi::aot
