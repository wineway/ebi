#pragma once

#include <optional>
#include <string>

namespace llvm {
class Module;
namespace json {
class Array;
}
} // namespace llvm

namespace ebi::aot {
struct ProfileInput {
    std::string identity;
    std::optional<std::string> data;
};

// Instrument or annotate a private module before optimization. Collect all
// modules in one array so validation can check the complete profile.
void profileModule(llvm::Module& ir, const std::string& module, const ProfileInput& input,
                   llvm::json::Array& records);
void validateProfile(const ProfileInput& input, const llvm::json::Array& records);
} // namespace ebi::aot
