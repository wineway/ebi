#include "ebi/interface.hpp"
#include "ebi/heap.hpp"

#include "ebi/callbacks.hpp"
#include "ebi/config.hpp"
#include "ebi/contracts.hpp"
#include "ebi/driver.hpp"
#include "ebi/effects.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/rocq_memory.hpp"
#include "ebi/specialize.hpp"
#include "contract_types.hpp"

#include <algorithm>
#include <charconv>
#include <iomanip>
#include <sstream>

namespace ebi {
namespace {
const std::string magic = "EBI-INTERFACE " + std::to_string(FunctionContract::version) + "\n";
// The v3 envelope adds per-module resource extensions to base v2 contracts.
constexpr std::string_view storageMagic = "EBI-INTERFACE 3\n";
constexpr std::string_view memoryMagic = "EBI-INTERFACE 4\n";
constexpr std::string_view batchMagic = "EBI-INTERFACE 5\n";
constexpr std::string_view replayHeader = "PROOF-SEMANTICS 1\nMEMORY-CONTRACT 1\n";
constexpr std::string_view definitions = "DEFINITIONS\n";
constexpr std::string_view contractEncoding = "type-origin-format 1\n";
enum class SummaryFormat { Unversioned, Current };

[[noreturn]] void invalid(const fs::path& file, const std::string& reason) {
    fail({file.string()}, "E_INTERFACE: " + reason);
}

// Length-prefixed bytes, including the summary, make newlines and embedded
// delimiter text in source harmless. Bound every length by the unread input.
struct Reader {
    fs::path path;
    std::string_view bytes;

    void expect(std::string_view head) {
        if (!bytes.starts_with(head)) invalid(path, "unsupported version or malformed section");
        bytes.remove_prefix(head.size());
    }
    std::string_view view() {
        auto end = bytes.find('\n');
        if (end == std::string_view::npos || end == 0) invalid(path, "missing field size");
        size_t length{};
        auto [last, error] = std::from_chars(bytes.data(), bytes.data() + end, length);
        if (error != std::errc{} || last != bytes.data() + end) invalid(path, "invalid field size");
        bytes.remove_prefix(end + 1);
        if (length >= bytes.size() || bytes[length] != '\n') invalid(path, "truncated field");
        auto value = bytes.substr(0, length);
        bytes.remove_prefix(length + 1);
        return value;
    }
    std::string field() { return std::string(view()); }
};
void field(std::ostringstream& out, const std::string& text) {
    out << text.size() << '\n' << text << '\n';
}
bool safe(const std::string& name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find('/') == std::string::npos && name.find('\0') == std::string::npos;
}

struct Library {
    ImportedInterface metadata;
    std::map<std::string, std::string> sources;
};

std::string_view replayFormat(std::string_view input) {
    if (input.starts_with(batchMagic))
        return batchMagic;
    return input.starts_with(memoryMagic) ? memoryMagic : std::string_view{};
}

size_t memoryCount(Reader& reader) {
    auto field = reader.view();
    size_t count{};
    const auto* end = field.data() + field.size();
    const auto [last, error] = std::from_chars(field.data(), end, count);
    // Even an empty framed pair takes six bytes. Never allocate based
    // solely on a length or count from an imported package.
    if (field.empty() || error != std::errc{} || last != end || count < 2 || field.front() == '0' ||
        count > reader.bytes.size() / 6)
        invalid(reader.path, "invalid memory request count");
    return count;
}

ImportedInterface contents(Reader& reader, bool storage, std::string_view replay,
                           const auto& acceptSource) {
    ImportedInterface info;
    info.path = reader.path;
    info.entry = reader.field();
    info.summary = reader.field();
    info.storage = storage;
    if (!replay.empty()) {
        reader.expect(replayHeader);
        auto base = reader.view();
        if (base != "2" && base != "3")
            invalid(reader.path, "unsupported base contract version");
        info.storage = base == "3";
        const auto count = replay == batchMagic ? memoryCount(reader) : 1;
        for (size_t i = 0; i < count; ++i) {
            MemoryRequest request{reader.field(), reader.field()};
            if (i && request.selection <= info.memory.back().selection)
                invalid(reader.path, "memory requests must be strictly ordered");
            info.memory.push_back(std::move(request));
        }
    }
    reader.expect(definitions);
    while (!reader.bytes.empty()) {
        auto unit = reader.field();
        auto ext = fs::path(unit).extension();
        if (!safe(unit) || (ext != ".ebi" && ext != ".hrl"))
            invalid(reader.path, "invalid embedded source name");
        acceptSource(unit, reader.view());
        if (ext == ".ebi") info.modules.insert(fs::path(unit).stem().string());
    }
    if (!safe(info.entry) || !info.modules.contains(info.entry))
        invalid(reader.path, "library lacks its declared entry module");
    return info;
}

Library decode(const fs::path& file, const std::string& input) {
    Reader reader{file, input};
    if (reader.bytes.starts_with("EBI-INTERFACE 1\n"))
        invalid(file, "v1 lacks inferred effects, rebuild the producer and all dependents from source");
    bool storage = reader.bytes.starts_with(storageMagic);
    auto replay = replayFormat(reader.bytes);
    reader.expect(!replay.empty() ? replay : storage ? storageMagic : std::string_view(magic));
    Library library;
    library.metadata = contents(reader, storage, replay, [&](const std::string& unit, std::string_view source) {
        if (!library.sources.emplace(unit, source).second)
            invalid(reader.path, "duplicate definition " + unit);
    });
    return library;
}

std::string sourceName(const Function& f) {
    return f.instanceOf ? f.instanceOf->name() : f.name();
}

void summary(std::ostringstream& out, const Function& f) {
    const auto& sig = *f.sig;
    out << (f.checkedExport ? "checked " : "ordinary ") << std::quoted(f.name()) << " "
        << normalizedContract(f) << '\n';
    for (auto& [name, type] : sig.constraints)
        out << "  constraint " << name << " " << contractType(type) << '\n';
    for (auto& [name, behaviour] : sig.interfaces)
        out << "  behaviour " << std::quoted(name) << " " << std::quoted(behaviour) << '\n';
    for (auto& [name, _] : f.failureRequirements)
        out << "  operation " << std::quoted(name) << " fail/1\n";
    for (auto& [requirement, _] : f.requirements)
        out << "  requires " << requirement << '\n';
    if (!f.contract) return;
    const auto& c = *f.contract;
    out << "  effects pure=" << c.pure << " total=" << c.total << " throw=" << c.mayThrow
        << " diverge=" << c.mayDiverge << " validate-return=" << c.validateResult << '\n';
    for (size_t i = 0; i < c.inputs.size(); ++i) {
        const auto& param = c.inputs[i];
        out << "  parameter " << i+1 << " permission=" << permissionName(param.permission)
            << " local=" << param.local << " once=" << param.once << '\n';
    }
    out << "  result permission=" << permissionName(c.output.permission)
        << " local=" << c.output.local << " once=" << c.output.once << '\n';
    // Instance names include a compilation-local ordinal. The calls graph
    // may still refer to the generic template, so inspect resolved targets.
    auto sources = c.resultSources;
    if (!sources.empty()) walk(f.clauses, [&](const Node& e) {
        if (e->target && e->target->instanceOf && sources.erase(e->target->name()))
            sources.insert(sourceName(*e->target));
    });
    for (auto& s : sources) out << "  from " << std::quoted(s) << '\n';
    for (auto& origin : c.ownerOrigins)
        out << "  owner " << std::quoted(sourceName(f)) << " " << origin << '\n';
    if (c.directForward) out << "  unchanged " << *c.directForward + 1 << '\n';
    for (auto arg : c.forwardDrops) out << "  drop argument " << arg + 1 << '\n';
    if (c.callbacks) {
        auto& callbacks = *c.callbacks;
        std::set<std::tuple<size_t,CallbackEffect,bool>> requirements;
        for (auto& item : callbacks.requirements)
            requirements.emplace(item.parameter, item.effect, item.onResult);
        for (auto& [at, effect, returned] : requirements)
            out << "  callback " << at+1 << " effect=" << callbackEffectName(effect)
                << " on-result=" << returned << '\n';
        for (auto at : callbacks.returned) out << "  returns parameter " << at+1 << '\n';
        for (auto at : callbacks.captured) out << "  captures parameter " << at+1 << '\n';
        for (auto& [route, count] : callbacks.forwards)
            out << "  forwards " << std::quoted(route.source) << " to "
                << std::quoted(route.operation) << " " << std::quoted(route.argument)
                << " bound=" << (route.single ? "one" : "dependent")
                << " transfers=" << (count > 1 ? "many" : "one") << '\n';
        for (auto& [at, count] : callbacks.maximumCalls)
            out << "  calls " << at + 1 << " maximum="
                << (count > 1 ? "many"
                    : count   ? "one"
                              : "zero")
                << '\n';
    }
    for (auto& relation : c.permissions)
        out << "  permission " << std::quoted(relation) << '\n';
    out << closureContract(f);
    for (auto& [parameter, capability] : usageRequirements(f))
        out << "  usage " << parameter << " requires " << capability << '\n';
    std::set<std::string> proofs;
    for (auto* target : f.calls)
        if (target->pure()) proofs.insert(sourceName(*target));
    for (auto& name : proofs) out << "  proof dependency " << std::quoted(name) << '\n';
}

// Preserve the same order in the library and the publication check, even
// when a consumer requests additional specializations of a generic export.
void exports(std::ostringstream& out, const Module& m) {
    std::map<std::pair<std::string, std::string>, const Function*> requested;
    for (auto& [_, f] : m.functions) {
        if (!f.instanceOf) {
            if (!f.exported && !f.checkedExport) continue;
            summary(out, f);
            if (!f.contract) continue;
            if (!f.effects) throw Error("E_INTERFACE: missing effects for " + f.name());
            out << "  inferred " << std::quoted(f.name()) << " " << f.effects->normalized() << '\n';
        } else if (!f.specialization.requests.empty() &&
                   (f.instanceOf->exported || f.instanceOf->checkedExport)) {
            requested.emplace(std::pair{f.instanceOf->name(), f.instanceKey}, &f);
        }
    }
    for (auto& [key, instance] : requested) {
        if (!instance->effects)
            throw Error("E_INTERFACE: missing specialization effects for " + key.first);
        if (auto length = lengthParameter(*instance->instanceOf->sig))
            out << "  length instance " << std::quoted(key.first) << " " << *length << "="
                << contractType(instance->specialization.arguments.at(*length)) << '\n';
        out << "  inferred " << std::quoted(key.first) << " instance=" << std::quoted(key.second)
            << " " << instance->effects->normalized() << '\n';
    }
}

// Only a full recheck of the embedded definitions can validate a summary
// predating the encoding marker. Always recompute every contract field.
SummaryFormat importFormat(std::string_view summary) {
    for (unsigned i = 0; i < 2; ++i) {
        auto end = summary.find('\n');
        if (end == std::string_view::npos) return SummaryFormat::Current;
        summary.remove_prefix(end + 1);
    }
    return summary.starts_with("module ") ? SummaryFormat::Unversioned : SummaryFormat::Current;
}

std::string describe(const Program& p, const std::set<std::string>& modules,
                     bool* storage = nullptr, SummaryFormat format = SummaryFormat::Current) {
    std::ostringstream out;
    out << "compiler " << config::version << " contract " << FunctionContract::version << '\n';
    out << "logical ABI ebi-v1 word=" << p.wordBits << " layout=" << p.layoutAbiName << '\n';
    if (format == SummaryFormat::Current) out << contractEncoding;
    for (auto& name : modules) {
        auto found = p.modules.find(name);
        if (found == p.modules.end() || found->second.header) {
            out << "missing module " << std::quoted(name) << '\n';
            continue;
        }
        auto& m = found->second;
        out << "module " << std::quoted(name) << '\n';
        auto extension = heapInterface(p, m);
        if (storage && !extension.empty()) *storage = true;
        out << extension;
        for (auto& [key, a] : m.aliases) {
            if (!a.exported) continue;
            out << "  type " << std::quoted(label(key)) << " (" << contractTypes(a.params) << ") ";
            if (!a.inductive) {
                out << contractType(p.packages->publicTypes.at({name,key})) << '\n';
                continue;
            }
            out << "inductive\n";
            for (const auto& ctor : a.constructors)
                out << "    constructor " << std::quoted(ctor.tag) << " tuple=" << ctor.tuple
                    << " (" << contractTypes(ctor.fields) << ") -> (" << contractTypes(ctor.result) << ")\n";
        }
        for (auto& [kind, _] : m.kinds) out << "  kind " << std::quoted(kind) << '\n';
        for (auto& [key, cb] : m.callbacks)
            out << "  callback " << std::quoted(label(key)) << " (" << contractTypes(cb.inputs)
                << ") -> " << contractType(cb.output) << '\n';
        for (auto& impl : m.behaviours)
            out << "  implements " << std::quoted(impl.name) << " via "
                << (impl.constructor ? label(*impl.constructor) : "-") << " derive=" << impl.derived << '\n';
        for (const auto& [group, _] : m.laws)
            out << "  laws-v1 " << std::quoted(group.first) << " "
                << std::quoted(label(group.second)) << '\n';
        for (auto& [key, decl] : m.layouts) {
            out << "  layout " << std::quoted(label(key)) << " " << decl->mode
                << " alignment=" << decl->alignment << '\n';
            for (auto& parameter : decl->parameters) out << "    parameter " << std::quoted(parameter) << '\n';
            for (auto& ctor : decl->constructors) out << "    constructor " << contractType(ctor) << '\n';
            for (size_t j = 0; j < decl->fieldStorage.size(); ++j)
                out << "    " << j << " " << std::quoted(decl->fieldNames.at(j)) << " "
                    << contractType(decl->fieldStorage[j]) << '\n';
        }
        exports(out, m);
    }
    return out.str();
}

std::string difference(const std::string& expected, const std::string& actual) {
    std::istringstream a(expected), b(actual);
    std::string oldLine, newLine;
    for (;;) {
        const bool oldOk = static_cast<bool>(std::getline(a, oldLine));
        const bool newOk = static_cast<bool>(std::getline(b, newLine));
        if (!oldOk || !newOk || oldLine != newLine) break;
    }
    return "\n  expected " + oldLine + "\n  actual   " + newLine;
}

void compare(const Program& p, const ImportedInterface& recorded,
             SummaryFormat format = SummaryFormat::Current) {
    bool storage{};
    const auto actual = describe(p, recorded.modules, &storage, format);
    if (storage != recorded.storage)
        invalid(recorded.path, "resource summary version mismatch, rebuild the package from source");
    if (actual == recorded.summary) return;
    auto it = p.modules.find(recorded.entry);
    auto at = it == p.modules.end() ? Loc{recorded.path.string()} : it->second.loc;
    if (format == SummaryFormat::Current && importFormat(recorded.summary) == SummaryFormat::Unversioned)
        fail(at, "E_INTERFACE_CONTRACT: " + recorded.path.string() +
                 " lacks a type and ownership format, rebuild the producer and dependents from source");
    fail(at, "E_INTERFACE_CONTRACT: " + recorded.entry + " differs from " + recorded.path.string() +
             difference(recorded.summary, actual));
}

struct RetainedSources {
    std::map<std::string, std::optional<std::string_view>> definitions;
    std::map<std::string, fs::path> bindings;

    void check(const RuntimeModule& module, const fs::path& path, const InterfaceSources& sources) {
        auto reject = [&](const std::string& name) {
            fail(module.loc, "E_INTERFACE_BINDING: " + module.name + " definition " + name +
                 " differs from retained " + path.string() + ", rebuild the batch from source");
        };
        auto match = [&](const std::string& name, const fs::path& identity) -> const auto& {
            auto [binding, inserted] = bindings.emplace(name, identity);
            if (!inserted) {
                if (binding->second != identity) reject(name);
                return sources.files.at(identity);
            }
            auto unit = sources.files.find(identity);
            auto old = definitions.find(name);
            if (unit == sources.files.end() || old == definitions.end() ||
                !old->second || *old->second != unit->second.bytes)
                reject(name);
            return unit->second;
        };
        auto name = module.name + ".ebi";
        const auto& root = match(name, name);
        std::set<fs::path> visited;
        std::vector<const InterfaceSources::Unit*> pending{&root};
        while (!pending.empty()) {
            const auto* unit = pending.back();
            pending.pop_back();
            for (const auto& [header, identity] : unit->includes) {
                // A deduplicated embedded header can occur in several
                // libraries. Each root must supply its own entire closure.
                const auto& dependency = match(header, identity);
                if (!header.ends_with(".hrl") ||
                    !std::ranges::includes(dependency.libraries, root.libraries))
                    reject(header);
                if (visited.insert(identity).second) pending.push_back(&dependency);
            }
        }
    }
};
} // namespace

MemoryRequest memoryRequest(const rocq::MemoryPlan& plan) {
    auto& f = *plan.function;
    // Core IDs are unique only within a batch. Bind to the operation in
    // the checked definition, then obtain fresh IDs at each import.
    unsigned position{}, ordinal{};
    walk(f.clauses, [&](const Node& term) {
        ++position;
        if (term->valueId == plan.valueId) {
            if (ordinal || term->loc != plan.allocation)
                fail(term->loc, "E_INTERFACE_MEMORY: ambiguous memory operation");
            ordinal = position;
        }
    });
    if (!ordinal)
        fail(plan.allocation, "E_INTERFACE_MEMORY: missing memory operation");
    auto selection = plan.name() + " " + f.name() + " " + std::to_string(plan.allocation.line) +
                     ":" + std::to_string(plan.allocation.col);
    auto binding = "operation=" + std::to_string(ordinal) + " theorem=" + plan.theorem() +
                   " word-bits=" + std::to_string(plan.wordBits) + " " + plan.scope();
    return {std::move(selection), std::move(binding)};
}

std::string exportedContracts(const Program& program, const Module& module) {
    // Use precisely the same serialization for a single-module publication
    // as for a dependency embedded in a multi-module package.
    return describe(program, {module.name});
}

void verifyRetainedInterface(const RuntimeProgram& program, const fs::path& path,
                             const InterfaceSources& sources, bool replacing) {
    // Read the dependency inventory, including the one in v1 packages. These
    // fields can veto publication but never supply definitions to the compiler.
    ImportedInterface recorded;
    std::string bytes;
    RetainedSources retained;
    std::map<std::string, std::vector<const MemoryRequest*>> requests;
    bool sharedSource{};
    bool current;
    try {
        bytes = readFile(path);
        Reader reader{path, bytes};
        auto end = bytes.find('\n');
        if (end == std::string::npos || !bytes.starts_with("EBI-INTERFACE "))
            invalid(path, "malformed version");
        auto replay = replayFormat(bytes);
        current = !replay.empty() || bytes.starts_with(magic) || bytes.starts_with(storageMagic);
        if (replacing && !current && !bytes.starts_with("EBI-INTERFACE 1\n"))
            invalid(path, "unsupported retained version");
        bool storage = bytes.starts_with(storageMagic);
        reader.bytes.remove_prefix(end + 1);
        // A retained v3 package can rebuild private copies from embedded
        // definitions. Compare the bytes that were actually parsed, even for
        // sources from another package. Reopening a path here could race a
        // source edit between compilation and publication.
        recorded = contents(reader, storage, replay, [&](const std::string& unit, std::string_view source) {
            if (!storage && replay.empty()) return;
            if (unit.ends_with(".ebi") && sources.files.contains(unit)) sharedSource = true;
            auto [it, inserted] = retained.definitions.emplace(unit, source);
            if (!inserted) it->second.reset();
        });
        std::set<std::string> functions;
        for (const auto& request : recorded.memory) {
            auto [module, entry] = rocq::memorySubject(path, request.selection);
            if (!recorded.modules.contains(module) || !functions.insert(entry).second ||
                request.binding.empty())
                invalid(path, "invalid retained memory subject");
            requests[module].push_back(&request);
        }
    } catch (const Error&) {
        // Unrelated files in a shared output directory need not be packages.
        if (replacing || sharedSource ||
            std::ranges::find(program.modules, path.stem().string(), &RuntimeModule::name) !=
                program.modules.end())
            invalid(path, "unreadable retained interface, rebuild the batch from source");
        return;
    }
    if (replacing) {
        // Rebuilding the whole package may change its source locations,
        // but cannot silently remove or weaken the old requirement.
        auto subject = [](const MemoryRequest& request) {
            return request.selection.substr(0, request.selection.rfind(' '));
        };
        std::set<std::string> required;
        for (const auto& old : recorded.memory)
            required.insert(subject(old));
        for (const auto& currentRequest : program.memoryRequests)
            required.erase(subject(currentRequest));
        if (!required.empty())
            fail({path.string()}, "E_INTERFACE_MEMORY: cannot remove or change the memory contract " +
                                      *required.begin());
        return;
    }
    // Compare whole module sections. A quoted identifier can span
    // multiple physical lines, including in a public function name.
    std::string_view summary(recorded.summary);
    auto header = summary.substr(0, summary.find('\n'));
    current = current && header.ends_with(" contract " + std::to_string(FunctionContract::version));
    auto heading = [](const std::string& name) {
        std::ostringstream out;
        out << "\nmodule " << std::quoted(name) << '\n';
        return out.str();
    };
    const auto shared = std::ranges::find_if(program.modules, [&](const RuntimeModule& module) {
        return recorded.modules.contains(module.name);
    });
    if (shared == program.modules.end()) return;
    // The envelope describes every module in the package. A rebuilt module
    // can have a plain section while a different section requires v3.
    auto first = summary.find(heading(*recorded.modules.begin()));
    if (!current || first == std::string_view::npos)
        invalid(path, "incompatible contract version or missing module " + shared->name +
                      ", rebuild the batch from source");
    auto preamble = summary.substr(0, first);
    auto start = first;
    bool storage{};
    std::map<std::string_view, std::string_view> sections;
    for (auto it = recorded.modules.begin(); it != recorded.modules.end();) {
        const auto& name = *it++;
        auto end = it == recorded.modules.end() ? summary.size() : summary.find(heading(*it), start);
        if (end == std::string_view::npos || end <= start)
            invalid(path, "missing module section, rebuild the batch from source");
        auto section = summary.substr(start, end - start + 1);
        if (section.substr(heading(name).size()).starts_with("  heap-updates-v1\n"))
            storage = true;
        sections.emplace(name, section);
        start = end;
    }
    if (storage != recorded.storage)
        invalid(path, "resource summary version mismatch, rebuild the batch from source");
    for (const auto& module : program.modules) {
        auto it = sections.find(module.name);
        if (it == sections.end()) continue;
        std::string expected(preamble);
        expected += it->second;
        if (expected != module.exportedContracts)
            fail(module.loc, "E_INTERFACE_CONTRACT: " + module.name + " conflicts with retained " +
                 path.string() + ", rebuild the batch from source" +
                 difference(expected, module.exportedContracts));
        if (recorded.storage || !recorded.memory.empty())
            retained.check(module, path, sources);
        for (auto request : requests[module.name])
            if (!std::ranges::contains(program.memoryRequests, *request))
                fail(module.loc, "E_INTERFACE_MEMORY: retained package requires replay of " +
                                     request->selection);
    }
}

void loadInterface(Program& program, const fs::path& path, std::vector<SourceUnit>& queue) {
    auto library = decode(path, readFile(path));
    if (!program.packages) program.packages = std::make_shared<InterfaceState>();
    program.packages->imports.push_back(std::move(library.metadata));
    for (auto& [name, text] : library.sources) {
        if (program.packages->publishing)
            program.packages->sources.files[name].libraries.insert(path);
        auto [it, inserted] = program.packages->importedUnits.try_emplace(name, path, text);
        if (inserted) {
            queue.push_back({path / name, std::move(text)});
        } else if (it->second.second != text) {
            fail({path.string()}, "E_INTERFACE_BINDING: conflicting definition " + name +
                   " also present in " + it->second.first.string());
        }
    }
}

void verifyInterfaces(const Program& program, const std::vector<fs::path>& requirements) {
    auto& packages = *program.packages;
    packages.replay.clear();
    auto check = [&](const ImportedInterface& info, SummaryFormat format) {
        compare(program, info, format);
        for (auto& request : info.memory) {
            auto plan = rocq::memoryPlan(program, info.path, request.selection);
            auto& f = *plan.function;
            if (!info.modules.contains(f.module) || (!f.exported && !f.checkedExport))
                fail({info.path.string()}, "E_INTERFACE_MEMORY: expected an exported package member");
            if (memoryRequest(plan) != request)
                fail({info.path.string()}, "E_INTERFACE_MEMORY: memory binding differs from source");
            packages.replay.push_back(std::make_shared<const rocq::MemoryPlan>(std::move(plan)));
        }
    };
    for (auto& item : packages.imports)
        check(item, importFormat(item.summary));
    for (auto& file : requirements)
        check(decode(file, readFile(file)).metadata, SummaryFormat::Current);
}

std::string dumpInterfaces(const Program& program) {
    if (!program.packages) return {};
    std::ostringstream out;
    for (auto& file : program.packages->imports)
        out << "interface " << file.entry << " rechecked " << file.path.string()
            << " modules=" << file.modules.size() << '\n';
    return out.str();
}

InterfaceFile emitInterface(const Verified& checked) {
    const auto& p = checked.get();
    if (!p.packages || !p.packages->collect) throw Error("interface definitions unavailable");
    std::set<std::string> modules;
    for (auto& [name, module] : p.modules)
        if (!module.header) modules.insert(name);
    std::ostringstream out;
    bool storage{};
    auto description = describe(p, modules, &storage);
    const auto& plans = checked.memoryPlans();
    out << (plans.size() > 1 ? batchMagic : !plans.empty() ? memoryMagic
                             : storage ? storageMagic : std::string_view(magic));
    field(out, p.entry);
    field(out, description);
    if (!plans.empty()) {
        out << replayHeader;
        field(out, storage ? "3" : "2");
        if (plans.size() > 1)
            field(out, std::to_string(plans.size()));
        for (const auto& plan : plans) {
            auto request = memoryRequest(*plan);
            field(out, request.selection);
            field(out, request.binding);
        }
    }
    out << definitions;
    for (auto& [name, identity] : p.packages->packaged) {
        field(out, name);
        field(out, p.packages->sources.files.at(identity).bytes);
    }
    auto bytes = out.str();
    auto name = p.entry + ".ebii";
    compare(p, decode(name, bytes).metadata);
    return {name, std::move(bytes)};
}
} // namespace ebi
