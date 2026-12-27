#pragma once

#include "ebi/core.hpp"

namespace ebi {
class Verified;
struct RuntimeProgram;

// Portable libraries carry definitions for private linking, specialization
// and proof replay. The summary is an assertion to validate, never authority
// to enter a checked function or manufacture a resource.
struct SourceUnit {
    fs::path path;
    std::optional<std::string> embedded;
    fs::path includedBy;
};
struct ImportedInterface {
    fs::path path;
    std::string entry, summary;
    std::set<std::string> modules;
    bool storage{};
};
// A portable package flattens header names. Loose builds can load different
// headers with the same basename, so keep the resolved edges until publication.
struct InterfaceSources {
    struct Unit {
        std::string bytes;
        std::set<fs::path> libraries;
        std::vector<std::pair<std::string, fs::path>> includes;
    };
    std::map<fs::path, Unit> files;
};
struct InterfaceState {
    bool collect{};
    // A build can share its destination with an older .ebii even when it
    // does not emit one.
    bool publishing{};
    InterfaceSources sources;
    std::map<std::string, fs::path> packaged;
    // Retain the resolved public aliases without resolving them again from
    // a different caller's scope when comparing library contracts.
    std::map<std::pair<std::string, Key>, Ty> publicTypes;
    std::vector<ImportedInterface> imports;
    // Older packages cannot receive partially initialized arguments.
    // Remember this per module when flattening a library into a new one.
    std::set<std::string> legacyBufferInputs;
    // An imported diamond may name a shared definition twice. Only reuse
    // byte-identical definitions, even with identical public signatures.
    std::map<std::string, std::pair<fs::path, std::string>> importedUnits;
};
struct InterfaceFile {
    fs::path filename;
    std::string bytes;
};

void loadInterface(Program& program, const fs::path& path, std::vector<SourceUnit>& queue);
void verifyInterfaces(const Program& program, const std::vector<fs::path>& requirements);
std::string dumpInterfaces(const Program& program);
InterfaceFile emitInterface(const Verified& program);
std::string exportedContracts(const Program& program, const Module& module);
void verifyRetainedInterface(const RuntimeProgram& program, const fs::path& path,
                             const InterfaceSources& sources);
} // namespace ebi
