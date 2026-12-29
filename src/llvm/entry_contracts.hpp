#pragma once

#include "lower.hpp"

#include <map>
#include <set>
#include <vector>

namespace llvm::object {
class ObjectFile;
}

namespace ebi::aot {
// This is an ordinary host boundary. It cannot stand in for the separate
// transfer and process-stack audits, which have their own runtime assumptions.
bool fixedEntryProperty(std::string_view property);
const std::string* fixedEntryRequest(const RuntimeFunction& fn);

// The same source export can be a public root in its own object and a
// private helper in another. Keep the allowed symbols separate for each root.
using EntryClosures = std::map<std::pair<std::string, Key>, std::set<std::string>>;
EntryClosures fixedEntryClosures(const RuntimeProgram& program);
void prepareEntryContracts(const RuntimeModule& source, const EntryClosures& closures,
                           llvm::Module& module);
void auditEntryContracts(const RuntimeModule& source, const EntryClosures& closures,
                         const llvm::Module& module);

// Reuse the machine decoder and relocation checks of the stack verifier.
struct EntryBody {
    uint64_t instructions{};
    std::vector<std::string> calls;
    uint64_t iterations{1};
};
using EntryBodies = std::map<std::string, EntryBody>;
using MachineEntries = std::map<std::string, EntryBodies>;
MachineEntries entryMachineBodies(const RuntimeModule& source, const EntryClosures& closures,
                                  const llvm::object::ObjectFile& object);

// An optional call convention needs the same closed machine graph as a fixed
// entry. It has no source claim and permits only the exact measured targets.
std::optional<MachineEntries>
recordMachineBodies(const RuntimeModule& source, const EntryClosures& closures,
                    const llvm::object::ObjectFile& object,
                    const std::map<std::string, uint64_t>& countdowns);
std::optional<llvm::json::Array>
recordReuseBounds(const RuntimeModule& source, const std::set<std::string>& implementations,
                  const std::map<std::string, uint64_t>& countdowns, const llvm::Module& before,
                  const llvm::Module& after, const llvm::object::ObjectFile& object);

llvm::json::Array entryContractReport(const RuntimeModule& source, const EntryClosures& closures,
                                      const llvm::object::ObjectFile& object,
                                      std::optional<uint64_t> budget);
} // namespace ebi::aot
