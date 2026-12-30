#pragma once

#include <map>
#include <string>

namespace llvm {
class Module;
}

namespace ebi::aot {
class ConditionalInputs;
// Run the pre-link pipeline on a private copy of the batch member.
std::string ltoBitcode(llvm::Module& module, bool thin, unsigned level,
                       ConditionalInputs& inputs);

// Module names identify both the independent bitcode inputs and the
// corresponding ThinLTO outputs. Full LTO has a single object at entry.
std::map<std::string, std::string> runLto(const std::map<std::string, std::string>& inputs,
                                          const std::string& entry, bool thin, unsigned level);
} // namespace ebi::aot
