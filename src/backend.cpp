#include "ebi/driver.hpp"
#include "ebi/interface.hpp"
#include "ebi/layout.hpp"
#include "ebi/rocq_memory.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ebi {
namespace {
std::string describe(const TargetSpec& spec) {
    return "llvm/" + spec.name + " (" + spec.abi + ")";
}

struct Artifact {
    fs::path staged, relative;
    bool model = false;
};

// A path reserved as a file cannot also be a parent of another artifact.
bool overlap(const fs::path& a, const fs::path& b) {
    auto [left, right] = std::mismatch(a.begin(), a.end(), b.begin(), b.end());
    return left == a.end() || right == b.end();
}

fs::path publicationPath(const fs::path& path) {
    auto out = fs::absolute(path).lexically_normal();
    return out.has_filename() ? out : out.parent_path();
}

bool isBatchDirectory(const fs::path& requested, const fs::path& out) {
    std::error_code ec;
    return fs::canonical(requested, ec) == out && !ec && fs::is_directory(fs::symlink_status(out));
}

bool profiled(const Options& options) {
    return options.nativeOptions.contains("--profile-generate") ||
           options.nativeOptions.contains("--profile-use");
}

bool linkedInputs(const Options& options) {
    return options.nativeOptions.contains("--link-runtime") ||
           options.nativeOptions.contains("--lto") || profiled(options);
}

void validateReplayMode(const Options& options) {
    if (options.verifyOnly && (options.action != "build" || !linkedInputs(options)))
        throw Error("--verify-only requires build with --link-runtime, --lto, "
                    "--profile-generate or --profile-use");
}

// Serialize publishers without leaving a lock file in the user's output.
// Readers pin the batch under the same lock, including for nested models.
class DirectoryLock {
    int fd, batch = -1;

public:
    explicit DirectoryLock(const fs::path& out, bool readOnly) {
        const auto parent = out.parent_path();
        fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | (readOnly ? O_NOFOLLOW : 0));
        if (fd == -1)
            throw Error("cannot open publication directory " + parent.string() + ": " +
                        strerror(errno));
        while (flock(fd, readOnly ? LOCK_SH : LOCK_EX) != 0) {
            if (errno == EINTR)
                continue;
            auto reason = std::string(strerror(errno));
            close(fd);
            throw Error("cannot lock publication directory " + parent.string() + ": " + reason);
        }
        if (readOnly) {
            batch =
                openat(fd, out.filename().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (batch < 0) {
                close(fd);
                throw Error("E_LINK_ARTIFACT: cannot open existing batch " + out.string());
            }
        }
    }
    DirectoryLock(const DirectoryLock&) = delete;
    DirectoryLock& operator=(const DirectoryLock&) = delete;
    ~DirectoryLock() {
        if (batch >= 0)
            close(batch);
        close(fd);
    }
    bool matches(const fs::path& relative, std::string_view bytes, bool executable) const;
    bool current(const fs::path& path) const {
        struct stat pinned{}, now{};
        return fstat(batch, &pinned) == 0 && lstat(path.c_str(), &now) == 0 &&
               pinned.st_dev == now.st_dev && pinned.st_ino == now.st_ino;
    }
};

void checkDestination(const fs::path& path) {
    auto status = fs::symlink_status(path);
    if (fs::exists(status) && !fs::is_regular_file(status))
        throw Error("refusing to replace a non-regular artifact: " + path.string());
}

bool targetFile(const fs::path& relative) {
    auto name = relative.filename().string();
    for (auto suffix : {".o", ".ll", ".s", ".abi.json", ".allocation.json", ".layout.json",
                        ".opt.json", ".so", ".run", ".link.json", ".lto.bc", ".lto.obj"})
        if (name.ends_with(suffix))
            return true;
    return false;
}

// Only regular files reached without traversing symlinks are members of the
// published batch. Compare against private output, never pass caller-supplied
// bytes to an object reader, a linker or the dynamic loader.
bool DirectoryLock::matches(const fs::path& relative, std::string_view bytes, bool executable) const {
    int file = batch;
    for (auto it = relative.begin(); it != relative.end(); ++it) {
        int flags = std::next(it) == relative.end() ? O_NONBLOCK : O_DIRECTORY;
        int next = openat(file, it->c_str(), O_RDONLY | flags | O_CLOEXEC | O_NOFOLLOW);
        if (file != batch)
            close(file);
        if (next < 0)
            return false;
        file = next;
    }
    if (file == batch)
        return false;
    struct stat info{};
    bool same =
        fstat(file, &info) == 0 && S_ISREG(info.st_mode) && uintmax_t(info.st_size) == bytes.size();
    if (same && executable)
        same = (info.st_mode & 07777) == 0755;
    while (same) {
        char buffer[16384];
        auto n = read(file, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            same = n == 0 && bytes.empty();
            break;
        }
        same = bytes.starts_with(std::string_view(buffer, n));
        if (same)
            bytes.remove_prefix(n);
    }
    close(file);
    return same;
}

void finishBatch(const RuntimeProgram& program, const Options& options, const TargetPlan* plan,
                 const fs::path& nativeDir, const std::vector<Artifact>& artifacts,
                 const InterfaceSources& sources) {
    auto out = publicationPath(options.output);
    auto parent = out.parent_path();
    if (!options.verifyOnly)
        fs::create_directories(parent);
    DirectoryLock lock(out, options.verifyOnly);
    const auto previous = fs::symlink_status(out);
    if (fs::exists(previous) && !fs::is_directory(previous))
        throw Error("output path must be a directory: " + out.string());

    // Recheck after taking the publisher lock. Both paths below would otherwise
    // retain a package that still describes an earlier version of a module.
    std::set<fs::path> replacing;
    for (const auto& artifact : artifacts) {
        // A diagnostic filename must not remove a retained interface from the
        // dependency check below, even if this build never imported it.
        if (artifact.model && artifact.relative.extension() == ".ebii" &&
            fs::exists(out / artifact.relative))
            throw Error("E_OUTPUT_COLLISION: model would replace retained interface " +
                        (out / artifact.relative).string());
        if (artifact.model && targetFile(artifact.relative) &&
            fs::exists(fs::symlink_status(out / artifact.relative)))
            throw Error("E_OUTPUT_COLLISION: model would replace retained target " +
                        (out / artifact.relative).string());
        replacing.insert(artifact.relative);
        const bool executable = !artifact.model && artifact.relative.extension() == ".run";
        if (options.verifyOnly &&
            !lock.matches(artifact.relative, readFile(artifact.staged), executable))
            throw Error("E_LINK_ARTIFACT: missing or inconsistent published artifact " +
                        (out / artifact.relative).string());
    }
    if (fs::exists(previous)) {
        if (plan) {
            for (auto& file : options.target->backend->superseded(program, *plan, out)) {
                if (options.verifyOnly)
                    throw Error("E_LINK_ARTIFACT: unexpected published artifact " + file.string());
                if (file.has_parent_path() || !targetFile(file) ||
                    !fs::is_regular_file(fs::symlink_status(out / file)) ||
                    !replacing.insert(file).second)
                    throw Error("E_OUTPUT_COLLISION: invalid superseded target " + file.string());
            }
        } else {
            // An interface-only check cannot refresh an already built module.
            // Keep the object and its checked library in the same generation.
            for (const auto& module : program.modules)
                for (auto suffix :
                     {".o", ".abi.json", ".so", ".run", ".link.json", ".lto.bc", ".lto.obj"})
                    if (fs::exists(fs::symlink_status(out / (module.name + suffix))))
                        throw Error("E_OUTPUT_COLLISION: use build --emit-interface to update " +
                                    module.name + " alongside native artifacts");
        }
        for (const auto& entry : fs::directory_iterator(out)) {
            const auto& path = entry.path();
            std::error_code statusError;
            if (path.extension() != ".ebii")
                continue;
            if (options.verifyOnly && !fs::is_regular_file(entry.symlink_status()))
                throw Error("E_LINK_ARTIFACT: invalid retained interface " + path.string());
            if (entry.is_regular_file(statusError))
                verifyRetainedInterface(program, path, sources, replacing.contains(path.filename()));
        }
    }

    for (const auto* flag : {"--link-runtime", "--profile-use"}) {
        auto request = options.nativeOptions.find(flag);
        if (request == options.nativeOptions.end())
            continue;
        const auto input = fs::weakly_canonical(fs::absolute(request->second));
        for (const auto& file : replacing) {
            std::error_code ec;
            if (fs::equivalent(out / file, input, ec) || fs::weakly_canonical(out / file) == input)
                throw Error("E_OUTPUT_COLLISION: target would replace " + std::string(flag) +
                            " input " + request->second);
        }
    }

    if (options.verifyOnly) {
        if (!lock.current(out) || !isBatchDirectory(options.output, out))
            throw Error("E_LINK_ARTIFACT: published batch changed during verification");
        // The target re-emits and verifies the full batch. Only runtime
        // images need a load check, using the private reconstruction.
        options.target->backend->verifyArtifact(program, *plan, nativeDir, ArtifactStage::Submitted);
        return;
    }

    // A single file in an existing directory needs only an atomic rename.
    // This also keeps '-o .' working without replacing the working directory.
    if (fs::exists(previous) && replacing.size() == 1 && artifacts.size() == 1 &&
        !artifacts[0].relative.has_parent_path()) {
        auto path = out / artifacts[0].relative;
        checkDestination(path);
        TempDir staging(out);
        auto copy = staging.path() / "artifact";
        fs::copy_file(artifacts[0].staged, copy);
        fs::rename(copy, path);
        return;
    }

    // Stage a complete directory on the destination filesystem. Existing
    // unrelated files are hard linked into the new tree and never overwritten.
    TempDir staging(parent);
    auto next = staging.path() / "next";
    fs::create_directory(next);
    for (const auto& artifact : artifacts) {
        auto file = next / artifact.relative;
        fs::create_directories(file.parent_path());
        fs::copy_file(artifact.staged, file);
        if (!artifact.model && artifact.relative.extension() == ".run")
            fs::permissions(file, fs::perms::owner_all | fs::perms::group_read |
                                      fs::perms::group_exec | fs::perms::others_read |
                                      fs::perms::others_exec);
    }
    if (!fs::exists(previous)) {
        fs::rename(next, out);
        return;
    }
    auto contains = [&](const fs::path& child) {
        auto relative = fs::canonical(child).lexically_relative(fs::canonical(out));
        return !relative.empty() && *relative.begin() != "..";
    };
    if (contains(fs::current_path()) || contains(artifacts.front().staged))
        throw Error("a batch requires a dedicated output directory: " + out.string());

    std::vector<std::pair<fs::path, fs::perms>> permissions;
    for (const auto& entry : fs::recursive_directory_iterator(out)) {
        auto relative = entry.path().lexically_relative(out);
        auto path = next / relative;
        if (replacing.contains(relative)) {
            checkDestination(entry.path());
            continue;
        }
        auto status = entry.symlink_status();
        if (fs::is_directory(status)) {
            fs::create_directory(path);
            permissions.emplace_back(path, status.permissions());
        } else if (fs::is_regular_file(status))
            fs::create_hard_link(entry.path(), path);
        else if (fs::is_symlink(status))
            fs::copy_symlink(entry.path(), path);
        else
            throw Error("cannot preserve special file in output: " + entry.path().string());
    }
    // Preserve private subdirectories even when the caller's umask changed.
    // Apply permissions after cloning so restrictive parents do not block us.
    for (auto it = permissions.rbegin(); it != permissions.rend(); ++it)
        fs::permissions(it->first, it->second);
    fs::permissions(next, previous.permissions());
#if defined(__linux__)
    if (renameat2(AT_FDCWD, next.c_str(), AT_FDCWD, out.c_str(), RENAME_EXCHANGE) != 0)
        throw Error("atomic publication failed for " + out.string() + ": " + strerror(errno));
#else
    throw Error("atomic directory exchange unavailable for " + out.string());
#endif
    // After the exchange, the old directory belongs to staging. Its cleanup
    // cannot cause a failed build after a successful commit.
}
} // namespace

std::string Verified::linkInputs(const Options& options) const {
    if (!linkedInputs(options))
        return {};

    // Frame every item, including arbitrary source bytes. Use only the files
    // parsed in this check. Include edges name their resolved units by index
    // so that homonymous headers cannot be swapped or flattened by basename.
    std::string bytes = "ebi-link-inputs-v1\n";
    auto field = [&](std::string_view value) {
        bytes += std::to_string(value.size()) + ":";
        bytes.append(value);
    };
    field(program->entry);
    field(options.llvmTarget);
    field(options.partialSpecialization ? "partial" : "generic");
    field(options.emitInterface ? "interface" : "");
    field(options.stagedModel.empty() ? "" : "model");
    // Preserve the original framing for zero or one request. A batch
    // commits to the full ordered declaration list and one common model.
    if (evidence.memory.empty())
        field("");
    else if (evidence.memory.size() > 1) {
        field("memory-batch-v1");
        field(std::to_string(evidence.memory.size()));
    }
    for (size_t i = 0; i < evidence.memory.size(); ++i) {
        const auto& memory = evidence.memory[i];
        field(memory->name());
        field(memory->function->name());
        field(std::to_string(memory->valueId));
        field(rocq::memoryDeclaration(evidence.memory, i));
        field(rocq::memoryStatement(*memory));
    }
    if (!evidence.memory.empty()) {
        if (!evidence.rocq || !evidence.rocq->checkedMemorySource)
            throw Error("E_PROOF_EVIDENCE: missing linked memory model");
        field(*evidence.rocq->checkedMemorySource);
    }
    auto flags = options.nativeOptions;
    flags.erase("--link-runtime"); // The archive itself is independently pinned.
    if (profiled(options)) {
        // Training and use need the same program identity. Reports and paths
        // cannot affect it. Keep every option that changes code generation.
        field("ebi-profile-v1");
        for (auto* flag : {"--profile-generate", "--profile-use", "--emit-llvm", "--emit-asm",
                           "--layout-report", "--allocation-report", "--opt-report"})
            flags.erase(flag);
    }
    if (!std::ranges::any_of(flags, [](const auto& item) { return item.first.starts_with("-O"); }))
        flags.emplace("-O2", "");
    field(std::to_string(flags.size()));
    for (auto& [name, value] : flags) {
        field(name);
        field(value);
    }

    const auto& files = program->packages->sources.files;
    using Unit = decltype(files.begin());
    std::map<fs::path, size_t> indices;
    std::vector<Unit> units;
    auto index = [&](Unit it) {
        if (it == files.end())
            throw Error("E_LINK_INPUTS: missing included source");
        auto [id, inserted] = indices.emplace(it->first, units.size());
        if (inserted)
            units.push_back(it);
        return id->second;
    };
    auto append = [&](Unit root) {
        auto cursor = units.size();
        index(root);
        while (cursor < units.size()) {
            auto& [name, unit] = *units[cursor++];
            field(name.filename().string());
            field(unit.bytes);
            field(std::to_string(unit.includes.size()));
            for (auto& [header, identity] : unit.includes) {
                field(header);
                field(std::to_string(index(files.find(identity))));
            }
        }
    };
    for (auto it = files.begin(); it != files.end(); ++it)
        if (!it->first.is_absolute() && it->first.extension() == ".ebi")
            append(it);
    // Explicit standalone headers can be absent from all include closures.
    std::vector<Unit> extras;
    for (auto it = files.begin(); it != files.end(); ++it)
        if (!indices.contains(it->first))
            extras.push_back(it);
    std::ranges::sort(extras, [](Unit a, Unit b) {
        auto order = a->first.filename().compare(b->first.filename());
        return order ? order < 0 : a->second.bytes < b->second.bytes;
    });
    for (auto it : extras)
        append(it);
    return bytes;
}

void validateTarget(const SelectedBackend& selection) {
    const auto& [backend, spec] = selection;
    if (!backend)
        throw Error("invalid backend selection for " + describe(spec));
    if (spec != backend->capabilities(spec.name))
        throw Error("E_TARGET_ABI: target descriptor does not match the registered ABI for " +
                    describe(spec));
    if (!spec.logicalWordBits)
        throw Error("E_TARGET_WORD: missing logical word size for " + describe(spec));
    if (spec.numberFormat.empty())
        throw Error("E_TARGET_FORMAT: missing numeric format for " + describe(spec));
}

void validateModelInputs(const Options& options, const std::set<fs::path>& loaded) {
    // Check requested names even when the prover writes to a temporary file.
    // Implicit imports are only known after Program::load.
    const auto& file = options.rocqFile;
    const auto& relative = options.stagedModel;
    const std::string flag = "--emit-rocq";
    if (file.empty())
        return;
    auto path =
        relative.empty() ? file : fs::absolute(options.output).lexically_normal() / relative;
    if (!relative.empty() && targetFile(relative) && fs::exists(fs::symlink_status(path)))
        throw Error("E_OUTPUT_COLLISION: " + flag + " would replace retained target " +
                    path.string());
    if (fs::is_regular_file(path.parent_path()))
        throw Error("E_OUTPUT_COLLISION: " + flag + " conflicts with " +
                    path.parent_path().string());
    const auto target = fs::weakly_canonical(fs::absolute(path));
    auto check = [&](const fs::path& input) {
        std::error_code ec;
        if (fs::equivalent(input, path, ec) || fs::weakly_canonical(fs::absolute(input)) == target)
            throw Error("E_OUTPUT_COLLISION: " + flag + " would replace input " + input.string());
    };
    for (const auto& input : options.sources)
        check(input);
    for (const auto& input : options.requiredInterfaces)
        check(input);
    for (const auto& input : loaded)
        check(input);
    for (const auto& manifest : options.memoryFiles)
        check(manifest);
    for (const auto* option : {"--link-runtime", "--profile-use"}) {
        auto input = options.nativeOptions.find(option);
        if (input != options.nativeOptions.end() && !input->second.empty())
            check(input->second);
    }
    const auto status = fs::symlink_status(path);
    if (fs::exists(status) && (!fs::is_regular_file(status) || fs::hard_link_count(path) > 1))
        throw Error("E_OUTPUT_COLLISION: " + flag +
                    " requires an unaliased regular file: " + path.string());
}

void validateOptions(Options& opts) {
    validateReplayMode(opts);
    if (opts.emitInterface && opts.action != "build" && opts.action != "check")
        throw Error("--emit-interface requires check or build");
    validateModelInputs(opts, {});
    if (!opts.rocqFile.empty() && opts.rocqFile.extension() != ".v")
        throw Error("--emit-rocq requires a .v file");
    if (opts.model && opts.action != "verify")
        throw Error("--model requires verify");
    if (opts.action != "build" && !opts.nativeOptions.empty())
        throw Error(opts.nativeOptions.begin()->first + " requires build");
    if (opts.verifyOnly) {
        auto out = publicationPath(opts.output);
        if (!isBatchDirectory(opts.output, out))
            throw Error("E_LINK_ARTIFACT: expected a regular batch directory: " + out.string());
        auto temp = fs::canonical(fs::temp_directory_path()).lexically_relative(out);
        if (!temp.empty() && *temp.begin() != "..")
            throw Error("E_LINK_ARTIFACT: temporary directory must be outside the batch");
    }
    if (linkedInputs(opts)) {
        // The reports include source locations. Resolve only directories so
        // local includes beside a symlinked input retain their lookup rules.
        // Never collapse ".." across a symlink or a missing component.
        auto directory = [](const fs::path& path) {
            std::error_code ec;
            auto resolved = fs::canonical(path, ec);
            return ec ? path : resolved;
        };
        for (auto& source : opts.sources) {
            const auto path = fs::absolute(source);
            source = directory(path.parent_path()) / path.filename();
        }
        for (auto& search : opts.include)
            search = directory(fs::absolute(search));
    }
    const auto& backend = llvmBackend();
    opts.target = SelectedBackend{&backend, backend.capabilities(opts.llvmTarget)};
    validateTarget(*opts.target);
}

int build(const RuntimeProgram& program, const Options& options, const InterfaceFile* library,
          const InterfaceSources* sources) {
    validateReplayMode(options);
    if (options.emitInterface != bool(library))
        throw Error("missing or unexpected library interface");
    if (!options.target)
        throw Error("no LLVM target selected");
    validateTarget(*options.target);
    const auto& [backend, spec] = *options.target;
    if (spec.logicalWordBits != program.wordBits)
        throw Error("E_TARGET_WORD: incompatible logical word size for " + describe(spec));
    validateTargetLayouts(program, spec);
    TempDir staging;
    const auto dir = staging.path() / "native";
    std::vector<Artifact> artifacts;
    std::unique_ptr<const TargetPlan> plan;
    if (options.action == "check") {
        if (!library)
            throw Error("interface publication requires --emit-interface");
    } else {
        plan = backend->validate(program, spec, options);
        if (!plan || plan->target != spec || plan->artifacts.empty())
            throw Error("invalid target plan for " + describe(spec));
        std::set<fs::path> names;
        for (const auto& path : plan->artifacts) {
            if (path.empty() || path.is_absolute() || !path.has_filename() ||
                std::ranges::any_of(path, [](auto& part) { return part == "." || part == ".."; }) ||
                !names.insert(path).second)
                throw Error("invalid artifact path for " + describe(spec) + ": " + path.string());
        }
        fs::create_directory(dir);
        backend->emit(program, *plan, dir);
        if (!options.verifyOnly)
            backend->verifyArtifact(program, *plan, dir, ArtifactStage::Compile);
        for (const auto& path : plan->artifacts) {
            if (!fs::is_regular_file(fs::symlink_status(dir / path)))
                throw Error("missing artifact for " + describe(spec) + ": " + path.string());
            artifacts.push_back({dir / path, path});
        }
    }
    if (library) {
        auto file = staging.path() / "interface";
        writeFile(file, library->bytes);
        if (readFile(file) != library->bytes)
            throw Error("E_INTERFACE: failed to stage " + library->filename.string());
        artifacts.push_back({file, library->filename});
    }
    if (!options.stagedModel.empty()) {
        const auto& relative = options.stagedModel;
        const auto& file = options.rocqFile;
        const std::string flag = "--emit-rocq";
        if (relative.is_absolute() || !relative.has_filename() ||
            std::ranges::any_of(relative, [](auto& part) { return part == "." || part == ".."; }))
            throw Error("invalid " + flag + " artifact path: " + relative.string());
        for (const auto& other : artifacts)
            if (overlap(other.relative, relative))
                throw Error("E_OUTPUT_COLLISION: " + flag + " conflicts with " +
                            other.relative.string());
        if (!fs::is_regular_file(fs::symlink_status(file)))
            throw Error("missing " + flag + " artifact: " + relative.string());
        artifacts.push_back({file, relative, true});
    }
    const InterfaceSources empty;
    finishBatch(program, options, plan.get(), dir, artifacts, sources ? *sources : empty);
    return 0;
}
} // namespace ebi
