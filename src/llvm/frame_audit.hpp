#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace llvm {
class Function;
class Module;
namespace object {
class ObjectFile;
}
} // namespace llvm

namespace ebi::aot {
// IR operations allowed in a closed stack path. Machine helpers still have
// to be verified against the generated object.
bool inlineStackOperation(const llvm::Function& function);

using FrameSizes = std::map<std::string, uint64_t>;

// Entries describe fixed frames in the emitted x86-64 ELF with no unknown
// external helpers. An absent key carries no evidence. A measured leaf can
// legitimately have a zero frame.
FrameSizes machineFrameSizes(const llvm::object::ObjectFile& object);

struct FrameBound {
    std::optional<uint64_t> bytes;
    std::string reason;
};

// Query one entry after optimization. The runtime must also retain its own
// reserve for the audited ABI helpers and asynchronous OS signal handling.
FrameBound nativeFrameBound(const llvm::Module& module, const FrameSizes& sizes,
                            std::string_view root);
} // namespace ebi::aot
