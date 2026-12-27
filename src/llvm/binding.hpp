#pragma once

#include "ebi/runtime_ir.hpp"

#include <llvm/Support/JSON.h>

namespace ebi::aot {
bool requiresUpdateBinding(const RuntimeProgram&);
#ifdef EBI_NATIVE_BINDINGS
void checkRuntimeCode(std::string_view archive, std::string_view image);
void checkRuntimeLoad(std::string_view image, void* handle);
#endif
// Test-only entry. Statically inspect a test image or create one entirely
// from regenerated inputs, without publishing any contract evidence.
void probeRuntimeBinding(const RuntimeProgram&, const fs::path& staging, const fs::path& diagnostic,
                         std::string_view archive, bool staticOnly);
// Keep the verified archive bytes for both emissions. The command line path
// is never used for linking or re-opened during artifact verification.
std::string runtimeArchive(const fs::path& input);
std::string digest(std::string_view bytes);
// Keep identical local function names in different translation units distinct.
std::string unitSection(size_t index);
struct LinkedUnit {
    // All local functions in an unexported dependency may have been inlined.
    std::string section;
    uint64_t runtimeCalls{};
};
std::vector<LinkedUnit> verifyLinkCode(const std::vector<std::string>& objects,
                                       std::string_view image);
void verifyLinkCode(const RuntimeProgram&, const fs::path& dir);
llvm::json::Object linkImage(const RuntimeProgram&, const fs::path& dir, std::string_view archive,
                             unsigned optimization);
// Called on the independently rebuilt bytes after comparing the entire batch.
void verifyImage(const RuntimeProgram&, const fs::path& dir);
} // namespace ebi::aot
